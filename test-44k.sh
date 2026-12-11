#!/bin/bash
# 44.1 kHz test: installs the driver, switches the Mbox 2 to 44.1 kHz, and
# checks playback and recording there, then switches back to 48 kHz.
# Everything goes into 44k-test-log.txt.
cd "$(dirname "$0")"
OUT=44k-test-log.txt
LOG=/Library/Logs/mbox2d.log
{
echo "### Mbox 2 44.1 kHz test  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), processor $(uname -m)"
echo
} > "$OUT"

listed() { system_profiler SPAudioDataType 2>/dev/null | grep -q "^ *Mbox 2:"; }
wait_listed() {
    local t0=$(date +%s)
    while [ $(( $(date +%s) - t0 )) -lt 45 ]; do listed && return 0; sleep 2; done
    return 1
}
status_lines() { # helper status lines since log line $1, skipping the first
    sudo tail -n +$(( $1 + 1 )) "$LOG" | grep -E " Hz, out |sample rate|switching|stopping" | sed 's/^/  /'
}

echo ">>> Quit Focusrite Control. Plug in the Mbox 2 and headphones (volume LOW)."
read -r -p ">>> Press Return to build and install... "
bash install.sh 2>&1 | tee -a "$OUT"
make -C tool mbox2rate 2>&1 | tail -n 1 | tee -a "$OUT"
echo ">>> Waiting for Mbox 2..."
wait_listed || { echo "  Mbox 2 did not appear" | tee -a "$OUT"; exit 1; }

echo
echo "== Switching to 44.1 kHz" | tee -a "$OUT"
MARK=$(sudo wc -l < "$LOG")
tool/mbox2rate 44100 2>&1 | tee -a "$OUT"
sleep 4
tool/mbox2rate 2>&1 | tee -a "$OUT"
listed && echo "  Mbox 2 still listed" | tee -a "$OUT" || echo "  Mbox 2 NOT listed" | tee -a "$OUT"

echo
echo ">>> TEST 1: pick Mbox 2 as the output in Sound settings, and play a song you"
echo ">>> know well in the Music app for about a minute. Listen for clicks, and"
echo ">>> whether it plays at the right speed and pitch."
T0=$(date +%s)
read -r -p ">>> Press Return after about a minute... "
LEFT=$(( 65 - ($(date +%s) - T0) ))
[ $LEFT -gt 0 ] && { echo ">>> (collecting numbers for $LEFT more seconds)"; sleep $LEFT; }
read -r -p ">>> How did it sound? (e.g. normal / clicks / too fast or slow / silent): " A1
echo "TEST 1 (music at 44.1 kHz): $A1" >> "$OUT"

echo
echo ">>> TEST 2: record about 10 seconds in QuickTime Player from Mbox 2 (File >"
echo ">>> New Audio Recording, pick Mbox 2 by the record button), then play it back."
read -r -p ">>> How did the recording sound? (normal / clicks / wrong speed / silent): " A2
echo "TEST 2 (recording at 44.1 kHz): $A2" >> "$OUT"
tool/mbox2rate 2>&1 | sed 's/^/  after recording: /' | tee -a "$OUT"
echo "  helper during 44.1 kHz:" >> "$OUT"
status_lines "$MARK" >> "$OUT"

echo
echo "== Switching back to 48 kHz" | tee -a "$OUT"
MARK=$(sudo wc -l < "$LOG")
tool/mbox2rate 48000 2>&1 | tee -a "$OUT"
sleep 4
echo ">>> TEST 3: play the song again for about 30 seconds."
T0=$(date +%s)
read -r -p ">>> Press Return after about 30 seconds... "
LEFT=$(( 35 - ($(date +%s) - T0) ))
[ $LEFT -gt 0 ] && sleep $LEFT
read -r -p ">>> How did it sound? (normal / clicks / wrong speed / silent): " A3
echo "TEST 3 (music back at 48 kHz): $A3" >> "$OUT"
echo "  helper during 48 kHz:" >> "$OUT"
status_lines "$MARK" >> "$OUT"

{
echo; echo "########## Driver messages (last 15 minutes)"
log show --last 15m --style compact --predicate 'subsystem == "org.mbox2driver"' 2>/dev/null | tail -n 30
echo; echo "########## Helper log (last 30 lines)"
sudo tail -n 30 "$LOG"
} >> "$OUT" 2>&1

echo
echo "Done. Send back: $(pwd)/$OUT"
echo "You can pick 44.1 or 48 kHz any time in Audio MIDI Setup (Format), or with tool/mbox2rate."
