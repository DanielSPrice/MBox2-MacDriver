/*
 * mbox2tool — step 1 of a modern macOS driver for the Digidesign Mbox 2 (USB).
 *
 * A user-space command-line tool: no kernel extension, no special
 * entitlements. It talks to the Mbox 2 through IOKit's user-space USB API
 * so we can find out, on current macOS, whether we can:
 *   1. see the device              (mbox2tool info)
 *   2. start its on-board firmware (mbox2tool boot)
 *   3. check whether the firmware is running (mbox2tool status)
 *   4. set 48 kHz                  (mbox2tool setrate)
 *   5. stream audio from its inputs into a WAV file (mbox2tool record 5 out.wav)
 *
 * The boot sequence and stream format come from the Linux kernel's
 * open-source support for this device (sound/usb/quirks.c,
 * snd_usb_mbox2_boot_quirk, and sound/usb/quirks-table.h):
 *   - boot: vendor request 0x85, bmRequestType 0xC0, wValue 1, wIndex 0,
 *     18 bytes; poll every 0.5 s until byte 0 == 0x02 (ready).
 *     The descriptors do not change after boot (seen on macOS 26).
 *   - capture: interface 4, alt setting 2, isochronous IN endpoint 0x85,
 *     2 channels, 24-bit big-endian packed (3 bytes/sample), 48 kHz.
 *   - playback: interface 2, alt setting 2, isochronous OUT endpoint 0x03,
 *     same format, paced by clock feedback from endpoint 0x83.
 *
 * Build:  make            (needs Xcode Command Line Tools: xcode-select --install)
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DIGI_VID 0x0dba
#define MBOX2_PID 0x3000

#define CAPTURE_IFACE 4
#define CAPTURE_ALT 2
#define CAPTURE_EP 0x85
#define PLAYBACK_EP 0x03
#define SAMPLE_RATE 48000
#define CHANNELS 2
#define BYTES_PER_SAMPLE 3

/* "Capture": macOS keeps its own drivers (including Apple's usbaudiod) off a
 * device so one program can use it. Made for virtual machine apps. */
#ifndef kUSBReEnumerateCaptureDeviceMask
#define kUSBReEnumerateCaptureDeviceMask (1u << 30)
#endif
#ifndef kUSBReEnumerateReleaseDeviceMask
#define kUSBReEnumerateReleaseDeviceMask (1u << 29)
#endif

typedef IOUSBDeviceInterface650 **DevIf;
typedef IOUSBInterfaceInterface650 **IntfIf;

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static const char *kr_name(IOReturn kr)
{
    switch ((unsigned)kr) {
    case kIOReturnSuccess: return "success";
    case kIOReturnExclusiveAccess: return "exclusive access (another driver has it open)";
    case kIOReturnNotOpen: return "not open";
    case kIOReturnNoDevice: return "no device";
    case kIOReturnNotResponding: return "not responding";
    case kIOReturnTimeout: return "timeout";
    case kIOReturnNotPermitted: return "not permitted";
    case kIOReturnNotPrivileged: return "not privileged";
    case kIOReturnBadArgument: return "bad argument";
    case kIOReturnUnderrun: return "underrun (short data, normal for isochronous)";
    case kIOReturnOverrun: return "overrun";
    case kIOReturnIsoTooOld: return "isochronous frame too old";
    case kIOReturnIsoTooNew: return "isochronous frame too new";
    case kIOReturnAborted: return "aborted";
    case kIOReturnUnsupported: return "unsupported";
    case kIOReturnNotAttached: return "device not attached";
    case kIOReturnNotReady: return "device not ready";
    case kIOUSBPipeStalled: return "pipe stalled (device rejected the request)";
    case kIOUSBTransactionTimeout: return "USB transaction timeout";
    default: return "?";
    }
}

/* Wall-clock time with milliseconds, so output from two programs running at
 * once (watch and boot) can be lined up. */
static const char *stamp(void)
{
    static char buf[32];
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);
    snprintf(buf, sizeof buf, "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));
    return buf;
}

static void print_kr(const char *what, IOReturn kr)
{
    printf("  %-34s -> 0x%08x %s\n", what, (unsigned)kr, kr_name(kr));
}

static void hexdump(const UInt8 *p, unsigned len, const char *indent)
{
    for (unsigned i = 0; i < len; i += 16) {
        printf("%s%04x:", indent, i);
        for (unsigned j = i; j < i + 16 && j < len; j++)
            printf(" %02x", p[j]);
        printf("\n");
    }
}

/* ------------------------------------------------------------------ */
/* finding and opening the device                                      */
/* ------------------------------------------------------------------ */

static SInt32 int_prop(io_registry_entry_t e, CFStringRef key)
{
    SInt32 v = -1;
    CFTypeRef p = IORegistryEntryCreateCFProperty(e, key, kCFAllocatorDefault, 0);
    if (p) {
        if (CFGetTypeID(p) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)p, kCFNumberSInt32Type, &v);
        CFRelease(p);
    }
    return v;
}

static void str_prop(io_registry_entry_t e, char *out, size_t outlen)
{
    const CFStringRef keys[] = { CFSTR("USB Product Name"), CFSTR("kUSBProductString") };
    out[0] = 0;
    for (int i = 0; i < 2 && !out[0]; i++) {
        CFTypeRef p = IORegistryEntryCreateCFProperty(e, keys[i], kCFAllocatorDefault, 0);
        if (p) {
            if (CFGetTypeID(p) == CFStringGetTypeID())
                CFStringGetCString((CFStringRef)p, out, (CFIndex)outlen, kCFStringEncodingUTF8);
            CFRelease(p);
        }
    }
    if (!out[0])
        IORegistryEntryGetName(e, out);
}

/* Goes through every USB device macOS knows about and returns the first one
 * with Digidesign's vendor ID (0x0dba), preferring the Mbox 2's product ID.
 * (Asking macOS to match on the vendor ID alone does not work: its USB
 * matching rules need more than a vendor ID, so we check the IDs ourselves.)
 * listAll: print every USB device seen. Caller releases the service. */
static io_service_t find_device_ex(int verbose, int listAll)
{
    const char *classes[] = { "IOUSBHostDevice", "IOUSBDevice" };
    io_service_t best = IO_OBJECT_NULL;
    int seen = 0;

    for (unsigned c = 0; c < 2 && seen == 0; c++) {
        CFMutableDictionaryRef match = IOServiceMatching(classes[c]);
        if (!match)
            continue;
        io_iterator_t it = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(MACH_PORT_NULL, match, &it) != KERN_SUCCESS)
            continue;
        io_service_t svc;
        while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
            seen++;
            SInt32 vid = int_prop(svc, CFSTR("idVendor"));
            SInt32 pid = int_prop(svc, CFSTR("idProduct"));
            char name[256];
            str_prop(svc, name, sizeof name);
            if (listAll)
                printf("  USB device: vendor 0x%04x product 0x%04x  \"%s\"%s\n", (unsigned)vid & 0xffff,
                       (unsigned)pid & 0xffff, name, vid == DIGI_VID ? "  <- Digidesign" : "");
            if (vid != DIGI_VID) {
                IOObjectRelease(svc);
                continue;
            }
            if (verbose && !listAll)
                printf("Found Digidesign USB device: product 0x%04x \"%s\"%s\n", (unsigned)pid & 0xffff,
                       name, pid == MBOX2_PID ? "  <- Mbox 2" : "");
            if (best == IO_OBJECT_NULL || pid == MBOX2_PID) {
                if (best != IO_OBJECT_NULL)
                    IOObjectRelease(best);
                best = svc;
            } else {
                IOObjectRelease(svc);
            }
        }
        IOObjectRelease(it);
    }
    if (listAll)
        printf("  (%d USB device(s) in total)\n", seen);
    return best;
}

static io_service_t find_device(int verbose)
{
    return find_device_ex(verbose, 0);
}

static int cmd_list(void)
{
    printf("== list: every USB device macOS reports ==\n");
    io_service_t s = find_device_ex(0, 1);
    if (s == IO_OBJECT_NULL) {
        printf("RESULT: no device with Digidesign's vendor ID 0x0dba.\n");
        return 1;
    }
    IOObjectRelease(s);
    printf("RESULT: Digidesign device found.\n");
    return 0;
}

static DevIf open_device_interface(io_service_t svc)
{
    IOCFPlugInInterface **plug = NULL;
    SInt32 score = 0;
    IOReturn kr = IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID,
                                                    kIOCFPlugInInterfaceID, &plug, &score);
    if (kr != kIOReturnSuccess || !plug) {
        print_kr("create device plug-in", kr);
        return NULL;
    }
    DevIf dev = NULL;
    HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650),
                                         (LPVOID *)&dev);
    IODestroyPlugInInterface(plug);
    if (hr != 0 || !dev) {
        printf("  could not get the USB device interface (0x%08x)\n", (unsigned)hr);
        return NULL;
    }
    return dev;
}

/* Finds the device, gets an interface to it and tries to open it.
 * Opening is not always needed for control requests, so failure to open
 * is reported but not fatal. */
static DevIf get_device(int verbose, int *opened)
{
    io_service_t svc = find_device(verbose);
    if (svc == IO_OBJECT_NULL) {
        printf("No Digidesign USB device found. Every USB device macOS reports:\n");
        IOObjectRelease(find_device_ex(0, 1));
        return NULL;
    }
    DevIf dev = open_device_interface(svc);
    IOObjectRelease(svc);
    if (!dev)
        return NULL;
    IOReturn kr = (*dev)->USBDeviceOpen(dev);
    if (verbose || kr != kIOReturnSuccess)
        print_kr("open device", kr);
    *opened = (kr == kIOReturnSuccess);
    return dev;
}

static void put_device(DevIf dev, int opened)
{
    if (!dev)
        return;
    if (opened)
        (*dev)->USBDeviceClose(dev);
    (*dev)->Release(dev);
}

static IOReturn ctrl(DevIf dev, UInt8 type, UInt8 req, UInt16 val, UInt16 idx,
                     void *buf, UInt16 len, UInt32 *done)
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

/* ------------------------------------------------------------------ */
/* descriptors                                                         */
/* ------------------------------------------------------------------ */

/* Reads the configuration descriptor straight from the device (not the
 * copy macOS cached when the device was plugged in). */
static UInt8 *read_config(DevIf dev, UInt16 *lenOut)
{
    UInt8 hdr[9];
    UInt32 done = 0;
    IOReturn kr = ctrl(dev, 0x80, 0x06, 0x0200, 0, hdr, sizeof hdr, &done);
    if (kr != kIOReturnSuccess || done < 4) {
        print_kr("read configuration header", kr);
        return NULL;
    }
    UInt16 total = (UInt16)(hdr[2] | (hdr[3] << 8));
    UInt8 *buf = calloc(1, total);
    kr = ctrl(dev, 0x80, 0x06, 0x0200, 0, buf, total, &done);
    if (kr != kIOReturnSuccess) {
        print_kr("read configuration descriptor", kr);
        free(buf);
        return NULL;
    }
    *lenOut = (UInt16)done;
    return buf;
}

static void print_device_descriptor(DevIf dev)
{
    UInt8 d[18];
    UInt32 done = 0;
    IOReturn kr = ctrl(dev, 0x80, 0x06, 0x0100, 0, d, sizeof d, &done);
    if (kr != kIOReturnSuccess || done < 18) {
        print_kr("read device descriptor", kr);
        return;
    }
    printf("Device descriptor (read live from the device):\n");
    printf("  USB version %x.%02x, vendor 0x%04x, product 0x%04x, device release %x.%02x, %u configuration(s)\n",
           d[3], d[2], d[8] | (d[9] << 8), d[10] | (d[11] << 8), d[13], d[12], d[17]);
    UInt8 speed = 0;
    if ((*dev)->GetDeviceSpeed(dev, &speed) == kIOReturnSuccess)
        printf("  bus speed: %s\n", speed == kUSBDeviceSpeedLow ? "low" : speed == kUSBDeviceSpeedFull ? "full (USB 1.1)" : speed == kUSBDeviceSpeedHigh ? "high (USB 2.0)" : "other");
}

static void print_config(const UInt8 *p, UInt16 len)
{
    printf("Configuration descriptor (read live from the device), %u bytes:\n", len);
    unsigned off = 0;
    while (off + 2 <= len) {
        UInt8 bl = p[off], ty = p[off + 1];
        if (bl < 2 || off + bl > len) {
            printf("  [malformed descriptor at offset %u]\n", off);
            break;
        }
        const UInt8 *d = p + off;
        switch (ty) {
        case 2:
            printf("  CONFIGURATION value %u, %u interface(s), attributes 0x%02x, max power %u mA\n",
                   d[5], d[4], d[7], d[8] * 2);
            break;
        case 4:
            printf("  INTERFACE %u alt %u: %u endpoint(s), class 0x%02x subclass 0x%02x protocol 0x%02x\n",
                   d[2], d[3], d[4], d[5], d[6], d[7]);
            break;
        case 5: {
            const char *tt[] = { "control", "isochronous", "bulk", "interrupt" };
            const char *st[] = { "", " async", " adaptive", " sync" };
            UInt8 a = d[3];
            printf("    ENDPOINT 0x%02x %s %s%s, max packet %u, interval %u\n", d[2],
                   (d[2] & 0x80) ? "IN " : "OUT", tt[a & 3], (a & 3) == 1 ? st[(a >> 2) & 3] : "",
                   d[4] | (d[5] << 8), d[6]);
            break;
        }
        default:
            printf("    descriptor type 0x%02x, %u bytes:", ty, bl);
            for (unsigned i = 2; i < bl && i < 24; i++)
                printf(" %02x", d[i]);
            printf(bl > 24 ? " ...\n" : "\n");
        }
        off += bl;
    }
}

/* What macOS itself sees: the interface objects it created, and any driver
 * that has attached to them (for example Apple's own USB audio driver). */
static void print_children(io_registry_entry_t e, int depth)
{
    io_iterator_t it = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(e, kIOServicePlane, &it) != KERN_SUCCESS)
        return;
    io_registry_entry_t c;
    while ((c = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        io_name_t cls;
        IOObjectGetClass(c, cls);
        printf("  %*s%s", depth * 2, "", cls);
        CFTypeRef n = IORegistryEntryCreateCFProperty(c, CFSTR("bInterfaceNumber"), kCFAllocatorDefault, 0);
        if (n) {
            SInt32 v = 0;
            CFNumberGetValue((CFNumberRef)n, kCFNumberSInt32Type, &v);
            printf(" (interface %d)", (int)v);
            CFRelease(n);
        }
        CFTypeRef who = IORegistryEntryCreateCFProperty(c, CFSTR("IOUserClientCreator"), kCFAllocatorDefault, 0);
        if (who) {
            char buf[256] = "";
            if (CFGetTypeID(who) == CFStringGetTypeID())
                CFStringGetCString((CFStringRef)who, buf, sizeof buf, kCFStringEncodingUTF8);
            printf("   <- held by program: %s", buf);
            CFRelease(who);
        }
        printf("\n");
        if (depth < 3)
            print_children(c, depth + 1);
        IOObjectRelease(c);
    }
    IOObjectRelease(it);
}

static int cmd_info(void)
{
    printf("== info ==\n");
    io_service_t svc = find_device(1);
    if (svc == IO_OBJECT_NULL) {
        printf("No Digidesign USB device found. Every USB device macOS reports:\n");
        IOObjectRelease(find_device_ex(0, 1));
        return 1;
    }
    printf("What macOS created for it (drivers and interfaces):\n");
    print_children(svc, 0);
    IOObjectRelease(svc);

    int opened = 0;
    DevIf dev = get_device(0, &opened);
    if (!dev)
        return 1;
    print_device_descriptor(dev);
    UInt16 len = 0;
    UInt8 *cfg = read_config(dev, &len);
    if (cfg) {
        print_config(cfg, len);
        printf("Raw configuration descriptor:\n");
        hexdump(cfg, len, "    ");
        free(cfg);
    }
    put_device(dev, opened);
    return 0;
}

/* ------------------------------------------------------------------ */
/* boot / re-enumerate / sample rate                                   */
/* ------------------------------------------------------------------ */

/* Sends the boot request (Linux: snd_usb_mbox2_boot_quirk) until the device
 * answers 0x02 = ready. If it is already running, the first answer is 0x02.
 * Returns 1 when ready. */
static int boot_device(DevIf dev)
{
    UInt8 resp[0x12];
    int ready = 0;
    for (int i = 0; i < 12 && !ready; i++) {
        if (i > 0)
            usleep(500000);
        memset(resp, 0, sizeof resp);
        UInt32 done = 0;
        IOReturn kr = ctrl(dev, 0xC0, 0x85, 0x0001, 0x0000, resp, sizeof resp, &done);
        printf("  %s  boot request %d -> 0x%08x %s, %u bytes, status byte 0x%02x (%s)\n", stamp(), i + 1,
               (unsigned)kr, kr_name(kr), (unsigned)done, resp[0],
               resp[0] == 0x02 ? "ready" : resp[0] == 0x01 ? "still loading" : "unexpected");
        if (kr == kIOReturnSuccess && done > 0)
            hexdump(resp, done, "      ");
        if (resp[0] == 0x02)
            ready = 1;
        if (kr == kIOReturnNoDevice || kr == kIOReturnNotAttached || kr == kIOReturnNotReady ||
            kr == kIOReturnNotResponding) {
            printf("  the Mbox 2 dropped off the USB bus during startup\n");
            return -1;
        }
    }
    return ready;
}

/* Finds the device and starts its firmware, retrying if it drops off the
 * bus while starting. With capture, first asks macOS to reserve the device
 * for this program. Returns an open device, or NULL. */
static DevIf start_device(int capture, int *opened)
{
    int captured = 0;
    for (int attempt = 1; attempt <= 4; attempt++) {
        DevIf dev = get_device(0, opened);
        if (!dev)
            return NULL;
        if (capture && !captured) {
            if (geteuid() != 0)
                printf("  note: not running as administrator (sudo); capture will probably be refused\n");
            IOReturn kr = (*dev)->USBDeviceReEnumerate(dev, kUSBReEnumerateCaptureDeviceMask);
            print_kr("reserve device for this program", kr);
            put_device(dev, *opened);
            if (kr != kIOReturnSuccess) {
                printf("RESULT: macOS refused to reserve the device.\n");
                return NULL;
            }
            captured = 1;
            printf("  waiting 3 seconds for the device to come back...\n");
            sleep(3);
            attempt--;
            continue;
        }
        if (captured) {
            UInt8 cfg = 0;
            IOReturn kr = (*dev)->GetConfiguration(dev, &cfg);
            printf("  current configuration: %u (0x%08x)\n", cfg, (unsigned)kr);
            if (cfg == 0) {
                kr = (*dev)->SetConfiguration(dev, 1);
                print_kr("select configuration 1", kr);
            }
        }
        int r = boot_device(dev);
        if (r == 1)
            return dev;
        put_device(dev, *opened);
        if (r == 0)
            return NULL;
        printf("  waiting 3 seconds and trying again (attempt %d of 4)...\n", attempt + 1);
        sleep(3);
    }
    return NULL;
}

static void finish_device(DevIf dev, int opened, int capture)
{
    if (dev && capture) {
        IOReturn kr = (*dev)->USBDeviceReEnumerate(dev, kUSBReEnumerateReleaseDeviceMask);
        print_kr("give the device back to macOS", kr);
    }
    put_device(dev, opened);
}

static int cmd_status(void)
{
    printf("== status ==\n");
    int opened = 0;
    DevIf dev = get_device(0, &opened);
    if (!dev)
        return 1;
    UInt8 resp[0x12] = { 0 };
    UInt32 done = 0;
    IOReturn kr = ctrl(dev, 0xC0, 0x85, 0x0001, 0x0000, resp, sizeof resp, &done);
    printf("  %s\n", stamp());
    print_kr("ask for firmware status", kr);
    printf("RESULT: status byte 0x%02x = %s\n", resp[0],
           resp[0] == 0x02 ? "firmware already running" : resp[0] == 0x01 ? "firmware was NOT running (now starting)" : "unknown");
    put_device(dev, opened);
    return 0;
}

static int cmd_boot(void)
{
    printf("== boot ==\n");
    int opened = 0;
    DevIf dev = start_device(0, &opened);
    if (!dev) {
        printf("RESULT: the Mbox 2 did not report ready.\n");
        return 1;
    }
    printf("RESULT: the Mbox 2 reports its firmware is running.\n");
    put_device(dev, opened);
    return 0;
}

/* Prints, with times, every time the Mbox 2 appears on or leaves the USB
 * bus, its registry ID (a new ID = macOS detected it afresh) and its device
 * release. Sends nothing to the device. */
static int cmd_watch(int seconds)
{
    printf("== watch (%d s) ==\n", seconds);
    uint64_t lastID = 0;
    int present = -1, changes = 0;
    for (int t = 0; t < seconds * 20; t++) {
        io_service_t svc = find_device(0);
        uint64_t id = 0;
        if (svc != IO_OBJECT_NULL) {
            IORegistryEntryGetRegistryEntryID(svc, &id);
            if (present != 1 || id != lastID) {
                SInt32 rel = int_prop(svc, CFSTR("bcdDevice"));
                char name[256];
                str_prop(svc, name, sizeof name);
                printf("  %s  present: \"%s\" id %llx, device release %x.%02x%s\n", stamp(), name,
                       (unsigned long long)id, (unsigned)(rel >> 8) & 0xff, (unsigned)rel & 0xff,
                       present == -1 ? "" : "   <- came back");
                if (present != -1)
                    changes++;
            }
            IOObjectRelease(svc);
            present = 1;
            lastID = id;
        } else {
            if (present != 0) {
                printf("  %s  GONE from the USB bus\n", stamp());
                if (present != -1)
                    changes++;
            }
            present = 0;
        }
        usleep(50000);
    }
    printf("RESULT: %d change(s) in %d s; the Mbox 2 is %s.\n", changes, seconds,
           present == 1 ? "present" : "NOT present");
    return 0;
}

static uint64_t entry_id(io_service_t svc)
{
    uint64_t id = 0;
    IORegistryEntryGetRegistryEntryID(svc, &id);
    return id;
}

static int ask_status(DevIf dev, const char *when)
{
    UInt8 resp[0x12] = { 0 };
    UInt32 done = 0;
    IOReturn kr = ctrl(dev, 0xC0, 0x85, 0x0001, 0x0000, resp, sizeof resp, &done);
    printf("  %s  start/status request %s -> 0x%08x %s, %u bytes:", stamp(), when, (unsigned)kr, kr_name(kr),
           (unsigned)done);
    for (UInt32 i = 0; i < done && i < sizeof resp; i++)
        printf(" %02x", resp[i]);
    printf("%s\n", kr != kIOReturnSuccess ? "" : resp[0] == 0x02 ? "  (= running)" : resp[0] == 0x01 ? "  (= loading)" : "  (= unexpected)");
    return kr == kIOReturnSuccess ? resp[0] : -1;
}

static void describe_live(DevIf dev, int full)
{
    print_device_descriptor(dev);
    UInt16 len = 0;
    UInt8 *cfg = read_config(dev, &len);
    if (cfg) {
        if (full || len != 646) {
            print_config(cfg, len);
            printf("Raw configuration descriptor:\n");
            hexdump(cfg, len, "    ");
        } else {
            printf("Configuration descriptor: %u bytes (same size as before starting)\n", len);
        }
        free(cfg);
    }
}

/* What does the Mbox 2 do after ONE start request? Sends it once (or, with
 * poll, every 0.5 s as the helper and Linux do), then watches the bus for
 * SECONDS. If the device leaves and comes back, describes what came back and
 * asks once whether the firmware is running. Never resets the device. */
static int cmd_starttest(int poll, int captureAfter, int seconds)
{
    printf("== starttest (%s%s, %d s) ==\n", poll ? "asking every 0.5 s" : "one start request",
           captureAfter ? ", then reserve it once running" : "", seconds);
    int captures = 0;
    io_service_t svc = find_device(1);
    if (svc == IO_OBJECT_NULL) {
        printf("RESULT: no Mbox 2 found.\n");
        return 1;
    }
    uint64_t id = entry_id(svc);
    IOObjectRelease(svc);
    int opened = 0;
    DevIf dev = get_device(0, &opened);
    if (!dev)
        return 1;
    printf("-- before starting (id %llx):\n", (unsigned long long)id);
    describe_live(dev, 0);
    int running = ask_status(dev, "1") == 0x02;
    int gone = 0, returns = 0, asked = 1;
    for (int t = 1; t <= seconds * 10; t++) {
        usleep(100000);
        io_service_t now = find_device(0);
        uint64_t nid = now ? entry_id(now) : 0;
        if (!now) {
            if (!gone) {
                printf("  %s  GONE from the USB bus (%.1f s after the first request)\n", stamp(), t / 10.0);
                gone = 1;
                if (dev) {
                    put_device(dev, opened);
                    dev = NULL;
                }
            }
            continue;
        }
        if (nid != id) {
            returns++;
            printf("  %s  CAME BACK (id %llx, %.1f s after the first request)\n", stamp(), (unsigned long long)nid,
                   t / 10.0);
            if (dev)
                put_device(dev, opened);
            gone = 0;
            id = nid;
            usleep(1500000);
            t += 15;
            printf("-- what macOS attached to it:\n");
            print_children(now, 0);
            dev = get_device(0, &opened);
            if (dev) {
                printf("-- what came back:\n");
                describe_live(dev, returns == 1);
                running = ask_status(dev, "after it came back") == 0x02;
            }
            IOObjectRelease(now);
            continue;
        }
        IOObjectRelease(now);
        if (dev && running && captureAfter && captures < 3) {
            captures++;
            sleep(1);
            printf("  %s  firmware running: reserving the Mbox 2 (as the helper must, to stream)\n", stamp());
            IOReturn kr = (*dev)->USBDeviceReEnumerate(dev, kUSBReEnumerateCaptureDeviceMask);
            print_kr("reserve device", kr);
            put_device(dev, opened);
            dev = NULL;
            sleep(3);
            t += 40;
            io_service_t again = find_device(0);
            if (!again) {
                printf("  %s  GONE after reserving\n", stamp());
                gone = 1;
                continue;
            }
            uint64_t aid = entry_id(again);
            printf("  %s  after reserving: id %llx (%s)\n", stamp(), (unsigned long long)aid,
                   aid == id ? "same" : "NEW: macOS detected it afresh");
            id = aid;
            print_children(again, 0);
            IOObjectRelease(again);
            dev = get_device(0, &opened);
            if (dev)
                running = ask_status(dev, "after reserving") == 0x02;
            continue;
        }
        if (!dev || running)
            continue;
        if (poll && t % 5 == 0) {
            char w[16];
            snprintf(w, sizeof w, "%d", ++asked);
            running = ask_status(dev, w) == 0x02;
        } else if (!poll && t == 40) {
            running = ask_status(dev, "2 (after 4 s)") == 0x02;
            asked++;
        }
    }
    printf("-- at the end:\n");
    if (dev) {
        describe_live(dev, 0);
        if (captures)
            ask_status(dev, "at the end");
        finish_device(dev, opened, captures > 0);
    }
    printf("RESULT: came back %d time(s) in %d s; the Mbox 2 is %s.\n", returns, seconds,
           gone ? "NOT present" : "present");
    return 0;
}

static int cmd_reenumerate(void)
{
    printf("== reenumerate ==\n");
    printf("Asking macOS to reset the device and detect it again (does the firmware stay running?).\n");
    int opened = 0;
    DevIf dev = get_device(1, &opened);
    if (!dev)
        return 1;
    IOReturn kr = (*dev)->USBDeviceReEnumerate(dev, 0);
    print_kr("re-enumerate", kr);
    put_device(dev, opened);
    printf("Waiting 3 seconds for the device to come back...\n");
    sleep(3);
    io_service_t svc = find_device(1);
    if (svc == IO_OBJECT_NULL) {
        printf("RESULT: the device did not come back.\n");
        return 1;
    }
    IOObjectRelease(svc);
    return kr == kIOReturnSuccess ? 0 : 1;
}

/* Linux sets 48 kHz with UAC1 SET_CUR / GET_CUR sampling-frequency requests
 * on the endpoints (mbox2_setup_48_24_magic). */
static void set_rate(DevIf dev)
{
    UInt8 rate[3] = { SAMPLE_RATE & 0xff, (SAMPLE_RATE >> 8) & 0xff, (SAMPLE_RATE >> 16) & 0xff };
    UInt32 done = 0;
    IOReturn kr = ctrl(dev, 0x22, 0x01, 0x0100, CAPTURE_EP, rate, 3, &done);
    print_kr("set 48 kHz on endpoint 0x85", kr);
    UInt16 eps[3] = { 0x85, 0x86, 0x03 };
    for (int i = 0; i < 3; i++) {
        UInt8 r[3] = { 0, 0, 0 };
        kr = ctrl(dev, 0xA2, 0x81, 0x0100, eps[i], r, 3, &done);
        unsigned hz = r[0] | (r[1] << 8) | (r[2] << 16);
        char what[64];
        snprintf(what, sizeof what, "read rate of endpoint 0x%02x", eps[i]);
        print_kr(what, kr);
        if (kr == kIOReturnSuccess)
            printf("      rate = %u Hz\n", hz);
    }
}

static int cmd_setrate(void)
{
    printf("== setrate ==\n");
    int opened = 0;
    DevIf dev = get_device(0, &opened);
    if (!dev)
        return 1;
    set_rate(dev);
    put_device(dev, opened);
    return 0;
}

/* ------------------------------------------------------------------ */
/* recording                                                           */
/* ------------------------------------------------------------------ */

#define NFRAMES 32 /* 1 ms USB frames per transfer */
#define NXFERS 4   /* transfers kept in flight */

typedef struct Rec Rec;
typedef struct {
    Rec *rec;
    UInt8 *buf;
    IOUSBIsocFrame frames[NFRAMES];
} Xfer;

struct Rec {
    IntfIf intf;
    UInt8 pipe;
    UInt16 mps;
    UInt64 nextFrame;
    FILE *wav, *raw;
    UInt64 bytes, target;
    int inflight, stop;
    UInt64 errors, emptyFrames, frames;
    IOReturn firstError;
    UInt8 carry[BYTES_PER_SAMPLE];
    int ncarry;
    UInt64 sampleIndex;
    int32_t peak[CHANNELS];
    Xfer x[NXFERS];
};

static void put_le32(FILE *f, UInt32 v) { UInt8 b[4] = { v, v >> 8, v >> 16, v >> 24 }; fwrite(b, 1, 4, f); }
static void put_le16(FILE *f, UInt16 v) { UInt8 b[2] = { v, v >> 8 }; fwrite(b, 1, 2, f); }

static void wav_header(FILE *f, UInt32 dataBytes)
{
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f);
    put_le32(f, 36 + dataBytes);
    fwrite("WAVEfmt ", 1, 8, f);
    put_le32(f, 16);
    put_le16(f, 1);
    put_le16(f, CHANNELS);
    put_le32(f, SAMPLE_RATE);
    put_le32(f, SAMPLE_RATE * CHANNELS * BYTES_PER_SAMPLE);
    put_le16(f, CHANNELS * BYTES_PER_SAMPLE);
    put_le16(f, BYTES_PER_SAMPLE * 8);
    fwrite("data", 1, 4, f);
    put_le32(f, dataBytes);
}

/* The Mbox 2 sends 24-bit big-endian samples; WAV wants little-endian. */
static void consume(Rec *r, const UInt8 *p, UInt32 n)
{
    fwrite(p, 1, n, r->raw);
    for (UInt32 i = 0; i < n; i++) {
        r->carry[r->ncarry++] = p[i];
        if (r->ncarry < BYTES_PER_SAMPLE)
            continue;
        r->ncarry = 0;
        UInt8 le[3] = { r->carry[2], r->carry[1], r->carry[0] };
        fwrite(le, 1, 3, r->wav);
        int32_t s = (int32_t)(((UInt32)r->carry[0] << 24) | ((UInt32)r->carry[1] << 16) | ((UInt32)r->carry[2] << 8)) >> 8;
        if (s < 0)
            s = -s;
        int ch = (int)(r->sampleIndex++ % CHANNELS);
        if (s > r->peak[ch])
            r->peak[ch] = s;
        r->bytes += 3;
    }
}

static IOReturn submit(Xfer *x);

static void isoc_done(void *refcon, IOReturn result, void *arg0)
{
    (void)arg0;
    Xfer *x = refcon;
    Rec *r = x->rec;
    r->inflight--;
    if (result != kIOReturnSuccess && result != kIOReturnUnderrun) {
        r->errors++;
        if (!r->firstError)
            r->firstError = result;
        if (result == kIOReturnAborted)
            return;
    }
    for (int i = 0; i < NFRAMES; i++) {
        r->frames++;
        if (x->frames[i].frActCount == 0)
            r->emptyFrames++;
        else
            consume(r, x->buf + (size_t)i * r->mps, x->frames[i].frActCount);
    }
    if (r->stop || r->bytes >= r->target) {
        r->stop = 1;
        return;
    }
    IOReturn kr = submit(x);
    if (kr != kIOReturnSuccess) {
        if (!r->firstError)
            r->firstError = kr;
        r->errors++;
        r->stop = 1;
    }
}

static IOReturn submit(Xfer *x)
{
    Rec *r = x->rec;
    for (int i = 0; i < NFRAMES; i++) {
        x->frames[i].frReqCount = r->mps;
        x->frames[i].frActCount = 0;
        x->frames[i].frStatus = 0;
    }
    IOReturn kr = (*r->intf)->ReadIsochPipeAsync(r->intf, r->pipe, x->buf, r->nextFrame, NFRAMES,
                                                  x->frames, isoc_done, x);
    if (kr == kIOReturnIsoTooOld) {
        /* we fell behind: restart a few frames in the future */
        UInt64 now = 0;
        AbsoluteTime t;
        (*r->intf)->GetBusFrameNumber(r->intf, &now, &t);
        r->nextFrame = now + 8;
        kr = (*r->intf)->ReadIsochPipeAsync(r->intf, r->pipe, x->buf, r->nextFrame, NFRAMES,
                                             x->frames, isoc_done, x);
    }
    if (kr == kIOReturnSuccess) {
        r->nextFrame += NFRAMES;
        r->inflight++;
    }
    return kr;
}

static IntfIf open_interface(DevIf dev, UInt8 wanted)
{
    IOUSBFindInterfaceRequest req = { kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                      kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it = IO_OBJECT_NULL;
    IOReturn kr = (*dev)->CreateInterfaceIterator(dev, &req, &it);
    if (kr != kIOReturnSuccess) {
        print_kr("list interfaces", kr);
        return NULL;
    }
    IntfIf found = NULL;
    io_service_t s;
    while ((s = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        IOCFPlugInInterface **plug = NULL;
        SInt32 score = 0;
        IntfIf intf = NULL;
        if (IOCreatePlugInInterfaceForService(s, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID,
                                              &plug, &score) == kIOReturnSuccess && plug) {
            (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID650), (LPVOID *)&intf);
            IODestroyPlugInInterface(plug);
        }
        IOObjectRelease(s);
        if (!intf)
            continue;
        UInt8 num = 0xff;
        (*intf)->GetInterfaceNumber(intf, &num);
        printf("  macOS offers interface %u\n", num);
        if (num == wanted && !found)
            found = intf;
        else
            (*intf)->Release(intf);
    }
    IOObjectRelease(it);
    if (!found)
        printf("  interface %u was not offered by macOS\n", wanted);
    return found;
}

static int cmd_record(int seconds, const char *path, int capture)
{
    printf("== record %d s -> %s%s ==\n", seconds, path, capture ? " (reserving the device)" : "");
    int opened = 0;
    DevIf dev = start_device(capture, &opened);
    if (!dev) {
        printf("RESULT: could not start the Mbox 2's firmware.\n");
        return 1;
    }

    IntfIf intf = open_interface(dev, CAPTURE_IFACE);
    if (!intf) {
        finish_device(dev, opened, capture);
        return 1;
    }
    IOReturn kr = (*intf)->USBInterfaceOpen(intf);
    print_kr("open capture interface 4", kr);
    if (kr == kIOReturnExclusiveAccess) {
        kr = (*intf)->USBInterfaceOpenSeize(intf);
        print_kr("take over capture interface 4", kr);
    }
    if (kr != kIOReturnSuccess) {
        printf("RESULT: another program holds the recording input (see 'info' for which one).\n");
        (*intf)->Release(intf);
        finish_device(dev, opened, capture);
        return 1;
    }
    kr = (*intf)->SetAlternateInterface(intf, CAPTURE_ALT);
    print_kr("select alt setting 2", kr);

    set_rate(dev);

    Rec r;
    memset(&r, 0, sizeof r);
    r.intf = intf;
    UInt8 neps = 0;
    (*intf)->GetNumEndpoints(intf, &neps);
    for (UInt8 pipe = 1; pipe <= neps; pipe++) {
        UInt8 dir, num, type, interval;
        UInt16 mps;
        if ((*intf)->GetPipeProperties(intf, pipe, &dir, &num, &type, &mps, &interval) != kIOReturnSuccess)
            continue;
        printf("  pipe %u: endpoint 0x%02x, type %u, max packet %u\n", pipe,
               num | (dir == kUSBIn ? 0x80 : 0), type, mps);
        if (dir == kUSBIn && (num | 0x80) == CAPTURE_EP && type == kUSBIsoc) {
            r.pipe = pipe;
            r.mps = mps;
        }
    }
    if (!r.pipe) {
        printf("RESULT: capture endpoint 0x85 not found on interface 4 alt 2.\n");
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        finish_device(dev, opened, capture);
        return 1;
    }

    char rawpath[1024];
    snprintf(rawpath, sizeof rawpath, "%s.raw", path);
    r.wav = fopen(path, "wb");
    r.raw = fopen(rawpath, "wb");
    if (!r.wav || !r.raw) {
        perror("open output file");
        return 1;
    }
    wav_header(r.wav, 0);
    r.target = (UInt64)seconds * SAMPLE_RATE * CHANNELS * BYTES_PER_SAMPLE;

    CFRunLoopSourceRef src = NULL;
    kr = (*intf)->CreateInterfaceAsyncEventSource(intf, &src);
    print_kr("create event source", kr);
    if (kr != kIOReturnSuccess)
        return 1;
    CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopDefaultMode);

    UInt64 now = 0;
    AbsoluteTime t;
    (*intf)->GetBusFrameNumber(intf, &now, &t);
    r.nextFrame = now + 10;
    for (int i = 0; i < NXFERS; i++) {
        r.x[i].rec = &r;
        r.x[i].buf = calloc(NFRAMES, r.mps);
        kr = submit(&r.x[i]);
        if (kr != kIOReturnSuccess) {
            print_kr("start isochronous read", kr);
            break;
        }
    }

    printf("Recording... make some noise into input 1 and 2.\n");
    double deadline = CFAbsoluteTimeGetCurrent() + seconds + 5;
    while (r.inflight > 0 && CFAbsoluteTimeGetCurrent() < deadline)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);
    if (r.inflight > 0) {
        printf("  timed out waiting for audio; aborting.\n");
        (*intf)->AbortPipe(intf, r.pipe);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.5, false);
    }

    wav_header(r.wav, (UInt32)r.bytes);
    fclose(r.wav);
    fclose(r.raw);

    double secs = (double)r.bytes / (SAMPLE_RATE * CHANNELS * BYTES_PER_SAMPLE);
    printf("USB frames: %llu, empty frames: %llu, errors: %llu",
           (unsigned long long)r.frames, (unsigned long long)r.emptyFrames, (unsigned long long)r.errors);
    if (r.firstError)
        printf(" (first: 0x%08x %s)", (unsigned)r.firstError, kr_name(r.firstError));
    printf("\n");
    printf("Audio received: %.2f seconds", secs);
    if (r.frames)
        printf(" (%.1f bytes per USB frame; 288 expected for 48 kHz stereo 24-bit)",
               (double)r.bytes / (double)(r.frames - r.emptyFrames ? r.frames - r.emptyFrames : 1));
    printf("\n");
    for (int ch = 0; ch < CHANNELS; ch++)
        printf("Input %d peak level: %d of 8388607\n", ch + 1, r.peak[ch]);
    printf("RESULT: %s\n", secs > 0.5 * seconds ? "audio streamed from the Mbox 2" : "little or no audio received");
    printf("Wrote %s (listen to it) and %s (raw data, for analysis).\n", path, rawpath);

    CFRunLoopRemoveSource(CFRunLoopGetCurrent(), src, kCFRunLoopDefaultMode);
    (*intf)->SetAlternateInterface(intf, 0);
    (*intf)->USBInterfaceClose(intf);
    (*intf)->Release(intf);
    for (int i = 0; i < NXFERS; i++)
        free(r.x[i].buf);
    finish_device(dev, opened, capture);
    return 0;
}

/* ------------------------------------------------------------------ */
/* playback                                                            */
/* ------------------------------------------------------------------ */

/* Playback (Linux quirk table): interface 2, alt setting 2, isochronous OUT
 * endpoint 0x03, asynchronous. The Mbox 2 runs on its own clock and reports
 * on feedback endpoint 0x83 how many samples it wants per 1 ms USB frame,
 * as a 3-byte little-endian 10.14 fixed-point number (48.0 = 0x0C0000). */
#define PLAYBACK_IFACE 2
#define PLAYBACK_ALT 2
#define FEEDBACK_EP 0x83
#define NFBXFERS 2

typedef struct Play Play;
typedef struct {
    Play *p;
    UInt8 *buf;
    IOUSBIsocFrame frames[NFRAMES];
} PXfer;

struct Play {
    IntfIf intf;
    UInt8 outPipe, fbPipe;
    UInt16 outMps, fbMps;
    UInt64 nextOut, nextFb;
    /* source: a WAV file, or a test tone */
    FILE *wav;
    int wavBits, wavCh;
    UInt64 total, sent; /* in sample frames (one sample per channel) */
    /* clock feedback */
    double fb, acc, fbMin, fbMax;
    UInt64 fbCount;
    int inflight, stop;
    UInt64 errors, shortSource;
    IOReturn firstError;
    int32_t peak;
    PXfer out[NXFERS];
    PXfer fbx[NFBXFERS];
};

static UInt32 get_le32(const UInt8 *b) { return b[0] | (b[1] << 8) | (b[2] << 16) | ((UInt32)b[3] << 24); }

/* Opens a 48 kHz, 16- or 24-bit, mono or stereo PCM WAV file and leaves the
 * file positioned at the audio data. */
static int open_wav(Play *p, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 0;
    }
    UInt8 h[12];
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        printf("  %s is not a WAV file\n", path);
        fclose(f);
        return 0;
    }
    int fmtOK = 0;
    UInt8 c[8];
    while (fread(c, 1, 8, f) == 8) {
        UInt32 len = get_le32(c + 4);
        if (!memcmp(c, "fmt ", 4)) {
            UInt8 fmt[40] = { 0 };
            UInt32 n = len < sizeof fmt ? len : sizeof fmt;
            if (fread(fmt, 1, n, f) != n)
                break;
            fseek(f, (long)(len - n + (len & 1)), SEEK_CUR);
            int format = fmt[0] | (fmt[1] << 8);
            p->wavCh = fmt[2] | (fmt[3] << 8);
            UInt32 rate = get_le32(fmt + 4);
            p->wavBits = fmt[14] | (fmt[15] << 8);
            printf("  WAV file: format %d, %d channel(s), %u Hz, %d-bit\n", format, p->wavCh, rate, p->wavBits);
            fmtOK = (format == 1 || format == 0xFFFE) && rate == SAMPLE_RATE && (p->wavCh == 1 || p->wavCh == 2) &&
                    (p->wavBits == 16 || p->wavBits == 24);
            if (!fmtOK) {
                printf("  only 48 kHz, 16- or 24-bit, mono or stereo WAV files can be played for now\n");
                break;
            }
        } else if (!memcmp(c, "data", 4)) {
            if (!fmtOK)
                break;
            p->total = len / (UInt32)(p->wavCh * p->wavBits / 8);
            p->wav = f;
            return 1;
        } else {
            fseek(f, (long)(len + (len & 1)), SEEK_CUR);
        }
    }
    if (fmtOK)
        printf("  no audio data found in %s\n", path);
    fclose(f);
    return 0;
}

/* Next stereo sample frame as 24-bit values. Test tone: 440 Hz on the left
 * only for 2 s, then the right only for 2 s, then both. */
static void next_frame(Play *p, int32_t *l, int32_t *r)
{
    *l = *r = 0;
    if (p->sent >= p->total)
        return;
    if (p->wav) {
        UInt8 b[6];
        int bytes = p->wavBits / 8;
        int32_t v[2] = { 0, 0 };
        for (int ch = 0; ch < p->wavCh; ch++) {
            if (fread(b, 1, bytes, p->wav) != (size_t)bytes) {
                p->shortSource++;
                p->total = p->sent;
                return;
            }
            if (bytes == 2)
                v[ch] = (int32_t)(int16_t)(b[0] | (b[1] << 8)) * 256;
            else
                v[ch] = (int32_t)(((UInt32)b[0] << 8) | ((UInt32)b[1] << 16) | ((UInt32)b[2] << 24)) >> 8;
        }
        *l = v[0];
        *r = p->wavCh == 2 ? v[1] : v[0];
    } else {
        double t = (double)p->sent / SAMPLE_RATE;
        int32_t s = (int32_t)(sin(2.0 * M_PI * 440.0 * t) * 0.25 * 8388607.0);
        *l = (t < 2.0 || t >= 4.0) ? s : 0;
        *r = (t >= 2.0) ? s : 0;
    }
    p->sent++;
    int32_t a = *l < 0 ? -*l : *l;
    if (a > p->peak)
        p->peak = a;
}

static void put_be24(UInt8 *d, int32_t v)
{
    d[0] = (UInt8)(v >> 16);
    d[1] = (UInt8)(v >> 8);
    d[2] = (UInt8)v;
}

static IOReturn submit_out(PXfer *x);
static IOReturn submit_fb(PXfer *x);

static void out_done(void *refcon, IOReturn result, void *arg0)
{
    (void)arg0;
    PXfer *x = refcon;
    Play *p = x->p;
    p->inflight--;
    if (result != kIOReturnSuccess) {
        p->errors++;
        if (!p->firstError)
            p->firstError = result;
        if (result == kIOReturnAborted)
            return;
    }
    if (p->sent >= p->total)
        p->stop = 1;
    if (p->stop)
        return;
    IOReturn kr = submit_out(x);
    if (kr != kIOReturnSuccess) {
        p->errors++;
        if (!p->firstError)
            p->firstError = kr;
        p->stop = 1;
    }
}

static void fb_done(void *refcon, IOReturn result, void *arg0)
{
    (void)arg0;
    PXfer *x = refcon;
    Play *p = x->p;
    p->inflight--;
    if (result == kIOReturnAborted)
        return;
    for (int i = 0; i < NFRAMES; i++) {
        if (x->frames[i].frActCount < 3)
            continue;
        const UInt8 *b = x->buf + (size_t)i * p->fbMps;
        double v = (double)(b[0] | (b[1] << 8) | (b[2] << 16)) / 16384.0;
        if (v < 40.0 || v > 56.0)
            continue; /* not a sensible 48 kHz value; ignore */
        p->fb = v;
        p->fbCount++;
        if (v < p->fbMin)
            p->fbMin = v;
        if (v > p->fbMax)
            p->fbMax = v;
    }
    if (!p->stop)
        submit_fb(x);
}

/* Retries a transfer a few frames in the future if we fell behind. */
static IOReturn isoch(Play *p, int write, PXfer *x, UInt8 pipe, UInt64 *next)
{
    for (int tries = 0; tries < 2; tries++) {
        IOReturn kr = write ? (*p->intf)->WriteIsochPipeAsync(p->intf, pipe, x->buf, *next, NFRAMES, x->frames, out_done, x)
                            : (*p->intf)->ReadIsochPipeAsync(p->intf, pipe, x->buf, *next, NFRAMES, x->frames, fb_done, x);
        if (kr == kIOReturnSuccess) {
            *next += NFRAMES;
            p->inflight++;
            return kr;
        }
        if (kr != kIOReturnIsoTooOld)
            return kr;
        UInt64 now = 0;
        AbsoluteTime t;
        (*p->intf)->GetBusFrameNumber(p->intf, &now, &t);
        *next = now + 8;
    }
    return kIOReturnIsoTooOld;
}

static IOReturn submit_out(PXfer *x)
{
    Play *p = x->p;
    UInt8 *d = x->buf;
    for (int i = 0; i < NFRAMES; i++) {
        /* how many samples this 1 ms frame carries, following the device's clock */
        p->acc += p->fb;
        int n = (int)p->acc;
        p->acc -= n;
        int maxn = p->outMps / (CHANNELS * BYTES_PER_SAMPLE);
        if (n > maxn)
            n = maxn;
        for (int k = 0; k < n; k++) {
            int32_t l, r;
            next_frame(p, &l, &r);
            put_be24(d, l);
            put_be24(d + 3, r);
            d += CHANNELS * BYTES_PER_SAMPLE;
        }
        x->frames[i].frReqCount = (UInt16)(n * CHANNELS * BYTES_PER_SAMPLE);
        x->frames[i].frActCount = 0;
        x->frames[i].frStatus = 0;
    }
    return isoch(p, 1, x, p->outPipe, &p->nextOut);
}

static IOReturn submit_fb(PXfer *x)
{
    Play *p = x->p;
    for (int i = 0; i < NFRAMES; i++) {
        x->frames[i].frReqCount = p->fbMps;
        x->frames[i].frActCount = 0;
        x->frames[i].frStatus = 0;
    }
    return isoch(p, 0, x, p->fbPipe, &p->nextFb);
}

static int cmd_play(int capture, const char *file, int seconds)
{
    printf("== play %s%s ==\n", file ? file : "test tone (left, then right, then both)",
           capture ? " (reserving the device)" : "");
    Play p;
    memset(&p, 0, sizeof p);
    if (file) {
        if (!open_wav(&p, file))
            return 1;
    } else {
        p.total = (UInt64)seconds * SAMPLE_RATE;
    }
    printf("  %.2f seconds of audio to play\n", (double)p.total / SAMPLE_RATE);

    int opened = 0;
    DevIf dev = start_device(capture, &opened);
    if (!dev) {
        printf("RESULT: could not start the Mbox 2's firmware.\n");
        return 1;
    }
    IntfIf intf = open_interface(dev, PLAYBACK_IFACE);
    if (!intf) {
        finish_device(dev, opened, capture);
        return 1;
    }
    IOReturn kr = (*intf)->USBInterfaceOpen(intf);
    print_kr("open playback interface 2", kr);
    if (kr != kIOReturnSuccess) {
        printf("RESULT: another program holds the playback output.\n");
        (*intf)->Release(intf);
        finish_device(dev, opened, capture);
        return 1;
    }
    kr = (*intf)->SetAlternateInterface(intf, PLAYBACK_ALT);
    print_kr("select alt setting 2", kr);
    set_rate(dev);

    p.intf = intf;
    UInt8 neps = 0;
    (*intf)->GetNumEndpoints(intf, &neps);
    for (UInt8 pipe = 1; pipe <= neps; pipe++) {
        UInt8 dir, num, type, interval;
        UInt16 mps;
        if ((*intf)->GetPipeProperties(intf, pipe, &dir, &num, &type, &mps, &interval) != kIOReturnSuccess)
            continue;
        UInt8 addr = num | (dir == kUSBIn ? 0x80 : 0);
        printf("  pipe %u: endpoint 0x%02x, type %u, max packet %u\n", pipe, addr, type, mps);
        if (addr == PLAYBACK_EP && type == kUSBIsoc) {
            p.outPipe = pipe;
            p.outMps = mps;
        } else if (addr == FEEDBACK_EP && type == kUSBIsoc) {
            p.fbPipe = pipe;
            p.fbMps = mps;
        }
    }
    if (!p.outPipe || !p.fbPipe) {
        printf("RESULT: playback or clock-feedback endpoint not found.\n");
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        finish_device(dev, opened, capture);
        return 1;
    }

    CFRunLoopSourceRef src = NULL;
    kr = (*intf)->CreateInterfaceAsyncEventSource(intf, &src);
    print_kr("create event source", kr);
    if (kr != kIOReturnSuccess) {
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        finish_device(dev, opened, capture);
        return 1;
    }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopDefaultMode);

    p.fb = 48.0;
    p.fbMin = 1e9;
    p.fbMax = 0;
    UInt64 now = 0;
    AbsoluteTime t;
    (*intf)->GetBusFrameNumber(intf, &now, &t);
    p.nextOut = p.nextFb = now + 10;
    for (int i = 0; i < NFBXFERS; i++) {
        p.fbx[i].p = &p;
        p.fbx[i].buf = calloc(NFRAMES, p.fbMps);
        kr = submit_fb(&p.fbx[i]);
        if (kr != kIOReturnSuccess)
            print_kr("start clock feedback", kr);
    }
    for (int i = 0; i < NXFERS; i++) {
        p.out[i].p = &p;
        p.out[i].buf = calloc(NFRAMES, p.outMps);
        kr = submit_out(&p.out[i]);
        if (kr != kIOReturnSuccess) {
            print_kr("start playback", kr);
            break;
        }
    }

    printf("Playing...\n");
    double deadline = CFAbsoluteTimeGetCurrent() + (double)p.total / SAMPLE_RATE + 5;
    while (p.inflight > 0 && CFAbsoluteTimeGetCurrent() < deadline) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);
        if (p.sent >= p.total)
            p.stop = 1;
    }
    if (p.inflight > 0) {
        (*intf)->AbortPipe(intf, p.outPipe);
        (*intf)->AbortPipe(intf, p.fbPipe);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.5, false);
    }

    printf("Played %.2f seconds; transfer errors: %llu", (double)p.sent / SAMPLE_RATE, (unsigned long long)p.errors);
    if (p.firstError)
        printf(" (first: 0x%08x %s)", (unsigned)p.firstError, kr_name(p.firstError));
    printf("\n");
    if (p.fbCount)
        printf("Clock feedback: %llu reports, %.4f to %.4f samples per ms (48.0 = exactly 48 kHz)\n",
               (unsigned long long)p.fbCount, p.fbMin, p.fbMax);
    else
        printf("Clock feedback: no reports received (assumed exactly 48 samples per ms)\n");
    printf("Loudest left-channel sample sent: %d of 8388607\n", p.peak);
    printf("RESULT: %s\n", p.errors == 0 && p.sent > 0 ? "playback data sent without errors (now: what did you hear?)"
                                                        : "playback had problems");

    CFRunLoopRemoveSource(CFRunLoopGetCurrent(), src, kCFRunLoopDefaultMode);
    (*intf)->SetAlternateInterface(intf, 0);
    (*intf)->USBInterfaceClose(intf);
    (*intf)->Release(intf);
    for (int i = 0; i < NXFERS; i++)
        free(p.out[i].buf);
    for (int i = 0; i < NFBXFERS; i++)
        free(p.fbx[i].buf);
    if (p.wav)
        fclose(p.wav);
    finish_device(dev, opened, capture);
    return 0;
}

/* ------------------------------------------------------------------ */

static void usage(void)
{
    printf("usage:\n"
           "  mbox2tool list                  list every USB device macOS reports\n"
           "  mbox2tool info                  show what macOS and the device report\n"
           "  mbox2tool boot                  start the Mbox 2's on-board firmware\n"
           "  mbox2tool status                is the firmware running?\n"
           "  sudo ./mbox2tool starttest [--poll] [--capture-after] [SECONDS]\n"
           "                                  start the firmware once and watch what the Mbox 2 does\n"
           "  mbox2tool watch [SECONDS]       report each time the Mbox 2 leaves or returns\n"
           "  mbox2tool reenumerate           reset the device and make macOS detect it again\n"
           "  mbox2tool setrate               set 48 kHz and read it back\n"
           "  mbox2tool record SECONDS FILE   record inputs 1-2 to a WAV file\n"
           "  mbox2tool play [SECONDS | FILE.wav]\n"
           "                                  play a test tone (or a 48 kHz WAV file) to outputs 1-2\n"
           "  sudo ./mbox2tool play --capture [SECONDS | FILE.wav]\n"
           "  sudo ./mbox2tool record --capture SECONDS FILE\n"
           "                                  same, but first reserve the device so macOS's\n"
           "                                  own audio service (usbaudiod) lets go of it\n");
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) {
        usage();
        return 2;
    }
    if (!strcmp(argv[1], "list"))
        return cmd_list();
    if (!strcmp(argv[1], "status"))
        return cmd_status();
    if (!strcmp(argv[1], "info"))
        return cmd_info();
    if (!strcmp(argv[1], "boot"))
        return cmd_boot();
    if (!strcmp(argv[1], "starttest")) {
        int poll = 0, cap = 0, secs = 20;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--poll"))
                poll = 1;
            else if (!strcmp(argv[i], "--capture-after"))
                cap = 1;
            else if (atoi(argv[i]) > 0)
                secs = atoi(argv[i]);
        }
        return cmd_starttest(poll, cap, secs);
    }
    if (!strcmp(argv[1], "watch"))
        return cmd_watch(argc >= 3 && atoi(argv[2]) > 0 ? atoi(argv[2]) : 15);
    if (!strcmp(argv[1], "reenumerate"))
        return cmd_reenumerate();
    if (!strcmp(argv[1], "setrate"))
        return cmd_setrate();
    if (!strcmp(argv[1], "play")) {
        int capture = argc >= 3 && !strcmp(argv[2], "--capture");
        const char *arg = argc >= 3 + capture ? argv[2 + capture] : NULL;
        if (arg && atoi(arg) > 0)
            return cmd_play(capture, NULL, atoi(arg));
        return cmd_play(capture, arg, 6);
    }
    if (!strcmp(argv[1], "record")) {
        int capture = argc >= 3 && !strcmp(argv[2], "--capture");
        if (argc >= 4 + capture)
            return cmd_record(atoi(argv[2 + capture]) > 0 ? atoi(argv[2 + capture]) : 5, argv[3 + capture], capture);
    }
    usage();
    return 2;
}
