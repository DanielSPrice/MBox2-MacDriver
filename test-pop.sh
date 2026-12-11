#!/bin/bash
# Pop test: installs the driver, then goes through the moments a pop could
# happen and asks what you heard at each. Everything goes into
# pop-test-log.txt.
cd "$(dirname "$0")"
OUT=pop-test-log.txt
LOG=/Library/Logs/mbox2d.log
PLIST=/Library/LaunchDaemons/org.mbox2driver.helper.plist
{
echo "### Mbox 2 pop test  $(date)"
echo "### macOS $(sw_vers -productVersion) ($(sw_vers -buildVersion)), processor $(uname -m)"
echo
} > "$OUT"

listed() { system_profiler SPAudioDataType 2>/dev/null | grep -q "^ *Mbox 2:"; }
wait_listed() {
    local t0=$(date +%s)
    while [ $(( $(date +%s) - t0 )) -lt 45 ]; do listed && return 0; sleep 2; done
    return 1
}
ask() { # ask "TEST NAME" "question"
    local a
    read -r -p ">>> $2 (none / soft / loud): " a
    echo "$1: $a" | tee -a "$OUT" >/dev/null
}

echo ">>> Quit Focusrite Control. Plug in the Mbox 2 and headphones, volume at a"
echo ">>> normal listening level (pops are easier to hear, but not too loud)."
read -r -p ">>> Press Return to build and install... "
bash install.sh 2>&1 | tee -a "$OUT"
echo ">>> Waiting for Mbox 2..."
wait_listed || echo "  Mbox 2 did not appear" | tee -a "$OUT"

echo
echo ">>> TEST 1: the helper stops the Mbox 2 (as when the Mac shuts down)."
echo ">>> Nothing needs to be playing. Listen to the headphones."
read -r -p ">>> Press Return, then listen... "
sudo launchctl bootout system "$PLIST" 2>/dev/null
sleep 2
ask "TEST 1 (helper stops the Mbox 2)" "Pop when it stopped?"

echo
echo ">>> TEST 2: the helper starts the Mbox 2 again (as when you plug it in)."
read -r -p ">>> Press Return, then listen for about 10 seconds... "
sudo launchctl bootstrap system "$PLIST"
wait_listed || echo "  Mbox 2 did not come back" | tee -a "$OUT"
sleep 2
ask "TEST 2 (helper starts the Mbox 2)" "Pop while it started up?"

echo
echo ">>> TEST 3: in Sound settings pick Mbox 2 as the output. Play a song in the"
echo ">>> Music app, then PAUSE it in the middle of the song."
read -r -p ">>> Press Return when you've paused... "
ask "TEST 3 (pause in the middle of a song)" "Pop or click when it paused?"
echo ">>> Now press play again."
read -r -p ">>> Press Return when it's playing... "
ask "TEST 4 (resume playing)" "Pop or click when it started again?"

echo
echo ">>> TEST 5: while the song plays, switch the output in Sound settings to the"
echo ">>> Mac's speakers, then back to Mbox 2. (Turn the Mac's volume down first.)"
read -r -p ">>> Press Return when you're back on Mbox 2... "
ask "TEST 5 (switch output away and back while playing)" "Pop or click in the headphones when it switched away or back?"

echo
echo ">>> TEST 6: the helper stops while the song is PLAYING (as when the Mac"
echo ">>> sleeps). Leave the song playing."
read -r -p ">>> Press Return, then listen... "
sudo launchctl bootout system "$PLIST" 2>/dev/null
sleep 2
ask "TEST 6 (helper stops during playback)" "Pop when it stopped, beyond the music cutting out?"
sudo launchctl bootstrap system "$PLIST"
echo ">>> Starting it again..."
wait_listed || echo "  Mbox 2 did not come back" | tee -a "$OUT"

{
echo; echo "########## Helper log (last 40 lines)"
sudo tail -n 40 "$LOG"
} >> "$OUT" 2>&1

echo
echo "Done. Send back: $(pwd)/$OUT"
