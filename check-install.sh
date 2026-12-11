#!/bin/bash
# Checks an installed Mbox 2 driver (from the package or install.sh) and
# collects what's needed to diagnose it into check-log.txt. Needs no
# developer tools, so it works on any Mac the package was installed on.
cd "$(dirname "$0")"
OUT=check-log.txt
LOG=/Library/Logs/mbox2d.log
SUPPORT="/Library/Application Support/Mbox2Driver"
{
echo "### Mbox 2 install check  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), $(uname -m), $(sysctl -n machdep.cpu.brand_string 2>/dev/null)"
echo
} > "$OUT"

listed() { system_profiler SPAudioDataType 2>/dev/null | grep -q "^ *Mbox 2:"; }
ok() { echo "  OK    $1" | tee -a "$OUT"; }
bad() { echo "  FAIL  $1" | tee -a "$OUT"; }

echo ">>> Quit Focusrite Control. Plug in the Mbox 2 and headphones (volume LOW)."
read -r -p ">>> Press Return to check (you may be asked for your Mac password)... "
sudo -v

echo "== Installed files" | tee -a "$OUT"
if pkgutil --pkg-info org.mbox2driver.pkg >/dev/null 2>&1; then
    pkgutil --pkg-info org.mbox2driver.pkg | sed 's/^/  /' | tee -a "$OUT"
else
    echo "  (not installed from the package)" | tee -a "$OUT"
fi
for f in "$SUPPORT/mbox2d" "$SUPPORT/mbox2rate" "$SUPPORT/uninstall.sh" "$SUPPORT/set-latency.sh" \
         /Library/LaunchDaemons/org.mbox2driver.helper.plist /Library/Audio/Plug-Ins/HAL/Mbox2Driver.driver; do
    [ -e "$f" ] && ok "$f" || bad "$f missing"
done
for f in "$SUPPORT/mbox2d" /Library/Audio/Plug-Ins/HAL/Mbox2Driver.driver; do
    BIN="$f"; [ -d "$f" ] && BIN="$f/Contents/MacOS/Mbox2Driver"
    echo "  $(basename "$f"): $(file -b "$BIN" | tr '\n' ' ')" | tee -a "$OUT"
    codesign --verify "$f" 2>/dev/null && ok "signature of $(basename "$f")" || bad "signature of $(basename "$f")"
done
/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" /Library/Audio/Plug-Ins/HAL/Mbox2Driver.driver/Contents/Info.plist 2>/dev/null | sed 's/^/  driver version: /' | tee -a "$OUT"

echo "== Helper" | tee -a "$OUT"
if sudo launchctl print system/org.mbox2driver.helper >/dev/null 2>&1; then
    ok "helper loaded ($(sudo launchctl print system/org.mbox2driver.helper | grep -m1 'state =' | xargs))"
else
    bad "helper not loaded"
fi

echo "== Mbox 2" | tee -a "$OUT"
echo ">>> Waiting up to 45 seconds for Mbox 2..."
T0=$(date +%s); FOUND=""
while [ $(( $(date +%s) - T0 )) -lt 45 ]; do listed && { FOUND=1; break; }; sleep 2; done
[ -n "$FOUND" ] && ok "Mbox 2 listed after $(( $(date +%s) - T0 )) s" || bad "Mbox 2 not listed"

if [ -n "$FOUND" ]; then
    echo "== Sample rates" | tee -a "$OUT"
    "$SUPPORT/mbox2rate" 44100 2>&1 | sed 's/^/  /' | tee -a "$OUT"
    sleep 3
    "$SUPPORT/mbox2rate" 48000 2>&1 | sed 's/^/  /' | tee -a "$OUT"
    sleep 3

    echo
    echo ">>> In Sound settings pick Mbox 2 as the output and play music for about"
    echo ">>> 30 seconds. Then record a few seconds in QuickTime from Mbox 2."
    read -r -p ">>> Music: how did it sound? (normal / clicks / silent): " A1
    read -r -p ">>> Recording: how did it sound? (normal / clicks / silent / skipped): " A2
    echo "MUSIC: $A1" >> "$OUT"
    echo "RECORDING: $A2" >> "$OUT"
fi

{
echo; echo "########## Driver messages (last 15 minutes)"
log show --last 15m --style compact --predicate 'subsystem == "org.mbox2driver"' 2>/dev/null | tail -n 30
echo; echo "########## Helper log (last 40 lines)"
sudo tail -n 40 "$LOG"
} >> "$OUT" 2>&1

echo
echo "Done. Send back: $(pwd)/$OUT"
