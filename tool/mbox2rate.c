/*
 * mbox2rate — shows or sets the "Mbox 2" device's sample rate, the same
 * setting as the Format menu in Audio MIDI Setup.
 *
 *   ./mbox2rate            show it
 *   ./mbox2rate 44100      switch to 44.1 kHz (or 48000)
 *
 * Build: clang -o mbox2rate mbox2rate.c -framework CoreAudio -framework CoreFoundation
 */
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static AudioObjectID find_device(void)
{
    CFStringRef uid = CFSTR("Mbox2Driver_Device");
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 size = sizeof dev;
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain };
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof uid, &uid, &size, &dev) != noErr)
        return kAudioObjectUnknown;
    return dev;
}

static Float64 get_rate(AudioObjectID dev)
{
    Float64 r = 0;
    UInt32 size = sizeof r;
    AudioObjectPropertyAddress a = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain };
    AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &r);
    return r;
}

int main(int argc, char **argv)
{
    AudioObjectID dev = find_device();
    if (dev == kAudioObjectUnknown) {
        printf("Mbox 2 is not listed right now (is it plugged in and the driver installed?)\n");
        return 1;
    }
    if (argc > 1) {
        Float64 want = atof(argv[1]);
        AudioObjectPropertyAddress a = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal,
                                         kAudioObjectPropertyElementMain };
        OSStatus err = AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof want, &want);
        if (err != noErr) {
            printf("could not set %.0f Hz (error %d)\n", want, (int)err);
            return 1;
        }
        for (int i = 0; i < 20 && get_rate(dev) != want; i++)
            usleep(100000);
    }
    printf("Mbox 2 sample rate: %.0f Hz\n", get_rate(dev));
    return 0;
}
