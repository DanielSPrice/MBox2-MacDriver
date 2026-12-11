#!/bin/bash
# Removes everything install.sh installed, and gives the Mbox 2 back to macOS.
cd "$(dirname "$0")"
LABEL=org.mbox2driver.helper
echo "Type your Mac login password if asked (nothing shows while you type)."
sudo -v || exit 1
sudo launchctl bootout system "/Library/LaunchDaemons/$LABEL.plist" 2>/dev/null
sudo rm -f "/Library/LaunchDaemons/$LABEL.plist"
sudo rm -rf "/Library/Application Support/Mbox2Driver"
sudo rm -rf /Library/Audio/Plug-Ins/HAL/Mbox2Driver.driver
sudo killall coreaudiod 2>/dev/null
echo "Removed. (The helper's log, /Library/Logs/mbox2d.log, was left for reference.)"
