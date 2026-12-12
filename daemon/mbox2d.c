/*
 * mbox2d — the background helper for the Mbox 2 driver.
 *
 * Runs as root (it needs administrator rights to reserve the device),
 * normally started by launchd as the LaunchDaemon org.mbox2driver.helper.
 * It:
 *   - waits for the Mbox 2 to be plugged in,
 *   - starts its firmware, and starts again if the device drops off the bus,
 *   - reserves it so macOS's own usbaudiod stays off it ("capture"),
 *   - streams recording (inputs 1-2) and playback (outputs 1-2) continuously,
 *   - shares the audio, and the Mbox 2's clock, with the Core Audio driver
 *     (Mbox2.driver) through shared memory (see common/mbox2_shared.h),
 *   - gives the device back to macOS when it quits.
 *
 * Clock. Everything is timed on a "timeline" that counts the Mbox 2's
 * recorded samples. Each USB frame (1 ms of the bus clock) carries 47-49
 * recorded samples; from which frames carried how many samples the helper
 * fits a straight line, "timeline sample at USB frame F", and with
 * GetBusFrameNumber it knows the host time of every frame. It publishes that
 * as (sampleAnchor, hostAnchor, hostTicksPerSample). Playback uses the same
 * line: USB frame F carries the timeline samples that fall within it, so
 * playback runs on exactly the Mbox 2's clock. The device's own clock
 * feedback is still read and shown as a cross-check.
 *
 * Things learned with mbox2tool on macOS 26 (Apple Silicon):
 *   boot: vendor request 0x85, type 0xC0, wValue 1, 18 bytes; poll every
 *         0.5 s until byte 0 == 0x02 (about 3 s). A USB reset stops it.
 *         Firmware 1.43 (Mbox 2 Firmware Updater 1.43) disconnects itself
 *         once to a few times while starting and comes back not started;
 *         start it again each time. So the firmware is started BEFORE the
 *         device is reserved; reserving a running Mbox 2 leaves it running.
 *   reserving keeps the same registry ID; wait ~3 s, then use the device.
 *   macOS's ID-based notifications don't fire for a reserved device, so the
 *         helper looks for it once a second.
 *   recording: interface 4 alt 2, isochronous IN 0x85, max packet 296.
 *   playback: interface 2 alt 2, isochronous OUT 0x03 (async), clock
 *         feedback IN 0x83 (3 bytes, 10.14 fixed point, ~48.0).
 *   format: 2 channels, 24-bit big-endian packed, 48 kHz.
 *
 * Usage:
 *   started by launchd (see install.sh)   normal use, serves the driver
 *   sudo ./mbox2d --monitor               test: inputs play through outputs
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <math.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xpc/xpc.h>

#include "../common/mbox2_shared.h"

#ifndef MBOX2_VERSION
#define MBOX2_VERSION "dev"
#endif

#ifndef kUSBReEnumerateCaptureDeviceMask
#define kUSBReEnumerateCaptureDeviceMask (1u << 30)
#endif
#ifndef kUSBReEnumerateReleaseDeviceMask
#define kUSBReEnumerateReleaseDeviceMask (1u << 29)
#endif

#define DIGI_VID 0x0dba
#define MBOX2_PID 0x3000

#define RATE MBOX2_SAMPLE_RATE
#define CH MBOX2_CHANNELS
#define BPS 3 /* bytes per sample on the wire */
#define FRAME_BYTES (CH * BPS)
#define RING MBOX2_RING_FRAMES

#define IN_IFACE 4
#define IN_ALT 2
#define IN_EP 0x85
#define OUT_IFACE 2
#define OUT_ALT 2
#define OUT_EP 0x03
#define FB_EP 0x83

/* USB frames are 1 ms. Recording uses 2-frame transfers with 32 queued
 * (64 ms): the queue costs no latency, since each transfer hands its audio
 * over as soon as its 2 ms are done, but the helper can be held up for a
 * while without losing any. Playback uses 1-frame transfers, prepared
 * g_ahead ms before they play (--ahead, default 8): the lower, the less
 * delay, but the helper must never be held up longer than that. The helper
 * tells the driver its matching safety offsets through shared memory. */
#define IN_FRAMES 2
#define NINXFERS 32
#define OUT_FRAMES 1
#define MAX_AHEAD 24
#define DEFAULT_AHEAD 8
#define FB_FRAMES 4
#define NFBXFERS 4
#define MAX_XFER_FRAMES 4
#define MAX_PER_FRAME 49 /* 296-byte packets hold at most 49 stereo samples */

/* Monitor mode: inputs are played back this many samples later (32 ms). */
#define MONITOR_DELAY 1536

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
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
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
    case 0xe0005000: return "pipe stalled";
    default: return "?";
    }
}

/* " (last: 0x... name)" when count > 0, else "" */
static const char *errtxt(char *buf, size_t len, uint64_t count, IOReturn kr)
{
    if (!count)
        return "";
    snprintf(buf, len, " (last: 0x%08x %s)", (unsigned)kr, kr_name(kr));
    return buf;
}

static bool device_gone(IOReturn kr)
{
    return kr == kIOReturnNoDevice || kr == kIOReturnNotAttached || kr == kIOReturnNotReady ||
           kr == kIOReturnNotResponding;
}

/* ------------------------------------------------------------------ */
/* shared memory                                                       */
/* ------------------------------------------------------------------ */

static Mbox2Shared *g_shm;
static size_t g_shmSize;
static xpc_object_t g_shmObj;

static int g_ahead = DEFAULT_AHEAD; /* ms of playback prepared ahead */
static uint32_t g_rate = RATE;      /* sample rate in use (44100 or 48000) */
static bool g_reuse;                 /* restarting streams on a running Mbox 2 */

static bool shm_create(void)
{
    size_t page = (size_t)getpagesize();
    g_shmSize = (sizeof(Mbox2Shared) + page - 1) / page * page;
    void *p = mmap(NULL, g_shmSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (p == MAP_FAILED)
        return false;
    memset(p, 0, g_shmSize);
    g_shm = p;
    g_shm->magic = MBOX2_SHM_MAGIC;
    g_shm->version = MBOX2_SHM_VERSION;
    g_shm->ringFrames = RING;
    /* what the driver must allow for (see IN_FRAMES and g_ahead): recorded
     * audio arrives up to IN_FRAMES ms late plus delivery; playback must be
     * written g_ahead ms before it plays, plus margin */
    g_shm->inSafetyOffset = (uint32_t)(IN_FRAMES + 4) * (RATE / 1000);
    g_shm->outSafetyOffset = (uint32_t)(g_ahead + 2) * (RATE / 1000);
    g_shmObj = xpc_shmem_create(p, g_shmSize);
    return g_shmObj != NULL;
}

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
    if (!(f == f)) /* NaN */
        f = 0;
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
    UInt64 startFrame; /* USB frame number of frames[0] */
    UInt32 n;          /* frames in this transfer */
    IOUSBIsocFrame frames[MAX_XFER_FRAMES];
    int kind; /* 0 = recording, 1 = playback, 2 = clock feedback */
} Xfer;

#define HIST 2048 /* recent (frame, timeline) points, about 4 s */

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
    Xfer in[NINXFERS], out[MAX_AHEAD], fbx[NFBXFERS];
    UInt64 inExpect; /* USB frame the next recording transfer should start at */

    /* timeline */
    uint64_t recorded; /* timeline samples recorded so far */
    /* clock model: timeline(F) = modelSample + (F - modelFrame) * rate */
    bool modelValid;
    double modelFrame, modelSample, rate;
    UInt64 histFrame[HIST];
    uint64_t histSample[HIST];
    unsigned histN, histHead;
    /* USB frame <-> host time */
    UInt64 busFrame;
    uint64_t busHost;
    double ticksPerFrame;
    /* playback */
    float gain;      /* fades in over 2 ms when app audio starts */
    float hold[CH];  /* last sample sent, decays when app audio stops */
    bool outSynced;
    uint64_t outCursor; /* next timeline sample to send */

    /* clock feedback (cross-check only) */
    double fbMin, fbMax;
    uint64_t fbReports;

    /* statistics since the last status line */
    uint64_t inFrames, outFrames, resyncs, errors, missedFrames;
    uint64_t outFrameErrors; /* playback frames the Mbox 2 didn't take */
    IOReturn lastOutFrameError;
    int64_t minMargin; /* least time (ms) playback was handed over before it played */
    float peak[CH];
    IOReturn lastError;
    uint64_t inFrameErrors;  /* recording frames with a bad status */
    IOReturn lastInFrameError;
};

static Session *g_session;
static bool g_monitor;
static volatile sig_atomic_t g_quit;
static bool g_fadeOut; /* quitting: fade playback out before stopping */
static double g_ticksPerMs;

/* Reserving: after asking macOS to reserve the device it is reset; wait a
 * moment, then use the device that is there. */
static bool g_expectCaptured;
static int g_restarts; /* times the Mbox 2 restarted itself while starting */
static CFAbsoluteTime g_expectUntil;
static CFAbsoluteTime g_capturedAt;
#define CAPTURE_SETTLE 3.0

/* Stopped sessions wait here until their aborted transfers have completed. */
#define MAX_DYING 8
static Session *g_dying[MAX_DYING];

static void session_free(Session *s)
{
    for (int i = 0; i < NINXFERS; i++)
        free(s->in[i].buf);
    for (int i = 0; i < MAX_AHEAD; i++)
        free(s->out[i].buf);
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
    atomic_store(&g_shm->state, MBOX2_STATE_NO_DEVICE);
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

/* ------------------------------------------------------------------ */
/* clock                                                               */
/* ------------------------------------------------------------------ */

static uint64_t abstime_to_u64(AbsoluteTime t)
{
    uint64_t v;
    memcpy(&v, &t, sizeof v); /* {lo, hi} on little-endian Macs */
    return v;
}

/* Refreshes the USB frame <-> host time mapping. */
static void update_bus_time(Session *s)
{
    UInt64 frame = 0;
    AbsoluteTime at;
    if ((*s->inIntf)->GetBusFrameNumber(s->inIntf, &frame, &at) != kIOReturnSuccess)
        return;
    uint64_t host = abstime_to_u64(at);
    if (host == 0)
        return;
    if (s->busHost && frame > s->busFrame + 500) {
        /* measure the bus clock against the host clock, slowly */
        double tpf = (double)(host - s->busHost) / (double)(frame - s->busFrame);
        if (tpf > g_ticksPerMs * 0.99 && tpf < g_ticksPerMs * 1.01)
            s->ticksPerFrame += 0.1 * (tpf - s->ticksPerFrame);
    }
    s->busFrame = frame;
    s->busHost = host;
}

static double timeline_at(Session *s, double frame)
{
    return s->modelSample + (frame - s->modelFrame) * s->rate;
}

/* After each recording transfer: refine the clock line and publish it. */
static void update_clock(Session *s, UInt64 endFrame)
{
    s->histFrame[s->histHead] = endFrame;
    s->histSample[s->histHead] = s->recorded;
    s->histHead = (s->histHead + 1) % HIST;
    if (s->histN < HIST)
        s->histN++;

    if (!s->modelValid) {
        s->modelFrame = (double)endFrame;
        s->modelSample = (double)s->recorded;
        s->rate = g_rate / 1000.0;
        s->modelValid = true;
    } else {
        /* samples per USB frame, over the last few seconds */
        if (s->histN > 64) {
            unsigned oldest = (s->histHead + HIST - s->histN) % HIST;
            double df = (double)(endFrame - s->histFrame[oldest]);
            if (df > 200) {
                double r = (double)(s->recorded - s->histSample[oldest]) / df;
                if (r > g_rate / 1000.0 * 0.99 && r < g_rate / 1000.0 * 1.01)
                    s->rate += 0.05 * (r - s->rate);
            }
        }
        /* nudge the line toward the actual count */
        double pred = timeline_at(s, (double)endFrame);
        double err = (double)s->recorded - pred;
        if (fabs(err) > 96) {
            s->modelSample = (double)s->recorded; /* big jump: start the line again */
            s->resyncs++;
        } else {
            s->modelSample = pred + 0.02 * err;
        }
        s->modelFrame = (double)endFrame;
    }
    if (!s->busHost)
        return;
    double host = (double)s->busHost + (s->modelFrame - (double)s->busFrame) * s->ticksPerFrame;
    mbox2_write_clock(g_shm, s->modelSample, (uint64_t)host, s->ticksPerFrame / s->rate);
    if (atomic_load(&g_shm->state) != MBOX2_STATE_STREAMING)
        atomic_store(&g_shm->state, MBOX2_STATE_STREAMING);
}

/* ------------------------------------------------------------------ */
/* streaming                                                           */
/* ------------------------------------------------------------------ */

static IOReturn submit(Xfer *x);

static void note_error(Session *s, IOReturn kr)
{
    s->errors++;
    s->lastError = kr;
}

/* Recording frames that were lost (the helper was held up, or a packet went
 * missing): put in silence for the samples the Mbox 2 recorded meanwhile, so
 * the timeline keeps step with the USB frame numbers and the clock that Core
 * Audio follows doesn't jump. */
static void fill_lost(Session *s, UInt64 untilFrame)
{
    if (!s->modelValid)
        return;
    double target = round(timeline_at(s, (double)untilFrame));
    if (target <= (double)s->recorded)
        return;
    uint64_t n = (uint64_t)target - s->recorded;
    if (n > RING / 2)
        return; /* far too long: update_clock starts the line again */
    float *ring = g_shm->inData;
    for (uint64_t k = 0; k < n; k++) {
        uint32_t idx = (uint32_t)((s->recorded + k) & (RING - 1)) * CH;
        for (int c = 0; c < CH; c++)
            ring[idx + c] = 0;
    }
    s->recorded += n;
}

static void recording_done(Session *s, Xfer *x)
{
    float *ring = g_shm->inData;
    if (s->inExpect && x->startFrame > s->inExpect) {
        s->missedFrames += x->startFrame - s->inExpect;
        fill_lost(s, x->startFrame);
    }
    s->inExpect = x->startFrame + x->n;
    for (UInt32 i = 0; i < x->n; i++) {
        if (x->frames[i].frStatus != kIOReturnSuccess && x->frames[i].frStatus != kIOReturnUnderrun) {
            s->inFrameErrors++;
            s->lastInFrameError = x->frames[i].frStatus;
        }
        uint32_t n = x->frames[i].frActCount / FRAME_BYTES;
        if (n > MAX_PER_FRAME + 1)
            n = MAX_PER_FRAME + 1;
        if (n == 0) {
            s->missedFrames++;
            fill_lost(s, x->startFrame + (UInt64)i + 1);
            continue;
        }
        const UInt8 *p = x->buf + (size_t)i * s->inMps;
        for (uint32_t k = 0; k < n; k++) {
            uint64_t t = s->recorded + k;
            uint32_t idx = (uint32_t)(t & (RING - 1)) * CH;
            for (int c = 0; c < CH; c++) {
                float v = be24_to_float(p + k * FRAME_BYTES + c * BPS);
                ring[idx + c] = v;
                float a = fabsf(v);
                if (a > s->peak[c])
                    s->peak[c] = a;
                if (g_monitor) {
                    uint64_t mt = t + MONITOR_DELAY;
                    if (mt >= atomic_load_explicit(&g_shm->outReadPos, memory_order_relaxed))
                        g_shm->outData[(uint32_t)(mt & (RING - 1)) * CH + c] = v;
                }
            }
        }
        s->recorded += n;
        s->inFrames += n;
    }
    atomic_store_explicit(&g_shm->inWritePos, s->recorded, memory_order_release);
    if (g_monitor)
        atomic_store_explicit(&g_shm->outWriteEnd, s->recorded + MONITOR_DELAY, memory_order_release);
    update_clock(s, x->startFrame + x->n);
}

static void feedback_done(Session *s, Xfer *x)
{
    for (UInt32 i = 0; i < x->n; i++) {
        if (x->frames[i].frActCount < 3)
            continue;
        const UInt8 *b = x->buf + (size_t)i * s->fbMps;
        double v = (double)(b[0] | (b[1] << 8) | (b[2] << 16)) / 16384.0;
        if (v < 40.0 || v > 52.0)
            continue;
        s->fbReports++;
        if (v < s->fbMin)
            s->fbMin = v;
        if (v > s->fbMax)
            s->fbMax = v;
    }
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
    if (x->kind == 0)
        recording_done(s, x);
    else if (x->kind == 2)
        feedback_done(s, x);
    else
        for (UInt32 i = 0; i < x->n; i++)
            if (x->frames[i].frReqCount &&
                (x->frames[i].frStatus != kIOReturnSuccess || x->frames[i].frActCount != x->frames[i].frReqCount)) {
                s->outFrameErrors++;
                s->lastOutFrameError = x->frames[i].frStatus;
            }

    IOReturn kr = submit(x);
    if (kr != kIOReturnSuccess) {
        note_error(s, kr);
        char why[96];
        snprintf(why, sizeof why, "%s (0x%08x %s)",
                 device_gone(kr) ? "the Mbox 2 stopped responding (unplugged?)" : "could not keep streaming",
                 (unsigned)kr, kr_name(kr));
        session_stop(s, why, false);
    }
}

static void fill_playback(Session *s, Xfer *x, UInt64 startFrame);

static IOReturn schedule(Session *s, IntfIf intf, Xfer *x, UInt8 pipe, UInt64 *next, bool write)
{
    for (int tries = 0; tries < 3; tries++) {
        if (write)
            fill_playback(s, x, *next);
        x->startFrame = *next;
        IOReturn kr = write ? (*intf)->WriteIsochPipeAsync(intf, pipe, x->buf, *next, x->n, x->frames, xfer_done, x)
                            : (*intf)->ReadIsochPipeAsync(intf, pipe, x->buf, *next, x->n, x->frames, xfer_done, x);
        if (kr == kIOReturnSuccess) {
            *next += x->n;
            s->inflight++;
            if (write) {
                UInt64 now = 0;
                AbsoluteTime t;
                if ((*intf)->GetBusFrameNumber(intf, &now, &t) == kIOReturnSuccess) {
                    int64_t m = (int64_t)x->startFrame - (int64_t)now;
                    if (m < s->minMargin)
                        s->minMargin = m;
                }
            }
            return kr;
        }
        if (kr != kIOReturnIsoTooOld)
            return kr;
        /* fell behind: continue a little in the future */
        note_error(s, kr);
        UInt64 now = 0;
        AbsoluteTime t;
        if ((*intf)->GetBusFrameNumber(intf, &now, &t) == kIOReturnSuccess && now + 2 > *next)
            *next = now + 2;
        else
            *next += x->n;
    }
    return kIOReturnIsoTooOld;
}

/* Fills one playback transfer: USB frame F carries the timeline samples that
 * fall within it, so playback follows the Mbox 2's clock exactly. */
static void fill_playback(Session *s, Xfer *x, UInt64 startFrame)
{
    UInt8 *d = x->buf;
    float *ring = g_shm->outData;
    for (UInt32 i = 0; i < x->n; i++) {
        UInt64 f = startFrame + (UInt64)i;
        int n = (int)(g_rate / 1000);
        bool fromRing = false;
        if (s->modelValid) {
            uint64_t end = (uint64_t)floor(timeline_at(s, (double)(f + 1)));
            if (!s->outSynced || end < s->outCursor + 40 || end > s->outCursor + MAX_PER_FRAME + 8) {
                /* first time, or the line moved a lot: line up again */
                if (s->outSynced)
                    s->resyncs++;
                double start = timeline_at(s, (double)f);
                uint64_t cursor = start > 0 ? (uint64_t)floor(start) : 0;
                if (s->outSynced && cursor > s->outCursor) {
                    /* clear what was skipped so it can't play a lap later */
                    uint64_t gap = cursor - s->outCursor;
                    if (gap > RING / 2)
                        gap = RING / 2;
                    for (uint64_t k = cursor - gap; k < cursor; k++)
                        for (int c = 0; c < CH; c++)
                            ring[(uint32_t)(k & (RING - 1)) * CH + (uint32_t)c] = 0;
                }
                s->outCursor = cursor;
                end = s->outCursor + (uint64_t)n;
                s->outSynced = true;
            }
            n = (int)(end - s->outCursor);
            if (n > MAX_PER_FRAME)
                n = MAX_PER_FRAME;
            fromRing = true;
        }
        uint64_t writeEnd = atomic_load_explicit(&g_shm->outWriteEnd, memory_order_acquire);
        uint64_t writeStart = atomic_load_explicit(&g_shm->outWriteStart, memory_order_acquire);
        for (int k = 0; k < n; k++) {
            /* Is there app audio here? If not (no app playing, or it just
             * stopped), let the last sample die away over about 3 ms rather
             * than jump to zero; when audio starts, fade it in over 2 ms.
             * Either jump would be heard as a click. */
            uint64_t p = s->outCursor + (uint64_t)k;
            bool have = fromRing && !g_fadeOut && p >= writeStart && p < writeEnd;
            if (have) {
                s->gain += 1.0f / 96.0f;
                if (s->gain > 1.0f)
                    s->gain = 1.0f;
            } else {
                s->gain = 0;
            }
            for (int c = 0; c < CH; c++) {
                float v = 0;
                if (fromRing) {
                    uint32_t idx = (uint32_t)((s->outCursor + (uint64_t)k) & (RING - 1)) * CH + (uint32_t)c;
                    v = ring[idx];
                    ring[idx] = 0; /* played: clear it so it can't be played again */
                }
                if (have) {
                    v *= s->gain;
                } else {
                    v = s->hold[c] * 0.97f;
                    if (fabsf(v) < 1e-6f)
                        v = 0;
                }
                s->hold[c] = v;
                float_to_be24(v, d + (k * CH + c) * BPS);
            }
        }
        if (fromRing) {
            s->outCursor += (uint64_t)n;
            atomic_store_explicit(&g_shm->outReadPos, s->outCursor, memory_order_release);
        }
        d += n * FRAME_BYTES;
        s->outFrames += (uint64_t)n;
        x->frames[i].frReqCount = (UInt16)(n * FRAME_BYTES);
        x->frames[i].frActCount = 0;
        x->frames[i].frStatus = 0;
    }
}

static IOReturn submit(Xfer *x)
{
    Session *s = x->s;
    if (x->kind == 0 || x->kind == 2) {
        UInt16 mps = x->kind == 0 ? s->inMps : s->fbMps;
        for (UInt32 i = 0; i < x->n; i++) {
            x->frames[i].frReqCount = mps;
            x->frames[i].frActCount = 0;
            x->frames[i].frStatus = 0;
        }
        return x->kind == 0 ? schedule(s, s->inIntf, x, s->inPipe, &s->nextIn, false)
                            : schedule(s, s->outIntf, x, s->fbPipe, &s->nextFb, false);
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
        if (device_gone(kr)) {
            logf_("start request %d (after %.1f s): 0x%08x %s", i + 1, i * 0.5, (unsigned)kr, kr_name(kr));
            return -1;
        }
        if (kr != kIOReturnSuccess || (resp[0] != 0x01 && resp[0] != 0x02) || i == 0)
            logf_("start request %d (after %.1f s): 0x%08x %s, status 0x%02x", i + 1, i * 0.5, (unsigned)kr,
                  kr_name(kr), resp[0]);
        if (kr == kIOReturnSuccess && resp[0] == 0x02) {
            logf_("firmware running (after %.1f s)", i * 0.5);
            return 1;
        }
    }
    return 0;
}

/* Sets the sample rate on both audio endpoints; returns what the Mbox 2
 * reports back (0 if it doesn't say). */
static uint32_t get_rate(DevIf dev, UInt16 ep, IOReturn *krOut)
{
    UInt8 r[3] = { 0 };
    IOReturn kr = ctrl(dev, 0xA2, 0x81, 0x0100, ep, r, 3, NULL);
    if (krOut)
        *krOut = kr;
    return kr == kIOReturnSuccess ? (uint32_t)(r[0] | (r[1] << 8) | (r[2] << 16)) : 0;
}

/* S/PDIF input endpoint. On the Mbox 1, Linux picks the clock source with
 * this request: a sample rate = internal clock, 0 = sync to S/PDIF. A full
 * Mbox 2 with firmware 1.43 came up with its S/PDIF light blinking and its
 * inputs short of samples, so set the rate here as well. */
#define SPDIF_IN_EP 0x86

static uint32_t set_rate(DevIf dev)
{
    UInt8 rate[3] = { g_rate & 0xff, (g_rate >> 8) & 0xff, (g_rate >> 16) & 0xff };
    IOReturn ks0 = 0, ks1 = 0;
    uint32_t sp0 = get_rate(dev, SPDIF_IN_EP, &ks0);
    UInt8 rs[3] = { rate[0], rate[1], rate[2] };
    IOReturn ks = ctrl(dev, 0x22, 0x01, 0x0100, SPDIF_IN_EP, rs, 3, NULL);
    uint32_t sp1 = get_rate(dev, SPDIF_IN_EP, &ks1);
    logf_("S/PDIF input (endpoint 0x86) rate: %u Hz (0x%08x) before, set 0x%08x %s, %u Hz (0x%08x) after", sp0,
          (unsigned)ks0, (unsigned)ks, kr_name(ks), sp1, (unsigned)ks1);
    IOReturn k1 = ctrl(dev, 0x22, 0x01, 0x0100, IN_EP, rate, 3, NULL);
    IOReturn k2 = ctrl(dev, 0x22, 0x01, 0x0100, OUT_EP, rate, 3, NULL);
    UInt8 r[3] = { 0 }, o[3] = { 0 };
    uint32_t got = 0, gotOut = 0;
    if (ctrl(dev, 0xA2, 0x81, 0x0100, IN_EP, r, 3, NULL) == kIOReturnSuccess)
        got = r[0] | (r[1] << 8) | (r[2] << 16);
    if (ctrl(dev, 0xA2, 0x81, 0x0100, OUT_EP, o, 3, NULL) == kIOReturnSuccess)
        gotOut = o[0] | (o[1] << 8) | (o[2] << 16);
    logf_("sample rate %u Hz: the Mbox 2 reports %u Hz in, %u Hz out (set: 0x%08x / 0x%08x)", g_rate, got, gotOut,
          (unsigned)k1, (unsigned)k2);
    return got;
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

static void reset_shared_audio(void)
{
    atomic_store(&g_shm->state, MBOX2_STATE_NO_DEVICE);
    mbox2_write_clock(g_shm, 0, 0, 0);
    atomic_store(&g_shm->inWritePos, 0);
    atomic_store(&g_shm->outReadPos, 0);
    atomic_store(&g_shm->outWriteStart, 0);
    atomic_store(&g_shm->outWriteEnd, 0);
    memset(g_shm->inData, 0, sizeof g_shm->inData);
    memset(g_shm->outData, 0, sizeof g_shm->outData);
    atomic_fetch_add(&g_shm->seed, 1);
}

/* Called when an Mbox 2 is present and we have no session. */
static void device_appeared(io_service_t svc)
{
    if (g_session || g_quit)
        return;
    uint64_t id = 0;
    IORegistryEntryGetRegistryEntryID(svc, &id);
    /* give macOS a moment to finish setting up a device that just appeared
     * (check_device runs once a second, so this waits 1-2 s) */
    static uint64_t seenID;
    static CFAbsoluteTime seenAt;
    if (id != seenID) {
        seenID = id;
        seenAt = CFAbsoluteTimeGetCurrent();
    }
    if (!(g_expectCaptured || g_reuse) && CFAbsoluteTimeGetCurrent() - seenAt < 1.0)
        return;
    DevIf dev = device_interface(svc);
    if (!dev) {
        logf_("Mbox 2 found but could not be opened");
        return;
    }
    IOReturn kr = (*dev)->USBDeviceOpen(dev);
    bool captured = g_expectCaptured && CFAbsoluteTimeGetCurrent() < g_expectUntil;
    g_expectCaptured = false;

    if (!captured) {
        /* Start the firmware BEFORE reserving the device. Firmware 1.43
         * disconnects and reconnects itself a few times while starting, and
         * comes back not started; reserving it each time (which resets it)
         * meant it never got going. Once running, reserving leaves it
         * running. */
        logf_("Mbox 2 found (id %llx); starting its firmware", (unsigned long long)id);
        int b = boot_firmware(dev);
        if (b < 0) {
            g_restarts++;
            logf_("the Mbox 2 restarted itself while starting (firmware 1.43 does this a few times); "
                  "starting it again when it comes back (restart %d)", g_restarts);
            if (g_restarts == 12)
                logf_("it keeps restarting; try unplugging it and plugging it back in");
            (*dev)->USBDeviceClose(dev);
            (*dev)->Release(dev);
            return;
        }
        if (b == 0) {
            logf_("the firmware did not start; unplug and replug the Mbox 2");
            (*dev)->USBDeviceClose(dev);
            (*dev)->Release(dev);
            return;
        }
        logf_("firmware running%s; reserving the Mbox 2",
              g_restarts ? " after the Mbox 2 restarted itself" : "");
        kr = (*dev)->USBDeviceReEnumerate(dev, kUSBReEnumerateCaptureDeviceMask);
        if (kr != kIOReturnSuccess)
            logf_("macOS refused to reserve the Mbox 2 (0x%08x %s). Is this running as root?", (unsigned)kr,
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

    int b = 1;
    if (g_reuse) {
        g_reuse = false; /* firmware already running: just restart the streams */
    } else {
        UInt8 cfg = 0;
        if ((*dev)->GetConfiguration(dev, &cfg) == kIOReturnSuccess && cfg == 0)
            (*dev)->SetConfiguration(dev, 1);
        /* normally still running from before reserving; if reserving stopped
         * it, this starts it again */
        logf_("Mbox 2 reserved (id %llx); checking its firmware", (unsigned long long)id);
        b = boot_firmware(dev);
    }
    if (b != 1) {
        logf_(b < 0 ? "the Mbox 2 dropped off the USB bus while starting; will start it again when it returns"
                    : "the firmware did not start; unplug and replug the Mbox 2");
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return;
    }

    Session *s = calloc(1, sizeof *s);
    s->dev = dev;
    s->entryID = id;
    s->minMargin = INT64_MAX;
    s->fbMin = 1e9;
    s->ticksPerFrame = g_ticksPerMs;
    s->rate = g_rate / 1000.0;
    s->inIntf = open_stream(s, IN_IFACE, IN_ALT, &s->inSrc);
    s->outIntf = open_stream(s, OUT_IFACE, OUT_ALT, &s->outSrc);
    if (!s->inIntf || !s->outIntf || !find_pipe(s->inIntf, IN_EP, &s->inPipe, &s->inMps) ||
        !find_pipe(s->outIntf, OUT_EP, &s->outPipe, &s->outMps) || !find_pipe(s->outIntf, FB_EP, &s->fbPipe, &s->fbMps)) {
        g_session = s;
        session_stop(s, "could not open the audio streams", true);
        return;
    }
    uint32_t got = set_rate(dev);
    reset_shared_audio();
    atomic_store(&g_shm->currentRate, got ? got : g_rate);

    update_bus_time(s);
    /* far enough ahead that queueing all the transfers below (about 40) can't
     * outrun it; starting too close caused "frame too old" at start-up */
    UInt64 start = s->busFrame + 20;
    s->nextIn = s->nextOut = s->nextFb = start;
    g_session = s;
    for (int i = 0; i < NINXFERS && !s->dead; i++) {
        s->in[i] = (Xfer){ .s = s, .n = IN_FRAMES, .buf = calloc(IN_FRAMES, s->inMps), .kind = 0 };
        if (submit(&s->in[i]) != kIOReturnSuccess)
            session_stop(s, "could not start recording", true);
    }
    for (int i = 0; i < g_ahead && !s->dead; i++) {
        s->out[i] = (Xfer){ .s = s, .n = OUT_FRAMES, .buf = calloc(OUT_FRAMES, s->outMps), .kind = 1 };
        if (submit(&s->out[i]) != kIOReturnSuccess)
            session_stop(s, "could not start playback", true);
    }
    for (int i = 0; i < NFBXFERS && !s->dead; i++) {
        s->fbx[i] = (Xfer){ .s = s, .n = FB_FRAMES, .buf = calloc(FB_FRAMES, s->fbMps), .kind = 2 };
        if (submit(&s->fbx[i]) != kIOReturnSuccess)
            session_stop(s, "could not start clock feedback", true);
    }
    if (!s->dead)
        g_restarts = 0;
    if (!s->dead)
        logf_("streaming: inputs 1-2 and outputs 1-2 at %s kHz%s", g_rate == 44100 ? "44.1" : "48",
              g_monitor ? " (monitor: inputs go to outputs)" : "");
}

/* ------------------------------------------------------------------ */
/* finding the device                                                  */
/* ------------------------------------------------------------------ */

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
    for (int i = 0; i < MAX_DYING; i++)
        if (g_dying[i] && !g_session)
            return; /* wait until the last session has let go of the device */
    uint64_t id = 0;
    io_service_t svc = find_mbox2(&id);
    if (g_session) {
        if (svc == IO_OBJECT_NULL || id != g_session->entryID)
            session_stop(g_session, "the Mbox 2 was unplugged or reset", false);
    } else if (svc != IO_OBJECT_NULL) {
        if (!(g_expectCaptured && CFAbsoluteTimeGetCurrent() - g_capturedAt < CAPTURE_SETTLE))
            device_appeared(svc);
    }
    if (svc != IO_OBJECT_NULL)
        IOObjectRelease(svc);
    if (!g_session && g_expectCaptured && CFAbsoluteTimeGetCurrent() > g_expectUntil) {
        logf_("the Mbox 2 did not come back after being reserved; starting over");
        g_expectCaptured = false;
    }
}

/* ------------------------------------------------------------------ */
/* XPC: hand the shared memory to the Core Audio driver                */
/* ------------------------------------------------------------------ */

static uid_t g_coreaudioUID = (uid_t)-1;

static void handle_peer(xpc_connection_t peer)
{
    uid_t uid = xpc_connection_get_euid(peer);
    pid_t pid = xpc_connection_get_pid(peer);
    /* Only macOS's audio service may have the audio: otherwise any program
     * could listen to the Mbox 2's inputs without microphone permission. */
    if (uid != 0 && uid != g_coreaudioUID) {
        logf_("refused a connection from process %d (user %u): only Core Audio may connect", pid, uid);
        xpc_connection_cancel(peer);
        return;
    }
    xpc_connection_set_event_handler(peer, ^(xpc_object_t msg) {
        if (xpc_get_type(msg) != XPC_TYPE_DICTIONARY)
            return;
        const char *op = xpc_dictionary_get_string(msg, "op");
        xpc_object_t reply = xpc_dictionary_create_reply(msg);
        if (!reply)
            return;
        if (op && !strcmp(op, "hello")) {
            xpc_dictionary_set_uint64(reply, "version", MBOX2_SHM_VERSION);
            xpc_dictionary_set_value(reply, "shm", g_shmObj);
            logf_("Core Audio driver connected (process %d)", pid);
        }
        xpc_connection_send_message(peer, reply);
        xpc_release(reply);
    });
    xpc_connection_resume(peer);
}

static void start_xpc(void)
{
    struct passwd *pw = getpwnam("_coreaudiod");
    if (pw)
        g_coreaudioUID = pw->pw_uid;
    dispatch_queue_t q = dispatch_queue_create("mbox2d.xpc", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener =
        xpc_connection_create_mach_service(MBOX2_SERVICE_NAME, q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) == XPC_TYPE_CONNECTION)
            handle_peer((xpc_connection_t)peer);
    });
    xpc_connection_resume(listener);
    logf_("waiting for the Core Audio driver on %s", MBOX2_SERVICE_NAME);
}

/* ------------------------------------------------------------------ */
/* status, main                                                        */
/* ------------------------------------------------------------------ */

static double to_db(float v) { return v > 0 ? 20.0 * log10(v) : -144.0; }

/* USB audio must be resubmitted every few milliseconds, so this thread asks
 * for the same kind of real-time scheduling Core Audio's own threads get. It
 * uses very little time per wake-up. */
static void make_realtime(void)
{
    thread_time_constraint_policy_data_t p;
    p.period = (uint32_t)(4 * g_ticksPerMs);
    p.computation = (uint32_t)(1 * g_ticksPerMs);
    p.constraint = (uint32_t)(4 * g_ticksPerMs);
    p.preemptible = 1;
    kern_return_t kr = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                                         (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (kr != KERN_SUCCESS)
        logf_("note: could not give the helper real-time priority (%d)", kr);
}

static void on_timer(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    (void)info;
    static int ticks;
    reap_sessions();
    if (g_quit) {
        /* let playback fade out (one timer tick, 250 ms) before stopping */
        if (g_session && !g_fadeOut) {
            g_fadeOut = true;
            return;
        }
        if (g_session)
            session_stop(g_session, "quitting", true);
        CFRunLoopStop(CFRunLoopGetCurrent());
        return;
    }
    /* the driver asked for another sample rate */
    uint32_t req = atomic_load(&g_shm->requestedRate);
    if ((req == 44100 || req == 48000) && req != g_rate) {
        g_rate = req;
        if (g_session) {
            session_stop(g_session, req == 44100 ? "switching to 44.1 kHz" : "switching to 48 kHz", false);
            g_reuse = true; /* same device, firmware still running */
            g_expectCaptured = true;
            g_capturedAt = CFAbsoluteTimeGetCurrent() - CAPTURE_SETTLE;
            g_expectUntil = CFAbsoluteTimeGetCurrent() + 20;
        }
    }
    ++ticks;
    if (ticks % 4 == 0) { /* every second */
        check_device();
        if (g_session)
            update_bus_time(g_session);
    }
    int every = g_monitor ? 20 : 120; /* status every 5 s when testing, else every 30 s */
    if (ticks % every != 0)
        return;
    double secs = every / 4.0;
    Session *s = g_session;
    if (!s) {
        logf_(g_expectCaptured ? "waiting for the reserved Mbox 2 to come back..." : "waiting for the Mbox 2...");
        return;
    }
    char fb[64] = "no feedback", e1[64], e2[64], e3[64];
    if (s->fbReports)
        snprintf(fb, sizeof fb, "feedback %.3f-%.3f", s->fbMin, s->fbMax);
    uint64_t late = atomic_exchange(&g_shm->driverLateFrames, 0);
    uint64_t missing = atomic_exchange(&g_shm->driverMissingFrames, 0);
    logf_("in %.0f Hz, out %.0f Hz | clock %.4f samples/ms (%s) | levels L %.0f dB, R %.0f dB | "
          "app using it: %s | playback ahead %d ms, closest %lld ms | late %llu, missing %llu, resyncs %llu, "
          "lost USB frames %llu (bad %llu%s), failed playback frames %llu%s, errors %llu%s",
          s->inFrames / secs, s->outFrames / secs, s->rate, fb, to_db(s->peak[0]), to_db(s->peak[1]),
          atomic_load(&g_shm->driverIORunning) ? "yes" : "no", g_ahead,
          (long long)(s->minMargin == INT64_MAX ? 0 : s->minMargin), (unsigned long long)late, (unsigned long long)missing,
          (unsigned long long)s->resyncs, (unsigned long long)s->missedFrames,
          (unsigned long long)s->inFrameErrors, errtxt(e1, sizeof e1, s->inFrameErrors, s->lastInFrameError),
          (unsigned long long)s->outFrameErrors, errtxt(e2, sizeof e2, s->outFrameErrors, s->lastOutFrameError),
          (unsigned long long)s->errors, errtxt(e3, sizeof e3, s->errors, s->lastError));
    s->inFrames = s->outFrames = s->resyncs = s->missedFrames = s->errors = s->fbReports = 0;
    s->outFrameErrors = s->inFrameErrors = 0;
    s->minMargin = INT64_MAX;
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
        else if (!strcmp(argv[i], "--rate") && i + 1 < argc &&
                 (atoi(argv[i + 1]) == 44100 || atoi(argv[i + 1]) == 48000))
            g_rate = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ahead") && i + 1 < argc && atoi(argv[i + 1]) >= 2 &&
                 atoi(argv[i + 1]) <= MAX_AHEAD)
            g_ahead = atoi(argv[++i]);
        else {
            printf("usage: sudo %s --monitor [--ahead MS] [--rate 44100|48000]   (normal use: install.sh)\n"
                   "  --ahead MS  prepare playback MS milliseconds before it plays (2-%d, default %d)\n",
                   argv[0], MAX_AHEAD, DEFAULT_AHEAD);
            return 2;
        }
    }
    const char *svc = getenv("XPC_SERVICE_NAME");
    bool underLaunchd = svc && !strcmp(svc, MBOX2_SERVICE_NAME);
    if (!underLaunchd && !g_monitor) {
        printf("mbox2d is normally started by launchd (run install.sh). To test it on its own: sudo %s --monitor\n",
               argv[0]);
        return 2;
    }
    if (geteuid() != 0)
        logf_("warning: not running as root; reserving the Mbox 2 will probably fail (use sudo)");

    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    g_ticksPerMs = 1e6 * (double)tb.denom / (double)tb.numer;

    make_realtime();
    if (!shm_create()) {
        logf_("could not create shared memory");
        return 1;
    }
    logf_("mbox2d %s started (playback prepared %d ms ahead)%s", MBOX2_VERSION, g_ahead, g_monitor ? " in monitor mode (inputs 1-2 play through outputs 1-2). Press Ctrl-C to stop." : "");

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    if (underLaunchd)
        start_xpc();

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
