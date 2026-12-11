/*
 * Mbox2Driver.c — Core Audio driver (AudioServerPlugIn) for the Mbox 2.
 *
 * This makes "Mbox 2" appear in Sound settings, Audio MIDI Setup and every
 * audio app, with 2 inputs and 2 outputs at 48 kHz. It does no USB work
 * itself: the background helper (daemon/mbox2d, running as root) drives the
 * Mbox 2 and shares the audio and the device's clock through shared memory
 * (common/mbox2_shared.h). This driver connects to the helper over XPC, which
 * the AudioServerPlugIn_MachServices entry in Info.plist allows.
 *
 * Timing: the sample times this driver gives Core Audio are the helper's
 * "timeline" (recorded samples since streaming started), and
 * GetZeroTimeStamp follows the Mbox 2's own clock as the helper measures it.
 * When the Mbox 2 isn't connected, the device stays visible and runs on a
 * nominal 48 kHz clock, recording silence and discarding playback.
 *
 * The structure follows Apple's "NullAudio" sample driver: one plug-in object,
 * one device, an input stream and an output stream, no controls.
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <sys/mman.h>
#include <xpc/xpc.h>

#include "../common/mbox2_shared.h"

/* ------------------------------------------------------------------ */
/* constants                                                           */
/* ------------------------------------------------------------------ */

enum {
    kObjectID_PlugIn = kAudioObjectPlugInObject,
    kObjectID_Device = 2,
    kObjectID_Stream_Input = 3,
    kObjectID_Stream_Output = 4,
};

#define kDevice_Name "Mbox 2"
#define kDevice_Manufacturer "Digidesign"
#define kPlugIn_Manufacturer "Mbox 2 driver project"
#define kDevice_UID "Mbox2Driver_Device"
#define kDevice_ModelUID "Mbox2Driver_Model"

#define kSampleRate ((Float64)MBOX2_SAMPLE_RATE)
#define kChannels MBOX2_CHANNELS
#define kBytesPerFrame (kChannels * (UInt32)sizeof(Float32))
#define kZeroTimeStampPeriod MBOX2_RING_FRAMES

/* How far ahead of "now" Core Audio must be with playback, and how far behind
 * with recording. The helper works these out from how it schedules USB
 * transfers and passes them in shared memory (see safety_offset); these are
 * its defaults, used only until it has connected. */
#define kSafetyOffset_Input 288  /* 6 ms */
#define kSafetyOffset_Output 480 /* 10 ms */
#define kLatency_Input 24         /* the Mbox 2's converters, roughly */
#define kLatency_Output 24

static os_log_t gLog;

/* The sample rate in use: 48000 or 44100. Changed only through
 * PerformDeviceConfigurationChange, when Core Audio says it's safe. */
static _Atomic UInt32 gRate = MBOX2_SAMPLE_RATE;

/* ------------------------------------------------------------------ */
/* connection to the helper                                            */
/* ------------------------------------------------------------------ */

/* The mapped shared memory, or NULL. Old mappings are never unmapped, so the
 * audio thread can never touch freed memory; a new one is only made when the
 * helper restarts. */
static _Atomic(Mbox2Shared *) gShm;
static atomic_bool gConnected;
static _Atomic uint32_t gConnectionGeneration;
static xpc_connection_t gConnection;
static dispatch_queue_t gQueue;
static dispatch_source_t gRetryTimer;

static void connect_to_helper(void);

static void handle_hello_reply(xpc_object_t reply, uint32_t generation)
{
    if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY)
        return;
    xpc_object_t shmObj = xpc_dictionary_get_value(reply, "shm");
    if (!shmObj || xpc_get_type(shmObj) != XPC_TYPE_SHMEM) {
        os_log_error(gLog, "Mbox2: helper reply had no shared memory");
        return;
    }
    void *addr = NULL;
    size_t len = xpc_shmem_map(shmObj, &addr);
    if (len < sizeof(Mbox2Shared) || !addr) {
        os_log_error(gLog, "Mbox2: could not map shared memory (%zu bytes)", len);
        if (addr)
            munmap(addr, len);
        return;
    }
    Mbox2Shared *m = addr;
    if (m->magic != MBOX2_SHM_MAGIC || m->version != MBOX2_SHM_VERSION || m->ringFrames != MBOX2_RING_FRAMES) {
        os_log_error(gLog, "Mbox2: helper is a different version; reinstall both parts");
        munmap(addr, len);
        return;
    }
    atomic_store(&m->requestedRate, atomic_load(&gRate));
    atomic_store(&gShm, m);
    atomic_store(&gConnectionGeneration, generation);
    atomic_store(&gConnected, true);
    os_log(gLog, "Mbox2: connected to helper");
}

static void connect_to_helper(void)
{
    if (gConnection)
        return;
    xpc_connection_t c =
        xpc_connection_create_mach_service(MBOX2_SERVICE_NAME, gQueue, XPC_CONNECTION_MACH_SERVICE_PRIVILEGED);
    if (!c)
        return;
    gConnection = c;
    uint32_t generation = atomic_load(&gConnectionGeneration) + 1;
    xpc_connection_set_event_handler(c, ^(xpc_object_t event) {
        if (event == XPC_ERROR_CONNECTION_INTERRUPTED) {
            /* the helper quit: drop this connection (ends with INVALID below) */
            atomic_store(&gConnected, false);
            xpc_connection_cancel(c);
        } else if (event == XPC_ERROR_CONNECTION_INVALID) {
            /* final event for this connection: helper not running, or the
             * connection was cancelled. The retry timer connects again. */
            atomic_store(&gConnected, false);
            if (gConnection == c)
                gConnection = NULL;
            xpc_release(c);
        }
    });
    xpc_connection_resume(c);
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(msg, "op", "hello");
    xpc_connection_send_message_with_reply(c, msg, gQueue, ^(xpc_object_t reply) {
        handle_hello_reply(reply, generation);
    });
    xpc_release(msg);
}

/* "Mbox 2" is listed only while the helper is streaming from it. A short
 * gap (the helper restarting the device) doesn't remove it; one of more than
 * 3 s (unplugged, helper stopped) does. */
static AudioServerPlugInHostRef gHost;
static atomic_bool gPresent;
static int gAbsentTicks;

static void set_present(bool present)
{
    atomic_store(&gPresent, present);
    os_log(gLog, "Mbox2: device %{public}s", present ? "appeared" : "went away");
    if (!gHost)
        return;
    if (!present) {
        AudioObjectPropertyAddress alive = { kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain };
        gHost->PropertiesChanged(gHost, kObjectID_Device, 1, &alive);
    } else {
        /* the helper may have restarted with a different setting */
        AudioObjectPropertyAddress so[2] = {
            { kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain },
            { kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain },
        };
        gHost->PropertiesChanged(gHost, kObjectID_Device, 2, so);
    }
    AudioObjectPropertyAddress list[2] = {
        { kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
        { kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
    };
    gHost->PropertiesChanged(gHost, kObjectID_PlugIn, 2, list);
}

static Mbox2Shared *live_shm(void);
static bool device_streaming(void);

/* The helper says how far ahead it works; these are only used without it. */
static UInt32 safety_offset(bool input)
{
    Mbox2Shared *m = atomic_load(&gConnected) ? atomic_load(&gShm) : NULL;
    UInt32 v = m ? (input ? m->inSafetyOffset : m->outSafetyOffset) : 0;
    if (v < 48 || v > 4800)
        v = input ? kSafetyOffset_Input : kSafetyOffset_Output;
    return v;
}

static void update_presence(void)
{
    bool live = device_streaming();
    bool present = atomic_load(&gPresent);
    gAbsentTicks = live ? 0 : gAbsentTicks + 1;
    if (live && !present)
        set_present(true);
    else if (!live && present && gAbsentTicks >= 6)
        set_present(false);
}

static void start_connection_timer(void)
{
    gQueue = dispatch_queue_create("Mbox2Driver.connection", DISPATCH_QUEUE_SERIAL);
    gRetryTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gQueue);
    dispatch_source_set_timer(gRetryTimer, dispatch_time(DISPATCH_TIME_NOW, 0), NSEC_PER_SEC / 2, NSEC_PER_SEC / 20);
    dispatch_source_set_event_handler(gRetryTimer, ^{
        if (!atomic_load(&gConnected))
            connect_to_helper();
        update_presence();
    });
    dispatch_resume(gRetryTimer);
}

/* The shared memory, if the helper is connected and the Mbox 2 is streaming. */
static Mbox2Shared *live_shm(void)
{
    if (!atomic_load_explicit(&gConnected, memory_order_acquire))
        return NULL;
    Mbox2Shared *m = atomic_load_explicit(&gShm, memory_order_acquire);
    if (!m || atomic_load_explicit(&m->state, memory_order_acquire) != MBOX2_STATE_STREAMING)
        return NULL;
    /* audio only once the Mbox 2 runs at the rate Core Audio expects */
    if (atomic_load_explicit(&m->currentRate, memory_order_relaxed) != atomic_load_explicit(&gRate, memory_order_relaxed))
        return NULL;
    return m;
}

/* Streaming at all (maybe still switching rate): the device is there. */
static bool device_streaming(void)
{
    if (!atomic_load_explicit(&gConnected, memory_order_acquire))
        return false;
    Mbox2Shared *m = atomic_load_explicit(&gShm, memory_order_acquire);
    return m && atomic_load_explicit(&m->state, memory_order_acquire) == MBOX2_STATE_STREAMING;
}

/* ------------------------------------------------------------------ */
/* state                                                               */
/* ------------------------------------------------------------------ */

static _Atomic UInt32 gRefCount;
static _Atomic UInt32 gIORunning;
static bool gInputActive = true, gOutputActive = true;
static double gTicksPerSample;      /* nominal, for the fallback clock */
static double gNsToTicks;
static _Atomic UInt64 gFallbackSeed;
static UInt64 gFallbackAnchorHost;

static void set_fallback_rate(Float64 rate)
{
    gTicksPerSample = 1e9 * gNsToTicks / rate;
    gFallbackAnchorHost = mach_absolute_time();
    atomic_fetch_add(&gFallbackSeed, 1);
}
static _Atomic bool gWasLive;

/* ------------------------------------------------------------------ */
/* properties                                                          */
/* ------------------------------------------------------------------ */

static const Float64 kRates[2] = { 44100.0, 48000.0 };

static bool rate_supported(Float64 r) { return r == kRates[0] || r == kRates[1]; }

static AudioStreamBasicDescription stream_format_at(Float64 rate)
{
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof f);
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = kBytesPerFrame;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = kBytesPerFrame;
    f.mChannelsPerFrame = kChannels;
    f.mBitsPerChannel = 32;
    return f;
}

static AudioStreamBasicDescription stream_format(void) { return stream_format_at((Float64)atomic_load(&gRate)); }

static bool is_our_format(const AudioStreamBasicDescription *f)
{
    AudioStreamBasicDescription o = stream_format();
    return rate_supported(f->mSampleRate) && f->mFormatID == o.mFormatID && f->mFormatFlags == o.mFormatFlags &&
           f->mBytesPerFrame == o.mBytesPerFrame && f->mChannelsPerFrame == o.mChannelsPerFrame &&
           f->mBitsPerChannel == o.mBitsPerChannel;
}

/* Small helper for writing property values. */
typedef struct {
    UInt32 inSize;  /* space the caller gave (0 when only asking the size) */
    void *out;      /* NULL when only asking the size */
    UInt32 size;    /* bytes produced / needed */
    OSStatus err;
} Out;

static void put(Out *o, const void *v, UInt32 n)
{
    o->size = n;
    if (!o->out)
        return;
    if (o->inSize < n) {
        o->err = kAudioHardwareBadPropertySizeError;
        return;
    }
    memcpy(o->out, v, n);
}

static void put_u32(Out *o, UInt32 v) { put(o, &v, sizeof v); }
static void put_f64(Out *o, Float64 v) { put(o, &v, sizeof v); }

static void put_str(Out *o, const char *s)
{
    o->size = sizeof(CFStringRef);
    if (!o->out)
        return;
    if (o->inSize < sizeof(CFStringRef)) {
        o->err = kAudioHardwareBadPropertySizeError;
        return;
    }
    /* the caller releases it */
    *(CFStringRef *)o->out = CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

/* Lists: as many items as fit. */
static void put_ids(Out *o, const AudioObjectID *ids, UInt32 n)
{
    UInt32 bytes = n * (UInt32)sizeof(AudioObjectID);
    if (!o->out) {
        o->size = bytes;
        return;
    }
    if (bytes > o->inSize)
        bytes = o->inSize / (UInt32)sizeof(AudioObjectID) * (UInt32)sizeof(AudioObjectID);
    memcpy(o->out, ids, bytes);
    o->size = bytes;
}

static bool scope_has_input(AudioObjectPropertyScope s)
{
    return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeInput;
}
static bool scope_has_output(AudioObjectPropertyScope s)
{
    return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeOutput;
}

/* Answers one property. With o->out == NULL only the size is worked out.
 * Returns kAudioHardwareUnknownPropertyError for properties we don't have. */
static OSStatus get_prop(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qSize, const void *q, Out *o)
{
    o->err = 0;
    switch (obj) {
    case kObjectID_PlugIn:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: put_u32(o, kAudioObjectClassID); break;
        case kAudioObjectPropertyClass: put_u32(o, kAudioPlugInClassID); break;
        case kAudioObjectPropertyOwner: put_u32(o, kAudioObjectUnknown); break;
        case kAudioObjectPropertyManufacturer: put_str(o, kPlugIn_Manufacturer); break;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID d = kObjectID_Device;
            put_ids(o, &d, atomic_load(&gPresent) ? 1 : 0);
            break;
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            AudioObjectID d = kAudioObjectUnknown;
            if (qSize == sizeof(CFStringRef) && q) {
                CFStringRef uid = *(const CFStringRef *)q;
                CFStringRef ours = CFSTR(kDevice_UID);
                if (uid && atomic_load(&gPresent) && CFStringCompare(uid, ours, 0) == kCFCompareEqualTo)
                    d = kObjectID_Device;
            }
            put_u32(o, d);
            break;
        }
        case kAudioPlugInPropertyResourceBundle: put_str(o, ""); break;
        default: return kAudioHardwareUnknownPropertyError;
        }
        break;

    case kObjectID_Device:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: put_u32(o, kAudioObjectClassID); break;
        case kAudioObjectPropertyClass: put_u32(o, kAudioDeviceClassID); break;
        case kAudioObjectPropertyOwner: put_u32(o, kObjectID_PlugIn); break;
        case kAudioObjectPropertyName: put_str(o, kDevice_Name); break;
        case kAudioObjectPropertyManufacturer: put_str(o, kDevice_Manufacturer); break;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: {
            AudioObjectID ids[2];
            UInt32 n = 0;
            if (scope_has_input(a->mScope))
                ids[n++] = kObjectID_Stream_Input;
            if (scope_has_output(a->mScope))
                ids[n++] = kObjectID_Stream_Output;
            put_ids(o, ids, n);
            break;
        }
        case kAudioObjectPropertyControlList: put_ids(o, NULL, 0); break;
        case kAudioDevicePropertyDeviceUID: put_str(o, kDevice_UID); break;
        case kAudioDevicePropertyModelUID: put_str(o, kDevice_ModelUID); break;
        case kAudioDevicePropertyTransportType: put_u32(o, kAudioDeviceTransportTypeUSB); break;
        case kAudioDevicePropertyRelatedDevices: {
            AudioObjectID d = kObjectID_Device;
            put_ids(o, &d, 1);
            break;
        }
        case kAudioDevicePropertyClockDomain: put_u32(o, 0); break;
        case kAudioDevicePropertyDeviceIsAlive: put_u32(o, atomic_load(&gPresent)); break;
        case kAudioDevicePropertyDeviceIsRunning: put_u32(o, atomic_load(&gIORunning) > 0); break;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: put_u32(o, 1); break;
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: put_u32(o, 1); break;
        case kAudioDevicePropertyLatency:
            put_u32(o, a->mScope == kAudioObjectPropertyScopeInput ? kLatency_Input : kLatency_Output);
            break;
        case kAudioDevicePropertySafetyOffset:
            put_u32(o, safety_offset(a->mScope == kAudioObjectPropertyScopeInput));
            break;
        case kAudioDevicePropertyNominalSampleRate: put_f64(o, (Float64)atomic_load(&gRate)); break;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r[2] = { { kRates[0], kRates[0] }, { kRates[1], kRates[1] } };
            UInt32 n = 2;
            if (o->out && o->inSize < sizeof r)
                n = o->inSize / (UInt32)sizeof r[0];
            put(o, r, n * (UInt32)sizeof r[0]);
            break;
        }
        case kAudioDevicePropertyIsHidden: put_u32(o, 0); break;
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            UInt32 ch[2] = { 1, 2 };
            put(o, ch, sizeof ch);
            break;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            UInt32 size = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                   kChannels * sizeof(AudioChannelDescription));
            o->size = size;
            if (!o->out)
                break;
            if (o->inSize < size) {
                o->err = kAudioHardwareBadPropertySizeError;
                break;
            }
            AudioChannelLayout *l = o->out;
            memset(l, 0, size);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = kChannels;
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            break;
        }
        case kAudioDevicePropertyZeroTimeStampPeriod: put_u32(o, kZeroTimeStampPeriod); break;
        case kAudioDevicePropertyConfigurationApplication: put_str(o, "com.apple.audio.AudioMIDISetup"); break;
        default: return kAudioHardwareUnknownPropertyError;
        }
        break;

    case kObjectID_Stream_Input:
    case kObjectID_Stream_Output: {
        bool isInput = obj == kObjectID_Stream_Input;
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: put_u32(o, kAudioObjectClassID); break;
        case kAudioObjectPropertyClass: put_u32(o, kAudioStreamClassID); break;
        case kAudioObjectPropertyOwner: put_u32(o, kObjectID_Device); break;
        case kAudioObjectPropertyName: put_str(o, isInput ? "Mbox 2 inputs 1-2" : "Mbox 2 outputs 1-2"); break;
        case kAudioObjectPropertyOwnedObjects: put_ids(o, NULL, 0); break;
        case kAudioStreamPropertyIsActive: put_u32(o, isInput ? gInputActive : gOutputActive); break;
        case kAudioStreamPropertyDirection: put_u32(o, isInput ? 1 : 0); break;
        case kAudioStreamPropertyTerminalType:
            put_u32(o, isInput ? kAudioStreamTerminalTypeLine : kAudioStreamTerminalTypeLine);
            break;
        case kAudioStreamPropertyStartingChannel: put_u32(o, 1); break;
        case kAudioStreamPropertyLatency: put_u32(o, 0); break;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: {
            AudioStreamBasicDescription f = stream_format();
            put(o, &f, sizeof f);
            break;
        }
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r[2];
            memset(r, 0, sizeof r);
            for (int i = 0; i < 2; i++) {
                r[i].mFormat = stream_format_at(kRates[i]);
                r[i].mSampleRateRange.mMinimum = kRates[i];
                r[i].mSampleRateRange.mMaximum = kRates[i];
            }
            UInt32 n = 2;
            if (o->out && o->inSize < sizeof r)
                n = o->inSize / (UInt32)sizeof r[0];
            put(o, r, n * (UInt32)sizeof r[0]);
            break;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
        break;
    }

    default:
        return kAudioHardwareBadObjectError;
    }
    return o->err;
}

static bool is_settable(AudioObjectID obj, AudioObjectPropertySelector sel)
{
    if (obj == kObjectID_Device)
        return sel == kAudioDevicePropertyNominalSampleRate;
    if (obj == kObjectID_Stream_Input || obj == kObjectID_Stream_Output)
        return sel == kAudioStreamPropertyIsActive || sel == kAudioStreamPropertyVirtualFormat ||
               sel == kAudioStreamPropertyPhysicalFormat;
    return false;
}

/* ------------------------------------------------------------------ */
/* the driver interface                                                */
/* ------------------------------------------------------------------ */

static HRESULT Mbox2_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG Mbox2_AddRef(void *inDriver);
static ULONG Mbox2_Release(void *inDriver);
static OSStatus Mbox2_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus Mbox2_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                                   const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
static OSStatus Mbox2_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus Mbox2_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                      const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Mbox2_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                         const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Mbox2_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                       AudioObjectID inDeviceObjectID, UInt64 inChangeAction,
                                                       void *inChangeInfo);
static OSStatus Mbox2_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                     AudioObjectID inDeviceObjectID, UInt64 inChangeAction,
                                                     void *inChangeInfo);
static Boolean Mbox2_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                 pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
static OSStatus Mbox2_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                         pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                         Boolean *outIsSettable);
static OSStatus Mbox2_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                          pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                          UInt32 inQualifierDataSize, const void *inQualifierData,
                                          UInt32 *outDataSize);
static OSStatus Mbox2_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                      pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                      UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize,
                                      UInt32 *outDataSize, void *outData);
static OSStatus Mbox2_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                      pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                      UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize,
                                      const void *inData);
static OSStatus Mbox2_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Mbox2_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Mbox2_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                       UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime,
                                       UInt64 *outSeed);
static OSStatus Mbox2_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                        UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo,
                                        Boolean *outWillDoInPlace);
static OSStatus Mbox2_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                       UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                       const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus Mbox2_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                    AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID,
                                    UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo,
                                    void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus Mbox2_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                     UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                     const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    Mbox2_QueryInterface,
    Mbox2_AddRef,
    Mbox2_Release,
    Mbox2_Initialize,
    Mbox2_CreateDevice,
    Mbox2_DestroyDevice,
    Mbox2_AddDeviceClient,
    Mbox2_RemoveDeviceClient,
    Mbox2_PerformDeviceConfigurationChange,
    Mbox2_AbortDeviceConfigurationChange,
    Mbox2_HasProperty,
    Mbox2_IsPropertySettable,
    Mbox2_GetPropertyDataSize,
    Mbox2_GetPropertyData,
    Mbox2_SetPropertyData,
    Mbox2_StartIO,
    Mbox2_StopIO,
    Mbox2_GetZeroTimeStamp,
    Mbox2_WillDoIOOperation,
    Mbox2_BeginIOOperation,
    Mbox2_DoIOOperation,
    Mbox2_EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriverRef = &gInterfacePtr;

/* The factory named in Info.plist (CFPlugInFactories). */
__attribute__((visibility("default"))) void *Mbox2_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);
void *Mbox2_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID)
{
    (void)inAllocator;
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID))
        return gDriverRef;
    return NULL;
}

static HRESULT Mbox2_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface)
{
    if (inDriver != gDriverRef || !outInterface)
        return kAudioHardwareBadObjectError;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (!requested)
        return kAudioHardwareIllegalOperationError;
    HRESULT r;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        atomic_fetch_add(&gRefCount, 1);
        *outInterface = gDriverRef;
        r = S_OK;
    } else {
        *outInterface = NULL;
        r = E_NOINTERFACE;
    }
    CFRelease(requested);
    return r;
}

static ULONG Mbox2_AddRef(void *inDriver)
{
    if (inDriver != gDriverRef)
        return 0;
    return atomic_fetch_add(&gRefCount, 1) + 1;
}

static ULONG Mbox2_Release(void *inDriver)
{
    if (inDriver != gDriverRef)
        return 0;
    UInt32 n = atomic_load(&gRefCount);
    if (n > 0)
        n = atomic_fetch_sub(&gRefCount, 1) - 1;
    return n;
}

static OSStatus Mbox2_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost)
{
    if (inDriver != gDriverRef)
        return kAudioHardwareBadObjectError;
    gHost = inHost;
    gLog = os_log_create("org.mbox2driver", "driver");
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    gNsToTicks = (double)tb.denom / (double)tb.numer;
    set_fallback_rate(kSampleRate);
    gFallbackAnchorHost = mach_absolute_time();
    start_connection_timer();
    os_log(gLog, "Mbox2: driver loaded");
    return 0;
}

static OSStatus Mbox2_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                                   const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID)
{
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Mbox2_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID)
{
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Mbox2_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                      const AudioServerPlugInClientInfo *inClientInfo)
{
    return inDeviceObjectID == kObjectID_Device ? 0 : kAudioHardwareBadObjectError;
}

static OSStatus Mbox2_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                         const AudioServerPlugInClientInfo *inClientInfo)
{
    return inDeviceObjectID == kObjectID_Device ? 0 : kAudioHardwareBadObjectError;
}

static OSStatus Mbox2_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                       AudioObjectID inDeviceObjectID, UInt64 inChangeAction,
                                                       void *inChangeInfo)
{
    if (inDeviceObjectID != kObjectID_Device || !rate_supported((Float64)inChangeAction))
        return kAudioHardwareBadObjectError;
    atomic_store(&gRate, (UInt32)inChangeAction);
    set_fallback_rate((Float64)inChangeAction);
    /* tell the helper; it switches the Mbox 2 within about a second */
    Mbox2Shared *m = atomic_load(&gConnected) ? atomic_load(&gShm) : NULL;
    if (m)
        atomic_store(&m->requestedRate, (uint32_t)inChangeAction);
    os_log(gLog, "Mbox2: sample rate now %u Hz", (unsigned)inChangeAction);
    return 0;
}

static OSStatus Mbox2_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                     AudioObjectID inDeviceObjectID, UInt64 inChangeAction,
                                                     void *inChangeInfo)
{
    return 0;
}

static Boolean Mbox2_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                 pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress)
{
    if (inDriver != gDriverRef || !inAddress)
        return false;
    Out o = { 0, NULL, 0, 0 };
    return get_prop(inObjectID, inAddress, 0, NULL, &o) == 0;
}

static OSStatus Mbox2_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                         pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                         Boolean *outIsSettable)
{
    if (inDriver != gDriverRef || !inAddress || !outIsSettable)
        return kAudioHardwareIllegalOperationError;
    Out o = { 0, NULL, 0, 0 };
    OSStatus err = get_prop(inObjectID, inAddress, 0, NULL, &o);
    if (err)
        return err;
    *outIsSettable = is_settable(inObjectID, inAddress->mSelector);
    return 0;
}

static OSStatus Mbox2_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                          pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                          UInt32 inQualifierDataSize, const void *inQualifierData,
                                          UInt32 *outDataSize)
{
    if (inDriver != gDriverRef || !inAddress || !outDataSize)
        return kAudioHardwareIllegalOperationError;
    Out o = { 0, NULL, 0, 0 };
    OSStatus err = get_prop(inObjectID, inAddress, inQualifierDataSize, inQualifierData, &o);
    if (!err)
        *outDataSize = o.size;
    return err;
}

static OSStatus Mbox2_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                      pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                      UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize,
                                      UInt32 *outDataSize, void *outData)
{
    if (inDriver != gDriverRef || !inAddress || !outDataSize || !outData)
        return kAudioHardwareIllegalOperationError;
    Out o = { inDataSize, outData, 0, 0 };
    OSStatus err = get_prop(inObjectID, inAddress, inQualifierDataSize, inQualifierData, &o);
    if (!err)
        *outDataSize = o.size;
    return err;
}

/* Asks Core Audio to schedule a rate change; it calls
 * Mbox2_PerformDeviceConfigurationChange when no IO is in the way. */
static OSStatus request_rate(Float64 rate)
{
    if (!rate_supported(rate))
        return kAudioDeviceUnsupportedFormatError;
    if ((UInt32)rate == atomic_load(&gRate))
        return 0;
    if (!gHost)
        return kAudioHardwareNotRunningError;
    return gHost->RequestDeviceConfigurationChange(gHost, kObjectID_Device, (UInt64)rate, NULL);
}

static OSStatus Mbox2_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                      pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                      UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize,
                                      const void *inData)
{
    if (inDriver != gDriverRef || !inAddress || !inData)
        return kAudioHardwareIllegalOperationError;
    if (!is_settable(inObjectID, inAddress->mSelector))
        return kAudioHardwareUnknownPropertyError;
    switch (inAddress->mSelector) {
    case kAudioDevicePropertyNominalSampleRate:
        if (inDataSize != sizeof(Float64))
            return kAudioHardwareBadPropertySizeError;
        return request_rate(*(const Float64 *)inData);
    case kAudioStreamPropertyIsActive:
        if (inDataSize != sizeof(UInt32))
            return kAudioHardwareBadPropertySizeError;
        if (inObjectID == kObjectID_Stream_Input)
            gInputActive = *(const UInt32 *)inData != 0;
        else
            gOutputActive = *(const UInt32 *)inData != 0;
        return 0;
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
        if (inDataSize != sizeof(AudioStreamBasicDescription))
            return kAudioHardwareBadPropertySizeError;
        if (!is_our_format(inData))
            return kAudioDeviceUnsupportedFormatError;
        return request_rate(((const AudioStreamBasicDescription *)inData)->mSampleRate);
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus Mbox2_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device)
        return kAudioHardwareBadObjectError;
    if (atomic_fetch_add(&gIORunning, 1) == 0) {
        Mbox2Shared *m = atomic_load(&gShm);
        if (m)
            atomic_store(&m->driverIORunning, 1);
    }
    return 0;
}

static OSStatus Mbox2_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
    if (inDriver != gDriverRef || inDeviceObjectID != kObjectID_Device)
        return kAudioHardwareBadObjectError;
    UInt32 n = atomic_load(&gIORunning);
    if (n > 0 && atomic_fetch_sub(&gIORunning, 1) == 1) {
        Mbox2Shared *m = atomic_load(&gShm);
        if (m)
            atomic_store(&m->driverIORunning, 0);
    }
    return 0;
}

/* Called on the real-time thread: tells Core Audio which sample was at which
 * host time, on the Mbox 2's clock when it's streaming. */
static OSStatus Mbox2_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                       UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime,
                                       UInt64 *outSeed)
{
    UInt64 now = mach_absolute_time();
    Mbox2Shared *m = live_shm();
    double sa, tps;
    uint64_t ha;
    if (m && mbox2_read_clock(m, &sa, &ha, &tps)) {
        double s = sa + ((double)now - (double)ha) / tps;
        double zero = floor(s / kZeroTimeStampPeriod) * kZeroTimeStampPeriod;
        *outSampleTime = zero;
        *outHostTime = (UInt64)((double)ha + (zero - sa) * tps);
        /* new seed whenever the helper restarts streaming or reconnects */
        *outSeed = ((UInt64)atomic_load_explicit(&gConnectionGeneration, memory_order_relaxed) << 32) |
                   (UInt64)atomic_load_explicit(&m->seed, memory_order_relaxed);
        if (!atomic_load_explicit(&gWasLive, memory_order_relaxed))
            atomic_store_explicit(&gWasLive, true, memory_order_relaxed);
        return 0;
    }
    /* No Mbox 2: run on a nominal 48 kHz clock. */
    if (atomic_load_explicit(&gWasLive, memory_order_relaxed)) {
        atomic_store_explicit(&gWasLive, false, memory_order_relaxed);
        gFallbackAnchorHost = now;
        atomic_fetch_add_explicit(&gFallbackSeed, 1, memory_order_relaxed);
    }
    double s = ((double)now - (double)gFallbackAnchorHost) / gTicksPerSample;
    double zero = floor(s / kZeroTimeStampPeriod) * kZeroTimeStampPeriod;
    *outSampleTime = zero;
    *outHostTime = gFallbackAnchorHost + (UInt64)(zero * gTicksPerSample);
    *outSeed = 0x8000000000000000ULL | atomic_load_explicit(&gFallbackSeed, memory_order_relaxed);
    return 0;
}

static OSStatus Mbox2_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                        UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo,
                                        Boolean *outWillDoInPlace)
{
    bool will = inOperationID == kAudioServerPlugInIOOperationReadInput ||
                inOperationID == kAudioServerPlugInIOOperationWriteMix;
    if (outWillDo)
        *outWillDo = will;
    if (outWillDoInPlace)
        *outWillDoInPlace = true;
    return 0;
}

static OSStatus Mbox2_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                       UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                       const AudioServerPlugInIOCycleInfo *inIOCycleInfo)
{
    return 0;
}

/* Called on the real-time thread: copies audio between Core Audio and the
 * shared buffers. No locks, no allocation. */
static OSStatus Mbox2_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                    AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID,
                                    UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo,
                                    void *ioMainBuffer, void *ioSecondaryBuffer)
{
    if (!ioMainBuffer || !inIOCycleInfo)
        return 0;
    Float32 *buf = ioMainBuffer;
    Mbox2Shared *m = live_shm();

    if (inOperationID == kAudioServerPlugInIOOperationReadInput) {
        if (!m) {
            memset(buf, 0, (size_t)inIOBufferFrameSize * kBytesPerFrame);
            return 0;
        }
        int64_t t0 = (int64_t)llround(inIOCycleInfo->mInputTime.mSampleTime);
        int64_t have = (int64_t)atomic_load_explicit(&m->inWritePos, memory_order_acquire);
        int64_t oldest = have - (MBOX2_RING_FRAMES - 512);
        uint64_t missing = 0;
        for (UInt32 i = 0; i < inIOBufferFrameSize; i++) {
            int64_t t = t0 + (int64_t)i;
            if (t >= 0 && t < have && t >= oldest) {
                uint32_t idx = (uint32_t)((uint64_t)t & (MBOX2_RING_FRAMES - 1)) * kChannels;
                buf[i * kChannels] = m->inData[idx];
                buf[i * kChannels + 1] = m->inData[idx + 1];
            } else {
                buf[i * kChannels] = 0;
                buf[i * kChannels + 1] = 0;
                missing++;
            }
        }
        if (missing)
            atomic_fetch_add_explicit(&m->driverMissingFrames, missing, memory_order_relaxed);
    } else if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        if (!m)
            return 0;
        int64_t t0 = (int64_t)llround(inIOCycleInfo->mOutputTime.mSampleTime);
        int64_t played = (int64_t)atomic_load_explicit(&m->outReadPos, memory_order_acquire);
        int64_t limit = played + (MBOX2_RING_FRAMES - 512);
        uint64_t late = 0;
        for (UInt32 i = 0; i < inIOBufferFrameSize; i++) {
            int64_t t = t0 + (int64_t)i;
            if (t >= played && t < limit) {
                uint32_t idx = (uint32_t)((uint64_t)t & (MBOX2_RING_FRAMES - 1)) * kChannels;
                m->outData[idx] = buf[i * kChannels];
                m->outData[idx + 1] = buf[i * kChannels + 1];
            } else {
                late++;
            }
        }
        if (late)
            atomic_fetch_add_explicit(&m->driverLateFrames, late, memory_order_relaxed);
        uint64_t end = (uint64_t)(t0 + (int64_t)inIOBufferFrameSize);
        uint64_t prevEnd = atomic_load_explicit(&m->outWriteEnd, memory_order_relaxed);
        if (t0 >= 0 && end > prevEnd) {
            if ((uint64_t)t0 > prevEnd) /* a gap: a new run of audio starts here */
                atomic_store_explicit(&m->outWriteStart, (uint64_t)t0, memory_order_release);
            atomic_store_explicit(&m->outWriteEnd, end, memory_order_release);
        }
    }
    return 0;
}

static OSStatus Mbox2_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                     UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                     const AudioServerPlugInIOCycleInfo *inIOCycleInfo)
{
    return 0;
}
