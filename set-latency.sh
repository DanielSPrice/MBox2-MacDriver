#!/bin/bash
# Sets how many milliseconds ahead the helper prepares playback, then
# restarts it. Lower means less delay, but if the Mac is ever too busy to keep
# up you'll hear clicks. Default 8; 2 to 24.
#   bash set-latency.sh 5
set -e
N=$1
case "$N" in ''|*[!0-9]*) echo "usage: bash set-latency.sh MS   (2-24, default 8)"; exit 2 ;; esac
if [ "$N" -lt 2 ] || [ "$N" -gt 24 ]; then echo "choose 2 to 24"; exit 2; fi
PLIST=/Library/LaunchDaemons/org.mbox2driver.helper.plist
DEST="/Library/Application Support/Mbox2Driver"
[ -f "$PLIST" ] || { echo "The driver isn't installed (run install.sh)"; exit 1; }
sudo /usr/libexec/PlistBuddy -c "Delete :ProgramArguments" -c "Add :ProgramArguments array" \
    -c "Add :ProgramArguments:0 string $DEST/mbox2d" -c "Add :ProgramArguments:1 string --ahead" \
    -c "Add :ProgramArguments:2 string $N" "$PLIST" >/dev/null
sudo launchctl bootout system "$PLIST" 2>/dev/null || true
sleep 1
sudo launchctl bootstrap system "$PLIST"
echo "Playback now prepared $N ms ahead. \"Mbox 2\" comes back in about 10 seconds."
