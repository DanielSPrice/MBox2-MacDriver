#!/bin/bash
# Full (regular) Mbox 2 start-up test. The full Mbox 2 drops off the USB bus
# as soon as the helper starts its firmware; this records exactly when it
# leaves and comes back, what it answered, how it is connected and powered,
# and what macOS logged about it. Everything goes into full-mbox2-test-log.txt.
# Changes nothing permanently: the installed helper is stopped for the test
# and started again at the end.
cd "$(dirname "$0")"
OUT=full-mbox2-test-log.txt
PLIST=/Library/LaunchDaemons/org.mbox2driver.helper.plist
TMP=$(mktemp -d)
{
echo "### Full Mbox 2 start-up test  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), processor $(uname -m)"
echo
} > "$OUT"

echo ">>> Unplug the Mbox 2 Mini and plug in ONLY the full Mbox 2."
echo ">>> Quit UA Connect and Focusrite Control if they are open (menu bar icons too)."
echo ">>> Turn the Mbox 2's monitor and headphone knobs down."
read -r -p ">>> How is the Mbox 2 connected? (e.g. straight into the Mac / USB-C adapter / hub or dock): " HOW
echo "Connected: $HOW" >> "$OUT"
sudo -v || exit 1

echo ">>> Building the test tool and helper..."
make -C tool mbox2tool 2>&1 | tail -n 1
make -B -C daemon 2>&1 | tail -n 1

{
echo "########## Programs that open USB devices"
ps -axo pid,comm | grep -iE "UA Connect|Focusrite|usbaudiod|mbox2d" | grep -v grep
echo
echo "########## How it is connected (USB tree)"
ioreg -p IOUSB -w0 2>/dev/null
echo
echo "########## Mbox 2 as macOS sees it"
ioreg -p IOUSB -w0 -l 2>/dev/null | grep -A70 "Mbox 2@" | grep -iE "power|current|bcdDevice|locationID|speed|sessionID|\"USB Address\"" 
system_profiler SPUSBHostDataType SPUSBDataType 2>/dev/null | grep -i -B3 -A18 "mbox"
echo
} >> "$OUT" 2>&1

echo ">>> Stopping the installed helper for the test..."
sudo launchctl bootout system "$PLIST" 2>/dev/null
sleep 8

echo
echo "== TEST A: start the firmware without reserving the Mbox 2 (20 seconds)" | tee -a "$OUT"
tool/mbox2tool watch 20 > "$TMP/a-watch.txt" 2>&1 &
W=$!
sleep 1
tool/mbox2tool boot > "$TMP/a-boot.txt" 2>&1
wait $W
sleep 1
tool/mbox2tool status > "$TMP/a-status.txt" 2>&1
{ echo "-- USB bus:"; cat "$TMP/a-watch.txt"; echo "-- start requests:"; cat "$TMP/a-boot.txt";
  echo "-- afterwards:"; cat "$TMP/a-status.txt"; echo; } >> "$OUT"
grep RESULT "$TMP"/a-*.txt | sed 's/^.*RESULT/  RESULT/'
read -r -p ">>> What did the Mbox 2's lights do? (e.g. nothing / blinked / went out and came back): " L1
echo "TEST A lights: $L1" >> "$OUT"

echo
echo "== TEST B: the helper's way: reserve it, then start it (40 seconds)" | tee -a "$OUT"
sleep 5
tool/mbox2tool watch 40 > "$TMP/b-watch.txt" 2>&1 &
W=$!
sleep 1
sudo daemon/mbox2d --monitor > "$TMP/b-helper.txt" 2>&1 &
H=$!
sleep 35
sudo kill -INT $H 2>/dev/null
wait $H
wait $W
{ echo "-- USB bus:"; cat "$TMP/b-watch.txt"; echo "-- helper:"; cat "$TMP/b-helper.txt"; echo; } >> "$OUT"
grep -E "RESULT|firmware running|dropped|start request|streaming" "$TMP"/b-*.txt | sed 's/^[^:]*:/  /' | head -n 12
read -r -p ">>> What did the Mbox 2's lights do this time? " L2
echo "TEST B lights: $L2" >> "$OUT"

{
echo
echo "########## macOS USB messages (last 3 minutes)"
log show --last 3m --style compact --predicate 'process == "kernel" AND (eventMessage CONTAINS[c] "usb" OR eventMessage CONTAINS[c] "mbox")' 2>/dev/null \
  | grep -iE "mbox|0dba|3000|current|power|disconnect|reset|enumerat|detach|attach|terminat|fail|error" | tail -n 150
} >> "$OUT" 2>&1

echo ">>> Starting the installed helper again..."
sudo launchctl bootstrap system "$PLIST" 2>/dev/null
rm -rf "$TMP"
echo ">>> Done. Please send $OUT"
