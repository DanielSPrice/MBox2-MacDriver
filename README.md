# Mbox 2 driver for modern macOS

Avid's last Mbox 2 driver (10.3.9) is an Intel-only kernel extension built on
USB parts of macOS that Apple removed in macOS 11 Big Sur, so it can't be
patched. This project is building a replacement that runs as an ordinary
program (no kernel extension), based on how the open-source Linux driver
talks to the Mbox 2.

Step 1 is a small command-line tool, `mbox2tool`. It checks whether modern
macOS lets a program start the Mbox 2 and receive audio from it. If it does,
step 2 is a real audio driver that makes the Mbox 2 show up in Sound settings,
GarageBand, Logic, OBS and so on.

## What you need

- Your Mac (Intel or Apple Silicon, any recent macOS)
- The Mbox 2, plugged straight into the Mac (avoid hubs for this test)
- Apple's free developer command-line tools. In Terminal, run
  `xcode-select --install` and click Install. Skip this if you already have them.
- Something to plug into inputs 1 and 2 (a mic, guitar, or a phone playing music)

## Step 1: the test tool (`tool/mbox2tool`)

1. Unzip `mbox2-driver.zip`, for example into your Downloads folder.
2. Open Terminal and go into the `tool` folder:
   `cd ~/Downloads/mbox2-driver/tool`
3. Quit Focusrite Control if it's running. Plug headphones or speakers into
   the Mbox 2 and turn its volume knob low to start with.
4. Run `bash run-tests.sh` and follow its prompts. It asks for your Mac
   password, because reserving the Mbox 2 for the tool needs administrator
   rights. It plays a test tone, records 5 seconds, and plays the recording
   back, asking what you heard each time.
5. Send back `mbox2-test-log.txt` from the `tool` folder.

The tool doesn't change anything on your Mac permanently and installs nothing.
When it finishes it hands the Mbox 2 back to macOS, and unplugging the Mbox 2
always puts it back to normal.

## What it does

| Command | What it does |
|---|---|
| `./mbox2tool list` | Lists every USB device macOS reports, with its IDs |
| `./mbox2tool info` | Shows what macOS sees and the device's own description of itself |
| `./mbox2tool boot` | Sends the command that starts the Mbox 2's built-in firmware |
| `./mbox2tool status` | Asks the Mbox 2 whether its firmware is running |
| `./mbox2tool reenumerate` | Resets the device and makes macOS detect it again |
| `./mbox2tool setrate` | Sets 48 kHz and reads it back |
| `sudo ./mbox2tool record --capture 5 file.wav` | Records 5 seconds from inputs 1–2 |
| `sudo ./mbox2tool play --capture 6` | Plays a test tone: left, then right, then both |
| `sudo ./mbox2tool play --capture file.wav` | Plays a 48 kHz WAV file to outputs 1–2 |

## What the tests have shown so far (macOS 26.7, Apple Silicon)

- The tool finds the Mbox 2 (USB vendor 0x0dba, product 0x3000; full speed).
- The startup command works. The Mbox 2 reports "loading" (0x01) for about
  3 seconds, then "ready" (0x02). Its USB descriptors don't change after startup.
- Any reset (unplugging, re-detection, a dropout) stops the firmware, so it
  has to be started again every time.
- Apple's user-space USB audio service, `usbaudiod`, takes the audio interfaces
  as soon as the Mbox 2 is plugged in. While it holds them, the device tends to
  drop off the bus during startup, and QuickTime doesn't offer it as an input.
- Reserving the device ("capture", `kUSBReEnumerateCaptureDeviceMask`, needs
  administrator rights) keeps `usbaudiod` off it. The firmware then starts
  cleanly, and recording works: 5 seconds at 48 kHz with no errors, exactly
  288 bytes per 1 ms frame, and the audio sounds right as 24-bit big-endian.
- Playback works too: a clean test tone, left and right correct, no transfer
  errors. The Mbox 2's clock feedback reads 47.996–48.004 samples per ms, and
  following it keeps playback in step with the device. There's a small pop
  when the outputs switch on and off.
- Even while reserved, the Mbox 2 sometimes drops off the bus during startup,
  usually right after another program has let go of it, and can take more than
  3 seconds to come back. The helper handles this by waiting for it, reserving
  it again, and retrying.
- The background helper (step 2a) works in monitor mode: about 90 seconds of
  steady 48 kHz in and out, no underruns, no errors, and clean audio. The
  reserved device keeps the same registry ID, so the helper waits 3 seconds
  after reserving it and then uses the device it finds. Playback's buffer
  creeps up by about 1 frame every 15 seconds, so the Core Audio driver needs
  a gentle correction for this.

## Design this points to

Reserving the device needs administrator rights, and Core Audio drivers run
inside macOS's audio service without them. So the driver will have two parts:

1. A background helper (a LaunchDaemon running as root). It reserves the
   Mbox 2 when it's plugged in, starts the firmware, and streams the audio over
   USB.
2. A Core Audio driver (an AudioServerPlugIn, the same kind BlackHole uses).
   It shows "Mbox 2" in Sound settings and apps, and exchanges audio with the
   helper through shared memory.

## Step 2a: the background helper (`daemon/mbox2d`)

The always-running half of the driver. It waits for the Mbox 2, reserves it,
starts its firmware, and keeps recording and playback streaming through
buffers that the Core Audio driver will connect to in step 2b. It recovers on
its own when the Mbox 2 is unplugged, replugged, or drops off the bus. For
testing, `--monitor` sends inputs 1–2 straight to outputs 1–2.

To test it, quit Focusrite Control, plug in headphones (volume low), then:

    cd ~/Downloads/mbox2-driver/daemon
    bash run-monitor.sh

Listen for clicks or dropouts for a minute or two, unplug and replug the
Mbox 2 once, then press Ctrl-C. Send back `mbox2d-log.txt`.

Every 5 seconds the helper prints the input and output rates (both should be
48000 Hz), input levels, the device's clock, how much audio is buffered, and
counts of underruns, overruns and errors (ideally all 0).

## Next steps

- **2b. Core Audio driver.** An AudioServerPlugIn that shows "Mbox 2" in Sound
  settings and apps. It exchanges audio with the helper through shared memory
  and follows the Mbox 2's clock.
- **3. Installer.** Installs the helper as a LaunchDaemon so it starts with the
  Mac, and installs the driver into `/Library/Audio/Plug-Ins/HAL`.
- **Later.** Soften the start-up pop, MIDI, 44.1 kHz if the hardware allows it,
  and S/PDIF.

## Credits

The boot sequence and audio format come from the Linux kernel's USB audio
support (`sound/usb/quirks.c` and `sound/usb/quirks-table.h`).
