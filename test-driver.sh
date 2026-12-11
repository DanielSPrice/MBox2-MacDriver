#!/bin/bash
# Step 2b test: installs the driver, checks that "Mbox 2" appears, plays a
# spoken test through it, then collects everything into driver-test-log.txt.
cd "$(dirname "$0")"
OUT=driver-test-log.txt
{
echo "### Mbox 2 driver test  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), processor $(uname -m)"
echo
} > "$OUT"

echo ">>> Quit Focusrite Control and any test copy of mbox2d. Plug in the Mbox 2."
echo ">>> Plug headphones into the Mbox 2 and turn its volume LOW."
read -r -p ">>> Press Return to build and install... "
bash install.sh 2>&1 | tee -a "$OUT"

echo
echo ">>> Waiting 15 seconds for the helper to start the Mbox 2..."
sleep 15
{
echo; echo "########## Audio devices macOS sees"
system_profiler SPAudioDataType 2>/dev/null | grep -B2 -A12 "Mbox 2" || echo "(no device named Mbox 2)"
} 2>&1 | tee -a "$OUT"

echo
read -r -p ">>> TEST 1: a voice will speak through the Mbox 2's outputs. Press Return... "
# say's device list, then the Mbox 2's number from it (matching by name failed last time)
say -a '?' 2>&1 | sed 's/^/  say device: /' | tee -a "$OUT"
DEV=$(say -a '?' 2>/dev/null | awk '/Mbox 2/ {print $1; exit}')
echo "  using say device: ${DEV:-none found, trying the name}" | tee -a "$OUT"
say -a "${DEV:-Mbox 2}" "Hello. This is a test of the Mbox 2 driver. One, two, three, four, five." 2>&1 | tee -a "$OUT"
read -r -p ">>> What did you hear? (e.g. clear voice / crackly / too fast or slow / nothing): " A1
echo "TEST 1 (say through Mbox 2): $A1" >> "$OUT"

echo
echo ">>> TEST 2: recording. Open QuickTime Player, choose File > New Audio Recording,"
echo ">>> click the arrow next to the record button and pick Mbox 2. Record about"
echo ">>> 10 seconds of you speaking or playing into input 1, then play it back."
read -r -p ">>> What happened? (e.g. recorded fine / crackly / Mbox 2 not listed / silent): " A2
echo "TEST 2 (QuickTime recording from Mbox 2): $A2" >> "$OUT"

echo
echo ">>> TEST 3 (optional): set Mbox 2 as the output in Sound settings and play some"
echo ">>> music for a minute or two. Listen for clicks or dropouts."
read -r -p ">>> What happened? (or type skip): " A3
echo "TEST 3 (music for a few minutes): $A3" >> "$OUT"

{
echo; echo "########## Helper log (last 60 lines)"
sudo tail -n 60 /Library/Logs/mbox2d.log
echo; echo "########## Driver messages (last 10 minutes)"
log show --last 10m --style compact --predicate 'subsystem == "org.mbox2driver" OR (eventMessage CONTAINS[c] "mbox2")' 2>/dev/null | tail -n 60
} >> "$OUT" 2>&1

echo
echo "Done. Send back: $(pwd)/$OUT"
echo "The driver stays installed. To remove it: bash uninstall.sh"
