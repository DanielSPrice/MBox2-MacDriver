First release of a replacement driver for the Digidesign Mbox 2 on current macOS, including Apple Silicon Macs. No kernel extension.

**Install:** download `Mbox2Driver-0.5.0.pkg` below and double-click it. Needs macOS 12 or later, Apple Silicon or Intel. The package isn't signed with an Apple Developer ID, so macOS blocks it the first time: click Done, then open System Settings > Privacy & Security and click **Open Anyway**. Plug in the Mbox 2; "Mbox 2" appears in Sound settings about 10 seconds later.

**What works**
- Inputs 1–2 and outputs 1–2 at 44.1 or 48 kHz (choose in Audio MIDI Setup > Format)
- Plugging in, unplugging and replugging, sleep and wake
- Playback about 10 ms behind by default; adjustable
- Fades instead of clicks when apps start and stop

**Tested on** an Mbox 2 Mini with macOS 26.7 (Apple Silicon, M3 Max) and macOS 15.8 (Intel Core i7).

**Not yet:** MIDI and S/PDIF (full Mbox 2 only).

**Uninstall:** `sudo "/Library/Application Support/Mbox2Driver/uninstall.sh"`

This is an independent project, not made or supported by Avid or Digidesign. It contains no Avid code.
