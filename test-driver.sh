#!/bin/bash
# Driver test: installs the driver, checks that "Mbox 2" appears, then tests
# unplugging and replugging. Everything goes into driver-test-log.txt.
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

listed() { system_profiler SPAudioDataType 2>/dev/null | grep -q "^ *Mbox 2:"; }

echo
echo ">>> TEST 1: unplugging. In Sound settings pick Mbox 2 as the output and start"
echo ">>> some music. Then UNPLUG the Mbox 2's USB cable and press Return."
read -r -p ">>> (unplug, then Return) "
sleep 6
if listed; then R="still listed 6 s after unplugging"; else R="gone from the list"; fi
echo "  Mbox 2: $R" | tee -a "$OUT"
read -r -p ">>> What happened to the music? (e.g. moved to the Mac's speakers / stopped / froze): " A1
echo "TEST 1 (unplug while playing): device $R; music: $A1" >> "$OUT"

echo
echo ">>> TEST 2: plug the Mbox 2 back in, then press Return. It takes about 10 s to start."
read -r -p ">>> (plug in, then Return) "
T0=$(date +%s); R="did not come back within 45 s"
while [ $(( $(date +%s) - T0 )) -lt 45 ]; do
    if listed; then R="back after $(( $(date +%s) - T0 )) s"; break; fi
    sleep 2
done
echo "  Mbox 2: $R" | tee -a "$OUT"
echo ">>> If the music didn't return to the Mbox 2 on its own, pick Mbox 2 again in Sound settings."
read -r -p ">>> What happened? (e.g. music came back on its own / came back after picking it / silent / clicks): " A2
echo "TEST 2 (plug back in): device $R; music: $A2" >> "$OUT"

echo
echo ">>> TEST 3: record 10 seconds in QuickTime from Mbox 2 and play it back,"
echo ">>> to check the inputs also work after replugging."
read -r -p ">>> What happened? (or type skip): " A3
echo "TEST 3 (recording after replug): $A3" >> "$OUT"

{
echo; echo "########## Helper log (last 60 lines)"
sudo tail -n 60 /Library/Logs/mbox2d.log
echo; echo "########## Our driver's own messages (last 15 minutes)"
log show --last 15m --style compact --predicate 'subsystem == "org.mbox2driver"' 2>/dev/null | tail -n 40
echo; echo "########## Driver messages (last 10 minutes)"
log show --last 10m --style compact --predicate 'subsystem == "org.mbox2driver" OR (eventMessage CONTAINS[c] "mbox2")' 2>/dev/null | tail -n 60
} >> "$OUT" 2>&1

echo
echo "Done. Send back: $(pwd)/$OUT"
echo "The driver stays installed. To remove it: bash uninstall.sh"
