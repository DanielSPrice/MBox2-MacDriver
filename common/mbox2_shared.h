/*
 * mbox2_shared.h — the memory shared between the background helper (mbox2d)
 * and the Core Audio driver (Mbox2.driver).
 *
 * The helper creates one block of this layout and hands it to the driver over
 * XPC. Everything in it is lock-free: the helper's USB thread and the driver's
 * real-time audio thread never wait for each other.
 *
 * Timeline: every position below is a "timeline sample", counting the Mbox 2's
 * recorded samples since streaming started. It is the Mbox 2's own clock, and
 * it is also the sample time the driver reports to Core Audio.
 */
#ifndef MBOX2_SHARED_H
#define MBOX2_SHARED_H

#include <stdatomic.h>
#include <stdint.h>

/* The helper's XPC service name. Also listed in the driver's Info.plist
 * (AudioServerPlugIn_MachServices) and the helper's LaunchDaemon plist. */
#define MBOX2_SERVICE_NAME "org.mbox2driver.helper"

#define MBOX2_SHM_MAGIC 0x4D42583244525632ULL /* "MBX2DRV2" */
#define MBOX2_SHM_VERSION 4

#define MBOX2_SAMPLE_RATE 48000 /* default; 44100 also works */
#define MBOX2_CHANNELS 2
#define MBOX2_RING_FRAMES 16384 /* power of two, about 341 ms */

enum {
    MBOX2_STATE_NO_DEVICE = 0, /* no Mbox 2, or not streaming yet */
    MBOX2_STATE_STREAMING = 1,
};

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t ringFrames;

    _Atomic uint32_t state;
    /* Changes every time streaming (re)starts; the timeline restarts at 0. */
    _Atomic uint32_t seed;

    /* Clock: timeline sample `sampleAnchor` happened at host time
     * `hostAnchor` (mach_absolute_time units), and one sample lasts
     * `hostTicksPerSample` host ticks. Written by the helper under a sequence
     * lock: odd clockSeq = being updated. */
    _Atomic uint32_t clockSeq;
    _Atomic double sampleAnchor;
    _Atomic uint64_t hostAnchor;
    _Atomic double hostTicksPerSample;

    /* Recording: timeline samples [inWritePos - ringFrames, inWritePos) are
     * in inData, at index (sample % ringFrames). */
    _Atomic uint64_t inWritePos;

    /* Playback: the driver writes timeline sample t at index
     * (t % ringFrames) of outData. The helper sends samples below outReadPos
     * to the Mbox 2 and then clears them; anything written below outReadPos
     * is too late and is ignored. */
    _Atomic uint64_t outReadPos;

    /* Statistics, for the helper's status line. */
    _Atomic uint64_t driverLateFrames;   /* playback written too late */
    _Atomic uint64_t driverMissingFrames; /* recording asked for but not there */
    _Atomic uint32_t driverIORunning;    /* 1 while an app is using the device */

    /* Set by the helper before it shares the memory: the safety offsets (in
     * samples) the driver reports to Core Audio, matching how far ahead the
     * helper works. */
    uint32_t inSafetyOffset, outSafetyOffset;

    /* Playback: the driver has written timeline samples [outWriteStart,
     * outWriteEnd) without a gap. Outside that there is no audio from an
     * app, so the helper fades out instead of cutting off, and fades in when
     * audio starts (either jump would click). The driver stores Start
     * before End. */
    _Atomic uint64_t outWriteStart, outWriteEnd;

    /* Sample rate: the driver asks for one (44100 or 48000), the helper
     * switches the Mbox 2 to it and then sets currentRate. */
    _Atomic uint32_t requestedRate, currentRate;

    uint8_t pad[32];
    float inData[MBOX2_RING_FRAMES * MBOX2_CHANNELS];
    float outData[MBOX2_RING_FRAMES * MBOX2_CHANNELS];
} Mbox2Shared;

/* Reads the clock consistently. Returns 0 if it isn't valid yet. */
static inline int mbox2_read_clock(Mbox2Shared *m, double *sampleAnchor, uint64_t *hostAnchor,
                                   double *ticksPerSample)
{
    for (int tries = 0; tries < 100; tries++) {
        uint32_t s1 = atomic_load_explicit(&m->clockSeq, memory_order_acquire);
        if (s1 & 1)
            continue;
        double sa = atomic_load_explicit(&m->sampleAnchor, memory_order_relaxed);
        uint64_t ha = atomic_load_explicit(&m->hostAnchor, memory_order_relaxed);
        double tps = atomic_load_explicit(&m->hostTicksPerSample, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        uint32_t s2 = atomic_load_explicit(&m->clockSeq, memory_order_relaxed);
        if (s1 == s2) {
            if (tps <= 0 || ha == 0)
                return 0;
            *sampleAnchor = sa;
            *hostAnchor = ha;
            *ticksPerSample = tps;
            return 1;
        }
    }
    return 0;
}

static inline void mbox2_write_clock(Mbox2Shared *m, double sampleAnchor, uint64_t hostAnchor,
                                     double ticksPerSample)
{
    uint32_t s = atomic_load_explicit(&m->clockSeq, memory_order_relaxed);
    atomic_store_explicit(&m->clockSeq, s + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&m->sampleAnchor, sampleAnchor, memory_order_relaxed);
    atomic_store_explicit(&m->hostAnchor, hostAnchor, memory_order_relaxed);
    atomic_store_explicit(&m->hostTicksPerSample, ticksPerSample, memory_order_relaxed);
    atomic_store_explicit(&m->clockSeq, s + 2, memory_order_release);
}

#endif
