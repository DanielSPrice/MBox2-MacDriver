#!/bin/bash
# Builds and installs the Mbox 2 driver:
#   - the background helper, as a LaunchDaemon that starts with the Mac
#   - the Core Audio driver, in /Library/Audio/Plug-Ins/HAL
# then restarts macOS's audio service so it loads the driver.
# Undo with uninstall.sh.
set -e
cd "$(dirname "$0")"

LABEL=org.mbox2driver.helper
PLIST=/Library/LaunchDaemons/$LABEL.plist
DEST="/Library/Application Support/Mbox2Driver"
HAL=/Library/Audio/Plug-Ins/HAL
LOG=/Library/Logs/mbox2d.log

# How many ms ahead the helper prepares playback (see set-latency.sh). Keep
# the current setting when reinstalling.
CUR=$(/usr/libexec/PlistBuddy -c "Print :ProgramArguments:2" "$PLIST" 2>/dev/null || true)
case "$CUR" in ''|*[!0-9]*) CUR=8 ;; esac
AHEAD=${MBOX2_AHEAD:-$CUR}

echo "== Building"
make -B -C daemon
make -B -C driver

echo
echo "== Installing (type your Mac login password if asked; nothing shows while you type)"
sudo -v

# stop a running copy, including a test copy started with --monitor
sudo launchctl bootout system "$PLIST" 2>/dev/null || true
sudo pkill -x mbox2d 2>/dev/null || true

sudo mkdir -p "$DEST"
sudo cp daemon/mbox2d "$DEST/mbox2d"
sudo cp uninstall.sh set-latency.sh "$DEST/"
sudo chown -R root:wheel "$DEST"
sudo chmod 755 "$DEST" "$DEST/mbox2d"

sudo tee "$PLIST" >/dev/null <<PLISTEOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>$LABEL</string>
	<key>ProgramArguments</key>
	<array>
		<string>$DEST/mbox2d</string>
		<string>--ahead</string>
		<string>$AHEAD</string>
	</array>
	<key>MachServices</key>
	<dict>
		<key>$LABEL</key>
		<true/>
	</dict>
	<key>RunAtLoad</key>
	<true/>
	<key>KeepAlive</key>
	<true/>
	<key>ProcessType</key>
	<string>Interactive</string>
	<key>StandardOutPath</key>
	<string>$LOG</string>
	<key>StandardErrorPath</key>
	<string>$LOG</string>
</dict>
</plist>
PLISTEOF
sudo chown root:wheel "$PLIST"
sudo chmod 644 "$PLIST"

sudo mkdir -p "$HAL"
sudo rm -rf "$HAL/Mbox2Driver.driver"
sudo cp -R driver/Mbox2Driver.driver "$HAL/"
sudo chown -R root:wheel "$HAL/Mbox2Driver.driver"

echo "== Starting the helper"
sudo launchctl bootstrap system "$PLIST"

echo "== Restarting macOS's audio service (sound stops for a moment)"
sudo killall coreaudiod 2>/dev/null || true
sleep 3

echo
echo "Installed (playback prepared $AHEAD ms ahead). The helper's log is $LOG"
echo "If the Mbox 2 is plugged in, \"Mbox 2\" should appear in Sound settings within about 10 seconds."
