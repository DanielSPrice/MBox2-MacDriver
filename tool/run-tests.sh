#!/bin/bash
# Round 4 of the Mbox 2 test: playback. Saves everything to mbox2-test-log.txt.
# Before running: quit Focusrite Control. Plug headphones or speakers into the
# Mbox 2 and turn its volume knob LOW to start with.
cd "$(dirname "$0")"
LOG=mbox2-test-log.txt
rm -f mbox2tool
echo ">>> Some steps need administrator rights. Type your Mac login password if asked"
echo ">>> (nothing shows while you type)."
sudo -v || exit 1
{
echo "### Mbox 2 test log (round 4)  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), processor $(uname -m)"
echo
make || exit 1
} 2>&1 | tee "$LOG"

echo
read -r -p ">>> TEST 1: a 440 Hz tone for 6 seconds: left only, then right only, then both. Press Return to play... "
{
echo; echo "########## 1. Test tone"
sudo ./mbox2tool play --capture 6
} 2>&1 | tee -a "$LOG"
read -r -p ">>> What did you hear? (e.g. clean tone left/right/both, clicks, crackles, distortion, nothing): " A1
echo "Heard: $A1" >> "$LOG"

echo
read -r -p ">>> TEST 2: record 5 seconds. Make some sound into inputs 1 and 2, then press Return... "
{
echo; echo "########## 2. Record"
sudo ./mbox2tool record --capture 5 mbox2-test.wav
sudo chown "$(id -u)" mbox2-test.wav mbox2-test.wav.raw 2>/dev/null
} 2>&1 | tee -a "$LOG"

echo
read -r -p ">>> TEST 3: play that recording back through the Mbox 2. Press Return... "
{
echo; echo "########## 3. Play the recording back"
sudo ./mbox2tool play --capture mbox2-test.wav
} 2>&1 | tee -a "$LOG"
read -r -p ">>> What did you hear? (e.g. clean, clicks, crackles, too fast/slow, nothing): " A3
echo "Heard: $A3" >> "$LOG"

echo
echo "Done. Send back the file: $(pwd)/$LOG"
