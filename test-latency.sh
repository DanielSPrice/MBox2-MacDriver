#!/bin/bash
# Latency test: installs the driver, then plays through four settings: 24 ms
# (the old, safe delay, for comparison), then 8, 5 and 3 ms. For each, you
# play music while the Mac is busy and say whether you heard clicks. The
# helper's numbers and macOS's own overload reports are collected too, so
# clicks caused by the driver can be told apart from ones caused by the app
# or the Mac being busy. Keeps the lowest setting that did as well as 24 ms.
# Everything goes into latency-test-log.txt.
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
echo
echo ">>> For each round you'll play music and keep the Mac busy for a minute."
echo ">>> Please play the music from the Music app (or a file in QuickTime Player),"
echo ">>> NOT from the web browser, and do the busy work in the browser: scroll a"
echo ">>> heavy page, play a video with its sound muted, open a few apps. That way"
echo ">>> a browser that can't keep up won't be mistaken for the driver."
read -r -p ">>> Press Return to build and install... "
MBOX2_AHEAD=24 bash install.sh 2>&1 | tee -a "$OUT"

REF_CLEAN=""   # did 24 ms sound clean?
BEST=""
FAILED=""
for N in 24 8 5 3; do
    echo
    echo "================ Playback prepared $N ms ahead ================" | tee -a "$OUT"
    MARK=$(sudo wc -l < "$LOG")
    if [ "$N" != 24 ]; then bash set-latency.sh "$N" 2>&1 | tee -a "$OUT"; fi
    echo ">>> Waiting for Mbox 2..."
    if ! wait_listed; then echo "  Mbox 2 did not appear; stopping here" | tee -a "$OUT"; break; fi
    sleep 2
    echo ">>> Make sure Mbox 2 is the output in Sound settings and the music is playing"
    echo ">>> (start it again if it stopped). Keep the Mac busy for about a minute."
    START=$(date '+%Y-%m-%d %H:%M:%S')
    T0=$(date +%s)
    read -r -p ">>> Press Return after about a minute... "
    LEFT=$(( 70 - ($(date +%s) - T0) ))
    if [ $LEFT -gt 0 ]; then echo ">>> (collecting numbers for $LEFT more seconds; keep listening)"; sleep $LEFT; fi
    read -r -p ">>> Any clicks or dropouts? (none / a few / many): " HEARD

    # the helper's status lines from this round, skipping the first (start-up)
    LINES=$(sudo tail -n +$((MARK + 1)) "$LOG" | grep " Hz, out " | tail -n +2)
    echo "$LINES" | sed 's/^/  /' >> "$OUT"
    BAD=$(echo "$LINES" | grep -cE "errors [1-9]|resyncs [1-9]|late [1-9]|missing [1-9]|lost USB frames [1-9]|failed playback frames [1-9]")
    CLOSEST=$(echo "$LINES" | sed -n 's/.*closest \(-\{0,1\}[0-9]*\) ms.*/\1/p' | sort -n | head -1)

    # macOS's own reports of an app or the audio system missing its deadline
    OVER=$(log show --start "$START" --style compact \
        --predicate 'process == "coreaudiod" AND eventMessage CONTAINS[c] "overload"' 2>/dev/null)
    NOVER=$(echo "$OVER" | grep -c "overload")
    APPS=$(echo "$OVER" | grep -o 'HostApplicationDisplayID": Optional([^)]*)' | sed 's/.*Optional(//; s/)//' | sort | uniq -c | tr '\n' ' ')
    echo "$OVER" | grep "overload" | head -n 5 | cut -c1-400 | sed 's/^/  overload: /' >> "$OUT"

    echo "RESULT $N ms: you heard: $HEARD; helper lines with problems: $BAD of $(echo "$LINES" | grep -c .); closest call: ${CLOSEST:-?} ms; macOS overload reports: $NOVER ${APPS:+(from: $APPS)}" | tee -a "$OUT"

    CLEAN=no; echo "$HEARD" | grep -qi "^none" && CLEAN=yes
    if [ "$N" = 24 ]; then
        REF_CLEAN=$CLEAN
        [ "$BAD" = 0 ] && BEST=24
    elif [ -z "$FAILED" ] && [ "$BAD" = 0 ] && { [ "$CLEAN" = yes ] || [ "$REF_CLEAN" = no ]; }; then
        BEST=$N
    else
        FAILED=1   # keep the lowest setting before the first one that did worse
    fi
done

echo
if [ -z "$BEST" ]; then BEST=8; fi
echo "Keeping playback prepared $BEST ms ahead." | tee -a "$OUT"
CUR=$(/usr/libexec/PlistBuddy -c "Print :ProgramArguments:2" /Library/LaunchDaemons/org.mbox2driver.helper.plist 2>/dev/null)
if [ "$CUR" != "$BEST" ]; then bash set-latency.sh "$BEST" 2>&1 | tee -a "$OUT"; fi

{
echo; echo "########## Helper log (last 30 lines)"
sudo tail -n 30 "$LOG"
} >> "$OUT" 2>&1

echo
echo "Done. Send back: $(pwd)/$OUT"
echo "To change it later: bash set-latency.sh MS   (2-24)"
