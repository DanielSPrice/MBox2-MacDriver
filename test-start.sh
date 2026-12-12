#!/bin/bash
# Start-up test for firmware 1.43: installs this version of the driver, then
# for each Mbox 2 you plug in, checks that it starts and appears in Sound
# settings, and that it plays and records. Everything goes into
# start-test-log.txt.
cd "$(dirname "$0")"
OUT=start-test-log.txt
LOG=/Library/Logs/mbox2d.log
{
echo "### Mbox 2 start-up test  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), processor $(uname -m)"
echo
} > "$OUT"

listed() { system_profiler SPAudioDataType 2>/dev/null | grep -q "^ *Mbox 2:"; }

echo ">>> Quit UA Connect, Focusrite Control and Brave."
read -r -p ">>> Press Return to build and install... "
bash install.sh 2>&1 | tail -n 5 | tee -a "$OUT"

for round in 1 2; do
    echo
    read -r -p ">>> Unplug any Mbox 2. Then type which unit you will plug in (full / Mini), or Return to finish: " UNIT
    [ -z "$UNIT" ] && break
    MARK=$(sudo wc -l < "$LOG")
    echo ">>> Now plug in the $UNIT Mbox 2 (phantom power off). Waiting up to 90 seconds..."
    T0=$(date +%s); ok=0
    while [ $(( $(date +%s) - T0 )) -lt 90 ]; do
        if listed; then ok=1; break; fi
        sleep 2
    done
    {
    echo "== $UNIT"
    if [ $ok = 1 ]; then echo "  Mbox 2 appeared in Sound settings after $(( $(date +%s) - T0 )) s"
    else echo "  Mbox 2 did NOT appear within 90 s"; echo "  every USB device macOS sees:"
         ioreg -p IOUSB -w0 2>/dev/null | sed 's/^/    /'
         system_profiler SPUSBHostDataType 2>/dev/null | grep -E "^ {8}[^ ].*:$|Vendor ID|Product ID|Product Version" | sed 's/^/  /'; fi
    } | tee -a "$OUT"
    if [ $ok = 1 ]; then
        echo ">>> Pick Mbox 2 as output in Sound settings and play some music for ~20 seconds."
        read -r -p ">>> How did it sound? (normal / clicks / silent): " A1
        echo ">>> Record ~5 seconds in QuickTime Player from Mbox 2 and play it back."
        read -r -p ">>> How did the recording sound? (normal / clicks / silent): " A2
        { echo "  music: $A1"; echo "  recording: $A2"; } >> "$OUT"
    fi
    read -r -p ">>> What did the lights do while it was starting? " L
    read -r -p ">>> Is the S/PDIF light blinking now? (yes / no / steady on / off): " SP
    { echo "  lights: $L"; echo "  S/PDIF light now: $SP"; } >> "$OUT"
    { echo "  helper log:"; sudo tail -n +$(( MARK + 1 )) "$LOG" | grep -v " Hz, out " | head -n 70 | sed 's/^/    /'
      sudo tail -n +$(( MARK + 1 )) "$LOG" | grep " Hz, out " | tail -n 3 | sed 's/^/    /'; echo; } >> "$OUT"
done
echo ">>> Done. Please send $OUT"
