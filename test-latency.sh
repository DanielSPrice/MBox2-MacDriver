#!/bin/bash
# Latency test: installs the driver, then tries preparing playback 8, 5 and
# 3 ms ahead. For each, you play music while the Mac is busy; the helper's own
# numbers and your ears decide whether it kept up. Keeps the lowest setting
# that passed. Everything goes into latency-test-log.txt.
cd "$(dirname "$0")"
OUT=latency-test-log.txt
LOG=/Library/Logs/mbox2d.log
{
echo "### Mbox 2 latency test  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), processor $(uname -m)"
echo
} > "$OUT"

listed() { system_profiler SPAudioDataType 2>/dev/null | grep -q "^ *Mbox 2:"; }
wait_listed() {
    local t0=$(date +%s)
    while [ $(( $(date +%s) - t0 )) -lt 45 ]; do listed && return 0; sleep 2; done
    return 1
}

echo ">>> Quit Focusrite Control. Plug in the Mbox 2 and headphones (volume LOW)."
read -r -p ">>> Press Return to build and install... "
MBOX2_AHEAD=8 bash install.sh 2>&1 | tee -a "$OUT"

BEST=""
for N in 8 5 3; do
    echo
    echo "================ Playback prepared $N ms ahead ================" | tee -a "$OUT"
    MARK=$(sudo wc -l < "$LOG")
    if [ "$N" != 8 ]; then bash set-latency.sh "$N" 2>&1 | tee -a "$OUT"; fi
    echo ">>> Waiting for Mbox 2..."
    if ! wait_listed; then echo "  Mbox 2 did not appear; stopping here" | tee -a "$OUT"; break; fi
    echo ">>> Make sure Mbox 2 is the output in Sound settings, play music, and while it"
    echo ">>> plays keep the Mac busy for a minute: scroll a heavy web page, open a few"
    echo ">>> apps, play a video. Listen for clicks or dropouts."
    T0=$(date +%s)
    read -r -p ">>> Press Return after about a minute... "
    LEFT=$(( 70 - ($(date +%s) - T0) ))
    if [ $LEFT -gt 0 ]; then echo ">>> (collecting numbers for $LEFT more seconds)"; sleep $LEFT; fi
    read -r -p ">>> Any clicks or dropouts? (none / a few / many): " HEARD
    # status lines from this round, skipping the first (it includes start-up)
    LINES=$(sudo tail -n +$((MARK + 1)) "$LOG" | grep " Hz, out " | tail -n +2)
    echo "$LINES" | sed 's/^/  /' >> "$OUT"
    BAD=$(echo "$LINES" | grep -cE "errors [1-9]|resyncs [1-9]|late [1-9]|lost USB frames [1-9]")
    CLOSEST=$(echo "$LINES" | sed -n 's/.*closest \(-\{0,1\}[0-9]*\) ms.*/\1/p' | sort -n | head -1)
    echo "RESULT $N ms: you heard: $HEARD; status lines with problems: $BAD of $(echo "$LINES" | grep -c .); closest call: ${CLOSEST:-?} ms" | tee -a "$OUT"
    if [ "$BAD" = 0 ] && [ -n "$LINES" ] && echo "$HEARD" | grep -qi "^none"; then
        BEST=$N
    else
        break
    fi
done

echo
if [ -z "$BEST" ]; then BEST=8; fi
echo "Keeping playback prepared $BEST ms ahead." | tee -a "$OUT"
CUR=$(/usr/libexec/PlistBuddy -c "Print :ProgramArguments:2" /Library/LaunchDaemons/org.mbox2driver.helper.plist 2>/dev/null)
if [ "$CUR" != "$BEST" ]; then bash set-latency.sh "$BEST" 2>&1 | tee -a "$OUT"; fi

{
echo; echo "########## Helper log (last 40 lines)"
sudo tail -n 40 "$LOG"
} >> "$OUT" 2>&1

echo
echo "Done. Send back: $(pwd)/$OUT"
echo "To change it later: bash set-latency.sh MS   (2-24)"
