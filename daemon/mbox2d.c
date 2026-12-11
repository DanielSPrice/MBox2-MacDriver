/*
 * mbox2d — the background helper for the Mbox 2 driver (step 2a).
 *
 * Runs as root (it needs administrator rights to reserve the device). It:
 *   - waits for the Mbox 2 to be plugged in,
 *   - reserves it so macOS's own usbaudiod stays off it ("capture"),
 *   - starts its firmware, and starts again if the device drops off the bus,
 *   - streams recording (inputs 1-2) and playback (outputs 1-2) continuously
 *     through two ring buffers,
 *   - gives the device back to macOS when it quits.
 *
 * In this step nothing is connected to the ring buffers yet except an
 * optional monitor (--monitor), which sends the inputs straight to the
 * outputs. Step 2b puts the ring buffers in shared memory for the Core Audio
 * driver.
 *
 * The device is found by checking every USB device once a second: macOS's
 * ID-based notifications don't fire for a reserved device.
 *
 * Everything that was learned with mbox2tool on macOS 26 (Apple Silicon):
 *   boot: vendor request 0x85, type 0xC0, wValue 1, 18 bytes; poll every
 *         0.5 s until byte 0 == 0x02 (takes about 3 s). Any reset stops it.
 *   capture: interface 4 alt 2, isochronous IN 0x85, max packet 296.
 *   playback: interface 2 alt 2, isochronous OUT 0x03 (async), clock
 *         feedback IN 0x83 (3 bytes, 10.14 fixed point, ~48.0).
 *   format: 2 channels, 24-bit big-endian packed, 48 kHz.
 *
 * Usage:  sudo ./mbox2d [--monitor]      (Ctrl-C to stop)
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <mach/mach.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef kUSBReEnumerateCaptureDeviceMask
#define kUSBReEnumerateCaptureDeviceMask (1u << 30)
#endif
#ifndef kUSBReEnumerateReleaseDeviceMask
#define kUSBReEnumerateReleaseDeviceMask (1u << 29)
#endif

#define DIGI_VID 0x0dba
#define MBOX2_PID 0x3000

#define RATE 48000
#define CH 2
#define BPS 3 /* bytes per sample on the wire */
#define FRAME_BYTES (CH * BPS)

#define IN_IFACE 4
#define IN_ALT 2
#define IN_EP 0x85
#define OUT_IFACE 2
#define OUT_ALT 2
#define OUT_EP 0x03
#define FB_EP 0x83

/* 8 ms per transfer, 4 in flight each way: about 24-32 ms scheduled ahead. */
#define NFRAMES 8
#define NXFERS 4
#define NFBXFERS 2

/* Playback waits until this much audio is buffered before it starts (and
 * again after running dry), so data that arrives in 8 ms chunks never runs
 * out between chunks. 768 frames = 16 ms. */
#define OUT_CUSHION 768

typedef IOUSBDeviceInterface650 **DevIf;
typedef IOUSBInterfaceInterface650 **IntfIf;

/* ------------------------------------------------------------------ */
/* logging                                                             */
/* ------------------------------------------------------------------ */

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char ts[16];
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    printf("%s  ", ts);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

static const char *kr_name(IOReturn kr)
{
    switch ((unsigned)kr) {
    case kIOReturnSuccess: return "success";
    case kIOReturnExclusiveAccess: return "exclusive access";
    case kIOReturnNotOpen: return "not open";
    case kIOReturnNoDevice: return "no device";
    case kIOReturnNotAttached: return "not attached";
    case kIOReturnNotReady: return "not ready";
    case kIOReturnNotResponding: return "not responding";
    case kIOReturnTimeout: return "timeout";
    case kIOReturnNotPermitted: return "not permitted";
    case kIOReturnNotPrivileged: return "not privileged";
    case kIOReturnUnderrun: return "underrun";
    case kIOReturnOverrun: return "overrun";
    case kIOReturnIsoTooOld: return "isochronous frame too old";
    case kIOReturnIsoTooNew: return "isochronous frame too new";
    case kIOReturnAborted: return "aborted";
    case kIOUSBPipeStalled: return "pipe stalled";
    case kIOUSBTransactionTimeout: return "USB transaction timeout";
    default: return "?";
    }
}

static bool device_gone(IOReturn kr)
{
    return kr == kIOReturnNoDevice || kr == kIOReturnNotAttached || kr == kIOReturnNotReady ||
           kr == kIOReturnNotResponding;
}

/* ------------------------------------------------------------------ */
/* ring buffers (single producer, single consumer)                     */
/* ------------------------------------------------------------------ */

/* Positions count sample frames since the stream started and only grow.
 * In step 2b this struct moves into memory shared with the Core Audio driver. */
#define RING_FRAMES 8192 /* about 170 ms; power of two */

typedef struct {
    _Atomic uint64_t writePos;
    _Atomic uint64_t readPos;
    float data[RING_FRAMES * CH];
} Ring;

static uint64_t ring_level(Ring *r)
{
    return atomic_load_explicit(&r->writePos, memory_order_acquire) -
           atomic_load_explicit(&r->readPos, memory_order_acquire);
}

/* Writes n frames; if the reader is too slow the oldest data is overwritten
 * and counted as an overrun. */
static int ring_write(Ring *r, const float *src, uint32_t n)
{
    uint64_t w = atomic_load_explicit(&r->writePos, memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = (uint32_t)((w + i) & (RING_FRAMES - 1)) * CH;
        r->data[k] = src[i * CH];
        r->data[k + 1] = src[i * CH + 1];
    }
    atomic_store_explicit(&r->writePos, w + n, memory_order_release);
    uint64_t rd = atomic_load_explicit(&r->readPos, memory_order_acquire);
    if (w + n - rd > RING_FRAMES) {
        atomic_store_explicit(&r->readPos, w + n - RING_FRAMES / 2, memory_order_release);
        return 1;
    }
    return 0;
}

/* Reads n frames; missing data is filled with silence. Returns frames short. */
static uint32_t ring_read(Ring *r, float *dst, uint32_t n)
{
    uint64_t rd = atomic_load_explicit(&r->readPos, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&r->writePos, memory_order_acquire);
    uint32_t avail = (uint32_t)(w - rd < n ? w - rd : n);
    for (uint32_t i = 0; i < avail; i++) {
        uint32_t k = (uint32_t)((rd + i) & (RING_FRAMES - 1)) * CH;
        dst[i * CH] = r->data[k];
        dst[i * CH + 1] = r->data[k + 1];
    }
    memset(dst + avail * CH, 0, (size_t)(n - avail) * CH * sizeof(float));
    atomic_store_explicit(&r->readPos, rd + avail, memory_order_release);
    return n - avail;
}

static Ring g_inRing;  /* device -> computer (recording) */
/* Nothing reads the recording buffer until the Core Audio driver (step 2b)
 * connects. Until then it is kept empty instead of reporting overruns. */
static bool g_inReader;
static Ring g_outRing; /* computer -> device (playback) */

/* ------------------------------------------------------------------ */
/* sample conversion                                                   */
/* ------------------------------------------------------------------ */

static float be24_to_float(const UInt8 *p)
{
    int32_t v = (int32_t)(((UInt32)p[0] << 24) | ((UInt32)p[1] << 16) | ((UInt32)p[2] << 8)) >> 8;
    return (float)v / 8388608.0f;
}

static void float_to_be24(float f, UInt8 *p)
{
    if (f > 1.0f)
        f = 1.0f;
    if (f < -1.0f)
        f = -1.0f;
    int32_t v = (int32_t)lrintf(f * 8388607.0f);
    p[0] = (UInt8)(v >> 16);
    p[1] = (UInt8)(v >> 8);
    p[2] = (UInt8)v;
}

/* ------------------------------------------------------------------ */
/* session: one connected, running Mbox 2                              */
/* ------------------------------------------------------------------ */

typedef struct Session Session;
typedef struct {
    Session *s;
    UInt8 *buf;
    IOUSBIsocFrame frames[NFRAMES];
    int kind; /* 0 = input, 1 = output, 2 = feedback */
} Xfer;

struct Session {
    DevIf dev;
    IntfIf inIntf, outIntf;
    CFRunLoopSourceRef inSrc, outSrc;
    UInt8 inPipe, outPipe, fbPipe;
    UInt16 inMps, outMps, fbMps;
    UInt64 nextIn, nextOut, nextFb;
    uint64_t entryID;
    int inflight;
    bool dead;
    double fb, acc;
    bool primed;
    Xfer in[NXFERS], out[NXFERS], fbx[NFBXFERS];
    /* statistics since the last status line */
    uint64_t inFrames, outFrames, underrunFrames, overruns, errors, fbReports;
    double fbMin, fbMax;
    float peak[CH];
    IOReturn lastError;
};

static Session *g_session;
static bool g_monitor;
static volatile sig_atomic_t g_quit;

/* Capture handshake: after asking macOS to reserve the device it disappears
 * and comes back; the next appearance within this deadline is ours. */
static bool g_expectCaptured;
static CFAbsoluteTime g_expectUntil;
static CFAbsoluteTime g_capturedAt; /* when we asked macOS to reserve it */
/* The device keeps the same registry ID when reserved, so we can't tell the
 * reserved instance from the old one by ID. Like mbox2tool (which worked
 * every time), wait this long after reserving and then use what is there. */
#define CAPTURE_SETTLE 3.0

/* Stopped sessions wait here until their aborted transfers have completed. */
#define MAX_DYING 8
static Session *g_dying[MAX_DYING];

static void session_free(Session *s)
{
    for (int i = 0; i < NXFERS; i++) {
        free(s->in[i].buf);
        free(s->out[i].buf);
    }
    for (int i = 0; i < NFBXFERS; i++)
        free(s->fbx[i].buf);
    if (s->inSrc) {
        CFRunLoopRemoveSource(CFRunLoopGetCurrent(), s->inSrc, kCFRunLoopDefaultMode);
        CFRelease(s->inSrc);
    }
    if (s->outSrc) {
        CFRunLoopRemoveSource(CFRunLoopGetCurrent(), s->outSrc, kCFRunLoopDefaultMode);
        CFRelease(s->outSrc);
    }
    if (s->inIntf) {
        (*s->inIntf)->USBInterfaceClose(s->inIntf);
        (*s->inIntf)->Release(s->inIntf);
    }
    if (s->outIntf) {
        (*s->outIntf)->USBInterfaceClose(s->outIntf);
        (*s->outIntf)->Release(s->outIntf);
    }
    if (s->dev) {
        (*s->dev)->USBDeviceClose(s->dev);
        (*s->dev)->Release(s->dev);
    }
    free(s);
}

/* Stops streaming. With giveBack, also hands the device back to macOS. */
static void session_stop(Session *s, const char *why, bool giveBack)
{
    if (!s || s->dead)
        return;
    logf_("stopping: %s", why);
    s->dead = true;
    if (g_session == s)
        g_session = NULL;
    if (s->inIntf) {
        (*s->inIntf)->AbortPipe(s->inIntf, s->inPipe);
        (*s->inIntf)->SetAlternateInterface(s->inIntf, 0);
    }
    if (s->outIntf) {
        (*s->outIntf)->AbortPipe(s->outIntf, s->outPipe);
        (*s->outIntf)->AbortPipe(s->outIntf, s->fbPipe);
        (*s->outIntf)->SetAlternateInterface(s->outIntf, 0);
    }
    if (giveBack && s->dev) {
        IOReturn kr = (*s->dev)->USBDeviceReEnumerate(s->dev, kUSBReEnumerateReleaseDeviceMask);
        logf_("gave the Mbox 2 back to macOS (0x%08x %s)", (unsigned)kr, kr_name(kr));
    }
    /* Aborted transfers complete later on the run loop; free after that
     * (see reap_sessions, called from the timer). */
    for (int i = 0; i < MAX_DYING; i++)
        if (!g_dying[i]) {
            g_dying[i] = s;
            return;
        }
    logf_("warning: too many stopped sessions; leaking one");
}

static void reap_sessions(void)
{
    for (int i = 0; i < MAX_DYING; i++)
        if (g_dying[i] && g_dying[i]->inflight <= 0) {
            session_free(g_dying[i]);
            g_dying[i] = NULL;
        }
}

static IOReturn submit(Xfer *x);

static void note_error(Session *s, IOReturn kr)
{
    s->errors++;
    s->lastError = kr;
}

static void xfer_done(void *refcon, IOReturn result, void *arg0)
{
    (void)arg0;
    Xfer *x = refcon;
    Session *s = x->s;
    s->inflight--;
    if (s->dead)
        return;
    if (result != kIOReturnSuccess && result != kIOReturnUnderrun) {
        note_error(s, result);
        if (device_gone(result)) {
            session_stop(s, "the Mbox 2 stopped responding (unplugged?)", false);
            return;
        }
    }

    if (x->kind == 0) {
        /* recording: convert and store */
        float tmp[50 * CH];
        float mon[NFRAMES * 50 * CH];
        uint32_t monN = 0;
        for (int i = 0; i < NFRAMES; i++) {
            uint32_t bytes = x->frames[i].frActCount;
            uint32_t n = bytes / FRAME_BYTES;
            if (n > 50)
                n = 50;
            const UInt8 *p = x->buf + (size_t)i * s->inMps;
            for (uint32_t k = 0; k < n; k++) {
                for (int c = 0; c < CH; c++) {
                    float v = be24_to_float(p + k * FRAME_BYTES + c * BPS);
                    tmp[k * CH + c] = v;
                    float a = fabsf(v);
                    if (a > s->peak[c])
                        s->peak[c] = a;
                }
            }
            if (ring_write(&g_inRing, tmp, n) && g_inReader)
                s->overruns++;
            if (!g_inReader)
                atomic_store_explicit(&g_inRing.readPos, atomic_load(&g_inRing.writePos), memory_order_release);
            if (g_monitor) {
                memcpy(mon + monN * CH, tmp, (size_t)n * CH * sizeof(float));
                monN += n;
            }
            s->inFrames += n;
        }
        if (g_monitor && monN)
            ring_write(&g_outRing, mon, monN);
    } else if (x->kind == 2) {
        /* clock feedback: samples per 1 ms frame, 10.14 fixed point */
        for (int i = 0; i < NFRAMES; i++) {
            if (x->frames[i].frActCount < 3)
                continue;
            const UInt8 *b = x->buf + (size_t)i * s->fbMps;
            double v = (double)(b[0] | (b[1] << 8) | (b[2] << 16)) / 16384.0;
            if (v < 44.0 || v > 52.0)
                continue;
            s->fb = v;
            s->fbReports++;
            if (v < s->fbMin)
                s->fbMin = v;
            if (v > s->fbMax)
                s->fbMax = v;
        }
    }

    IOReturn kr = submit(x);
    if (kr != kIOReturnSuccess) {
        note_error(s, kr);
        session_stop(s, device_gone(kr) ? "the Mbox 2 stopped responding (unplugged?)" : "could not keep streaming", false);
    }
}

static IOReturn schedule(Session *s, IntfIf intf, Xfer *x, UInt8 pipe, UInt64 *next, bool write)
{
    for (int tries = 0; tries < 2; tries++) {
        IOReturn kr = write ? (*intf)->WriteIsochPipeAsync(intf, pipe, x->buf, *next, NFRAMES, x->frames, xfer_done, x)
                            : (*intf)->ReadIsochPipeAsync(intf, pipe, x->buf, *next, NFRAMES, x->frames, xfer_done, x);
        if (kr == kIOReturnSuccess) {
            *next += NFRAMES;
            s->inflight++;
            return kr;
        }
        if (kr != kIOReturnIsoTooOld)
            return kr;
        /* fell behind: continue a few frames in the future */
        UInt64 now = 0;
        AbsoluteTime t;
        (*intf)->GetBusFrameNumber(intf, &now, &t);
        *next = now + 4;
        note_error(s, kr);
    }
    return kIOReturnIsoTooOld;
}

static IOReturn submit(Xfer *x)
{
    Session *s = x->s;
    if (x->kind == 0 || x->kind == 2) {
        UInt16 mps = x->kind == 0 ? s->inMps : s->fbMps;
        for (int i = 0; i < NFRAMES; i++) {
            x->frames[i].frReqCount = mps;
            x->frames[i].frActCount = 0;
            x->frames[i].frStatus = 0;
        }
        return x->kind == 0 ? schedule(s, s->inIntf, x, s->inPipe, &s->nextIn, false)
                            : schedule(s, s->outIntf, x, s->fbPipe, &s->nextFb, false);
    }
    /* playback: as many samples per 1 ms frame as the device's clock asks for */
    UInt8 *d = x->buf;
    float tmp[50 * CH];
    int maxn = s->outMps / FRAME_BYTES;
    for (int i = 0; i < NFRAMES; i++) {
        s->acc += s->fb;
        int n = (int)s->acc;
        s->acc -= n;
        if (n > maxn)
            n = maxn;
        if (!s->primed && ring_level(&g_outRing) >= OUT_CUSHION)
            s->primed = true;
        if (s->primed) {
            uint32_t short_ = ring_read(&g_outRing, tmp, (uint32_t)n);
            if (short_) {
                s->underrunFrames += short_;
                s->primed = false;
            }
        } else {
            memset(tmp, 0, sizeof tmp);
        }
        for (int k = 0; k < n * CH; k++)
            float_to_be24(tmp[k], d + k * BPS);
        d += n * FRAME_BYTES;
        s->outFrames += n;
        x->frames[i].frReqCount = (UInt16)(n * FRAME_BYTES);
        x->frames[i].frActCount = 0;
        x->frames[i].frStatus = 0;
    }
    return schedule(s, s->outIntf, x, s->outPipe, &s->nextOut, true);
}

/* ------------------------------------------------------------------ */
/* bringing the device up                                              */
/* ------------------------------------------------------------------ */

static IOReturn ctrl(DevIf dev, UInt8 type, UInt8 req, UInt16 val, UInt16 idx, void *buf, UInt16 len, UInt32 *done)
{
    IOUSBDevRequestTO r;
    memset(&r, 0, sizeof r);
    r.bmRequestType = type;
    r.bRequest = req;
    r.wValue = val;
    r.wIndex = idx;
    r.wLength = len;
    r.pData = buf;
    r.noDataTimeout = 1000;
    r.completionTimeout = 3000;
    IOReturn kr = (*dev)->DeviceRequestTO(dev, &r);
    if (done)
        *done = r.wLenDone;
    return kr;
}

static DevIf device_interface(io_service_t svc)
{
    IOCFPlugInInterface **plug = NULL;
    SInt32 score = 0;
    if (IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score) !=
            kIOReturnSuccess ||
        !plug)
        return NULL;
    DevIf dev = NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&dev);
    IODestroyPlugInInterface(plug);
    return dev;
}

/* 1 = running, 0 = did not start, -1 = dropped off the bus */
static int boot_firmware(DevIf dev)
{
    for (int i = 0; i < 16; i++) {
        if (i > 0)
            usleep(500000);
        UInt8 resp[0x12] = { 0 };
        UInt32 done = 0;
        IOReturn kr = ctrl(dev, 0xC0, 0x85, 0x0001, 0x0000, resp, sizeof resp, &done);
        if (device_gone(kr))
            return -1;
        if (kr == kIOReturnSuccess && resp[0] == 0x02) {
            logf_("firmware running (after %.1f s)", i * 0.5);
            return 1;
        }
    }
    return 0;
}

static void set_rate(DevIf dev)
{
    UInt8 rate[3] = { RATE & 0xff, (RATE >> 8) & 0xff, (RATE >> 16) & 0xff };
    ctrl(dev, 0x22, 0x01, 0x0100, IN_EP, rate, 3, NULL);
    UInt8 r[3] = { 0 };
    if (ctrl(dev, 0xA2, 0x81, 0x0100, IN_EP, r, 3, NULL) == kIOReturnSuccess)
        logf_("sample rate %u Hz", r[0] | (r[1] << 8) | (r[2] << 16));
}

static IntfIf open_stream(Session *s, UInt8 ifnum, UInt8 alt, CFRunLoopSourceRef *srcOut)
{
    IOUSBFindInterfaceRequest req = { kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                      kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it = IO_OBJECT_NULL;
    if ((*s->dev)->CreateInterfaceIterator(s->dev, &req, &it) != kIOReturnSuccess)
        return NULL;
    IntfIf found = NULL;
    io_service_t svc;
    while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        IOCFPlugInInterface **plug = NULL;
        SInt32 score = 0;
        IntfIf intf = NULL;
        if (IOCreatePlugInInterfaceForService(svc, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug,
                                              &score) == kIOReturnSuccess &&
            plug) {
            (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID650), (LPVOID *)&intf);
            IODestroyPlugInInterface(plug);
        }
        IOObjectRelease(svc);
        if (!intf)
            continue;
        UInt8 num = 0xff;
        (*intf)->GetInterfaceNumber(intf, &num);
        if (num == ifnum && !found)
            found = intf;
        else
            (*intf)->Release(intf);
    }
    IOObjectRelease(it);
    if (!found) {
        logf_("interface %u not found", ifnum);
        return NULL;
    }
    IOReturn kr = (*found)->USBInterfaceOpen(found);
    if (kr != kIOReturnSuccess) {
        logf_("could not open interface %u (0x%08x %s)", ifnum, (unsigned)kr, kr_name(kr));
        (*found)->Release(found);
        return NULL;
    }
    kr = (*found)->SetAlternateInterface(found, alt);
    if (kr != kIOReturnSuccess)
        logf_("interface %u: could not select alt setting %u (0x%08x %s)", ifnum, alt, (unsigned)kr, kr_name(kr));
    if ((*found)->CreateInterfaceAsyncEventSource(found, srcOut) == kIOReturnSuccess)
        CFRunLoopAddSource(CFRunLoopGetCurrent(), *srcOut, kCFRunLoopDefaultMode);
    return found;
}

static bool find_pipe(IntfIf intf, UInt8 addrWanted, UInt8 *pipeOut, UInt16 *mpsOut)
{
    UInt8 n = 0;
    (*intf)->GetNumEndpoints(intf, &n);
    for (UInt8 p = 1; p <= n; p++) {
        UInt8 dir, num, type, interval;
        UInt16 mps;
        if ((*intf)->GetPipeProperties(intf, p, &dir, &num, &type, &mps, &interval) != kIOReturnSuccess)
            continue;
        if ((num | (dir == kUSBIn ? 0x80 : 0)) == addrWanted && type == kUSBIsoc) {
            *pipeOut = p;
            *mpsOut = mps;
            return true;
        }
    }
    logf_("endpoint 0x%02x not found", addrWanted);
    return false;
}

/* Called for each appearance of an Mbox 2. */
static void device_appeared(io_service_t svc)
{
    if (g_session || g_quit)
        return;
    uint64_t id = 0;
    IORegistryEntryGetRegistryEntryID(svc, &id);
    DevIf dev = device_interface(svc);
    if (!dev) {
        logf_("Mbox 2 found but could not be opened");
        return;
    }
    IOReturn kr = (*dev)->USBDeviceOpen(dev);
    bool captured = g_expectCaptured && CFAbsoluteTimeGetCurrent() < g_expectUntil;
    g_expectCaptured = false;

    if (!captured) {
        logf_("Mbox 2 found (id %llx); reserving it", (unsigned long long)id);
        kr = (*dev)->USBDeviceReEnumerate(dev, kUSBReEnumerateCaptureDeviceMask);
        if (kr != kIOReturnSuccess)
            logf_("macOS refused to reserve the Mbox 2 (0x%08x %s). Is this running with sudo?", (unsigned)kr,
                  kr_name(kr));
        else {
            g_expectCaptured = true;
            g_expectUntil = CFAbsoluteTimeGetCurrent() + 20;
            g_capturedAt = CFAbsoluteTimeGetCurrent();
        }
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return;
    }

    logf_("Mbox 2 reserved (id %llx); starting its firmware", (unsigned long long)id);
    UInt8 cfg = 0;
    if ((*dev)->GetConfiguration(dev, &cfg) == kIOReturnSuccess && cfg == 0)
        (*dev)->SetConfiguration(dev, 1);
    int b = boot_firmware(dev);
    if (b != 1) {
        logf_(b < 0 ? "the Mbox 2 dropped off the USB bus while starting; will reserve and start it again when it returns"
                    : "the firmware did not start; unplug and replug the Mbox 2");
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return;
    }

    Session *s = calloc(1, sizeof *s);
    s->dev = dev;
    s->entryID = id;
    s->fb = 48.0;
    s->fbMin = 1e9;
    s->inIntf = open_stream(s, IN_IFACE, IN_ALT, &s->inSrc);
    s->outIntf = open_stream(s, OUT_IFACE, OUT_ALT, &s->outSrc);
    if (!s->inIntf || !s->outIntf || !find_pipe(s->inIntf, IN_EP, &s->inPipe, &s->inMps) ||
        !find_pipe(s->outIntf, OUT_EP, &s->outPipe, &s->outMps) || !find_pipe(s->outIntf, FB_EP, &s->fbPipe, &s->fbMps)) {
        g_session = s;
        session_stop(s, "could not open the audio streams", true);
        return;
    }
    set_rate(dev);

    atomic_store(&g_inRing.writePos, 0);
    atomic_store(&g_inRing.readPos, 0);
    atomic_store(&g_outRing.writePos, 0);
    atomic_store(&g_outRing.readPos, 0);

    UInt64 now = 0;
    AbsoluteTime t;
    (*s->inIntf)->GetBusFrameNumber(s->inIntf, &now, &t);
    s->nextIn = s->nextOut = s->nextFb = now + 8;
    g_session = s;
    for (int i = 0; i < NXFERS && !s->dead; i++) {
        s->in[i] = (Xfer){ .s = s, .buf = calloc(NFRAMES, s->inMps), .kind = 0 };
        s->out[i] = (Xfer){ .s = s, .buf = calloc(NFRAMES, s->outMps), .kind = 1 };
        IOReturn k1 = submit(&s->in[i]);
        IOReturn k2 = submit(&s->out[i]);
        if (k1 != kIOReturnSuccess || k2 != kIOReturnSuccess)
            session_stop(s, "could not start streaming", true);
    }
    for (int i = 0; i < NFBXFERS && !s->dead; i++) {
        s->fbx[i] = (Xfer){ .s = s, .buf = calloc(NFRAMES, s->fbMps), .kind = 2 };
        if (submit(&s->fbx[i]) != kIOReturnSuccess)
            session_stop(s, "could not start clock feedback", true);
    }
    if (!s->dead)
        logf_("streaming: inputs 1-2 and outputs 1-2 at 48 kHz%s", g_monitor ? " (monitor: inputs go to outputs)" : "");
}

/* ------------------------------------------------------------------ */
/* finding the device, status, main                                    */
/* ------------------------------------------------------------------ */

/* Looks through every USB device for an Mbox 2. (Asking macOS to match on
 * its IDs does not see the device once it is reserved, so we check the IDs
 * ourselves, as mbox2tool does.) Caller releases the result. */
static io_service_t find_mbox2(uint64_t *idOut)
{
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching("IOUSBHostDevice"), &it) != KERN_SUCCESS)
        return IO_OBJECT_NULL;
    io_service_t svc, found = IO_OBJECT_NULL;
    while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        SInt32 vid = -1, pid = -1;
        CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR("idVendor"), kCFAllocatorDefault, 0);
        CFTypeRef p = IORegistryEntryCreateCFProperty(svc, CFSTR("idProduct"), kCFAllocatorDefault, 0);
        if (v) {
            CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &vid);
            CFRelease(v);
        }
        if (p) {
            CFNumberGetValue((CFNumberRef)p, kCFNumberSInt32Type, &pid);
            CFRelease(p);
        }
        if (vid == DIGI_VID && pid == MBOX2_PID && found == IO_OBJECT_NULL) {
            found = svc;
            IORegistryEntryGetRegistryEntryID(svc, idOut);
        } else {
            IOObjectRelease(svc);
        }
    }
    IOObjectRelease(it);
    return found;
}

/* Once a second: notice the Mbox 2 arriving, coming back reserved, or
 * disappearing. */
static void check_device(void)
{
    uint64_t id = 0;
    io_service_t svc = find_mbox2(&id);
    if (g_session) {
        if (svc == IO_OBJECT_NULL || id != g_session->entryID)
            session_stop(g_session, "the Mbox 2 was unplugged or reset", false);
    } else if (svc != IO_OBJECT_NULL) {
        if (g_expectCaptured && CFAbsoluteTimeGetCurrent() - g_capturedAt < CAPTURE_SETTLE) {
            /* give the reservation time to take effect */
        } else {
            device_appeared(svc);
        }
    }
    if (svc != IO_OBJECT_NULL)
        IOObjectRelease(svc);
    if (!g_session && g_expectCaptured && CFAbsoluteTimeGetCurrent() > g_expectUntil) {
        logf_("the Mbox 2 did not come back after being reserved; starting over");
        g_expectCaptured = false;
    }
}

static double to_db(float v) { return v > 0 ? 20.0 * log10(v) : -144.0; }

static void on_timer(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    (void)info;
    static int ticks;
    reap_sessions();
    if (g_quit) {
        if (g_session)
            session_stop(g_session, "quitting", true);
        CFRunLoopStop(CFRunLoopGetCurrent());
        return;
    }
    ++ticks;
    if (ticks % 4 == 0) /* every second */
        check_device();
    if (ticks % 20 != 0) /* status every 5 s */
        return;
    Session *s = g_session;
    if (!s) {
        logf_(g_expectCaptured ? "waiting for the reserved Mbox 2 to come back..." : "waiting for the Mbox 2...");
        return;
    }
    char fb[64] = "no clock reports";
    if (s->fbReports)
        snprintf(fb, sizeof fb, "clock %.4f-%.4f", s->fbMin, s->fbMax);
    logf_("in %.0f Hz, out %.0f Hz | levels L %.0f dB, R %.0f dB | %s | buffered in %llu out %llu | "
          "underruns %llu, overruns %llu, errors %llu%s",
          s->inFrames / 5.0, s->outFrames / 5.0, to_db(s->peak[0]), to_db(s->peak[1]), fb,
          (unsigned long long)ring_level(&g_inRing), (unsigned long long)ring_level(&g_outRing),
          (unsigned long long)s->underrunFrames, (unsigned long long)s->overruns, (unsigned long long)s->errors,
          s->errors ? kr_name(s->lastError) : "");
    s->inFrames = s->outFrames = s->underrunFrames = s->overruns = s->errors = s->fbReports = 0;
    s->fbMin = 1e9;
    s->fbMax = 0;
    s->peak[0] = s->peak[1] = 0;
}

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--monitor"))
            g_monitor = true;
        else {
            printf("usage: sudo %s [--monitor]\n", argv[0]);
            return 2;
        }
    }
    if (geteuid() != 0)
        logf_("warning: not running as root; reserving the Mbox 2 will probably fail (use sudo)");
    logf_("mbox2d started%s. Press Ctrl-C to stop.", g_monitor ? " in monitor mode (inputs 1-2 play through outputs 1-2)" : "");

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    check_device();

    CFRunLoopTimerRef timer =
        CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.25, 0.25, 0, 0, on_timer, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);

    CFRunLoopRun();

    /* let aborted transfers finish so the device is left in a clean state */
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.5, false);
    reap_sessions();
    logf_("mbox2d stopped");
    return 0;
}
