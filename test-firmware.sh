#!/bin/bash
# Firmware 1.43 start-up test. Finds out what an Mbox 2 with the newer
# firmware does after it is told to start: does it reset itself and come back
# already running (with different USB descriptions)? Run it once per unit.
# Everything goes into firmware-test-log.txt. The installed helper is
# stopped during the test and started again at the end.
cd "$(dirname "$0")"
OUT=firmware-test-log.txt
PLIST=/Library/LaunchDaemons/org.mbox2driver.helper.plist
{
echo "### Mbox 2 firmware start-up test  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), processor $(uname -m)"
} > "$OUT"

echo ">>> Plug in ONE Mbox 2 (phantom power off). Quit UA Connect and Focusrite Control."
read -r -p ">>> Which unit is plugged in? (Mini / full): " UNIT
read -r -p ">>> How did you update the firmware? (updater name/version, and on which computer): " HOW
{ echo "Unit: $UNIT"; echo "Firmware update: $HOW"; echo; } >> "$OUT"
sudo -v || exit 1
make -C tool mbox2tool 2>&1 | tail -n 1

echo ">>> Stopping the installed helper for the test..."
sudo launchctl bootout system "$PLIST" 2>/dev/null
echo ">>> Unplug the Mbox 2, wait 3 seconds, plug it back in."
read -r -p ">>> Press Return about 10 seconds after plugging it in... "

echo; echo "== TEST 1: one start request, then watch (25 seconds)" | tee -a "$OUT"
sudo tool/mbox2tool starttest 25 2>&1 | tee -a "$OUT" | grep -E "GONE|CAME BACK|request|RESULT"
read -r -p ">>> What did the lights do? " L1
echo "TEST 1 lights: $L1" >> "$OUT"

echo
echo ">>> Unplug the Mbox 2, wait 3 seconds, plug it back in."
read -r -p ">>> Press Return about 10 seconds after plugging it in... "
echo; echo "== TEST 2: start request every 0.5 s, as the helper does (25 seconds)" | tee -a "$OUT"
sudo tool/mbox2tool starttest --poll 25 2>&1 | tee -a "$OUT" | grep -E "GONE|CAME BACK|request|RESULT"
read -r -p ">>> What did the lights do? " L2
echo "TEST 2 lights: $L2" >> "$OUT"

{
echo
echo "########## macOS USB messages about the Mbox 2 (last 4 minutes)"
log show --last 4m --style compact --predicate 'process == "kernel" AND eventMessage CONTAINS "Mbox 2"' 2>/dev/null | tail -n 80
} >> "$OUT" 2>&1

echo ">>> Starting the installed helper again..."
sudo launchctl bootstrap system "$PLIST" 2>/dev/null
echo ">>> Done. Please send $OUT"
