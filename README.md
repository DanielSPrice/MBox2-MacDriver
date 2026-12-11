# Mbox 2 driver for modern macOS

A replacement driver for the **Digidesign Mbox 2** (USB) on current macOS,
including Apple Silicon Macs. Avid's last driver (10.3.9) is an Intel-only
kernel extension built on USB parts of macOS that Apple removed in macOS 11,
so it can't be patched. This project drives the Mbox 2 from ordinary
programs instead, with no kernel extension, based on how the open-source
Linux driver talks to it.

**Status: working (version 0.5.0).** "Mbox 2" appears in Sound settings and
apps with inputs 1–2 and outputs 1–2 at 44.1 or 48 kHz. Tested with an
Mbox 2 Mini on macOS 26 (Apple Silicon, M3 Max) and macOS 15 (Intel Core
i7): recording, playback, unplugging and replugging, sleep and wake. MIDI
and S/PDIF (full Mbox 2 only) aren't supported yet.

## Download

Get `Mbox2Driver-0.5.0.pkg` from the
[Releases page](https://github.com/DanielSPrice/MBox2-MacDriver/releases)
and double-click it. Needs macOS 12 or later; works on Apple Silicon and
Intel. The package isn't signed with an Apple Developer ID, so macOS blocks
it the first time: click Done, then go to System Settings > Privacy &
Security and click **Open Anyway**. If Focusrite Control or other audio
software is using the Mbox 2, quit it first.

## How it works

Two parts:

1. **Background helper** (`daemon/mbox2d`), a LaunchDaemon running as root.
   It reserves the Mbox 2 when it's plugged in, so macOS's own USB audio
   service leaves it alone. Reserving a device needs administrator rights. It
   then starts the Mbox 2's firmware (again after every replug), streams
   recording and playback over USB, and measures the Mbox 2's clock.
2. **Core Audio driver** (`driver/Mbox2Driver.driver`), an AudioServerPlugIn,
   the same kind of driver BlackHole uses. It makes "Mbox 2" appear in Sound
   settings and every audio app. It gets audio and the clock from the helper
   through shared memory (`common/mbox2_shared.h`). Only macOS's audio service
   may connect to the helper, so other programs can't listen to the inputs
   without microphone permission.

Timing follows the Mbox 2's own clock. The helper measures which USB frame
carried which recorded samples, and publishes that as "this sample happened
at this host time". The driver reports that to Core Audio, and playback
follows the same line.

## What you need

- A Mac on macOS 12 or later (Intel or Apple Silicon)
- The Mbox 2, plugged straight into the Mac (avoid hubs)
- Apple's free developer command-line tools. In Terminal, run
  `xcode-select --install` and click Install. Skip this if you already have them.
- Quit **Focusrite Control** (or similar apps that watch USB audio devices)
  while testing

## Installing with the package

`bash installer/build.sh` (on a Mac with the Xcode Command Line Tools) builds
`build/Mbox2Driver-VERSION.pkg`, for Apple Silicon and Intel, macOS 12 or
later. Double-click it to install; the Mac you install on needs no developer
tools. The package isn't signed with an Apple Developer ID, so the first
time macOS refuses to open it: go to System Settings > Privacy & Security
and click **Open Anyway**.

It installs:

- `/Library/Application Support/Mbox2Driver/`: the helper (`mbox2d`),
  `mbox2rate`, `set-latency.sh` and `uninstall.sh`
- `/Library/LaunchDaemons/org.mbox2driver.helper.plist`
- `/Library/Audio/Plug-Ins/HAL/Mbox2Driver.driver`

To uninstall: `sudo "/Library/Application Support/Mbox2Driver/uninstall.sh"`.
`bash check-install.sh` checks an installation and collects a log, without
needing developer tools.

## Installing from source and testing

Download this repository (green **Code** button, then **Download ZIP**, or
`git clone`). Unzip it, then in Terminal:

    cd ~/Downloads/MBox2-MacDriver-main     # wherever you unzipped it
    bash test-driver.sh

It builds and installs both parts, checks that "Mbox 2" appears, then walks
you through unplugging and replugging it and recording afterwards.
Everything goes into `driver-test-log.txt`. It asks for your Mac password,
because installing needs administrator rights.

To install without the tests: `bash install.sh`. To remove everything and
give the Mbox 2 back to macOS: `bash uninstall.sh`.

### Sample rate

The Mbox 2 runs at 48 kHz or 44.1 kHz. Pick one in Audio MIDI Setup (select
Mbox 2, then Format), or from Terminal with `tool/mbox2rate 44100` (build it
with `make -C tool`). Switching takes about a second; the helper restarts the
audio streams without resetting the Mbox 2.

### Clicks and pops

When an app stops playing mid-sound, or the helper stops, the last sample is
let die away over about 3 ms instead of jumping to silence, and when audio
starts it fades in over 2 ms; either jump would be heard as a click.
`bash test-pop.sh` walks through the moments a pop could happen.

### Latency

The helper prepares playback a few milliseconds before it plays: 8 ms by
default, which puts playback about 10 ms behind and recording about 6 ms.
Lower is snappier, but if the Mac is ever too busy to keep up you'll hear
clicks. Change it with

    bash set-latency.sh 5     # 2 to 24

`bash test-latency.sh` tries 8, 5 and 3 ms while you play music on a busy Mac
and keeps the lowest one that ran cleanly. The helper's status lines show
the setting and the closest it came to running late ("closest N ms").

The helper writes its log to `/Library/Logs/mbox2d.log`.

## Test tools

- `tool/mbox2tool`: step 1. A command-line tool that finds the Mbox 2,
  starts it, records to a WAV file and plays a test tone or a WAV file
  (`cd tool && bash run-tests.sh`).
- `daemon/mbox2d --monitor`: the helper on its own, with inputs played
  straight to the outputs (`cd daemon && bash run-monitor.sh`). Uninstall the
  driver first, or the installed helper will already have the Mbox 2.

## What the tests have shown (macOS 26.7, Apple Silicon)

- The Mbox 2 is USB vendor 0x0dba, product 0x3000, full speed. It sends and
  receives 2 channels of 24-bit **big-endian** audio at 48 kHz.
- Startup: vendor request 0x85 (type 0xC0, wValue 1, 18 bytes), polled every
  0.5 s. The device answers 0x01 ("loading") for about 3 s, then 0x02
  ("ready"). Its USB descriptors don't change. Any reset stops the firmware.
- Apple's user-space USB audio service (`usbaudiod`) takes the audio
  interfaces as soon as the Mbox 2 is plugged in. It can't stream the
  device: it doesn't show in QuickTime, and startup tends to fail while
  `usbaudiod` holds it.
- Reserving the device (`USBDeviceReEnumerate` with
  `kUSBReEnumerateCaptureDeviceMask`, as root) keeps `usbaudiod` off it. The
  reserved device keeps the same registry ID. macOS's ID-based notifications
  don't fire for it, so the helper looks for it once a second.
- Recording: interface 4, alt setting 2, isochronous IN endpoint 0x85.
  Playback: interface 2, alt setting 2, isochronous OUT endpoint 0x03
  (asynchronous). Clock feedback comes on 0x83 and reads 47.996–48.004 samples
  per ms. Both were clean in tests, with no transfer errors.
- The Mbox 2 sometimes drops off the bus during startup, mostly right after
  another program has let go of it. The helper waits, reserves it again and
  retries.
- There's a small pop when the outputs switch on and off.

"Mbox 2" appears in Sound settings about 10 seconds after the Mbox 2 is
plugged in, once the helper has started it, and goes away about 3 seconds
after it's unplugged.

## Next steps

- Sign and notarize the package (needs an Apple Developer account).
- MIDI and S/PDIF, for the full Mbox 2 (the Mbox 2 Mini has neither).

## Credits

The startup sequence and audio format come from the Linux kernel's USB audio
support (`sound/usb/quirks.c` and `sound/usb/quirks-table.h`). No code from
Avid's driver is used or included.
