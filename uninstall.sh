#!/bin/bash
# Removes the Mbox 2 driver (installed by the package or by install.sh) and
# gives the Mbox 2 back to macOS. A copy is installed at
#   /Library/Application Support/Mbox2Driver/uninstall.sh
LABEL=org.mbox2driver.helper
if [ "$(id -u)" != 0 ]; then
    echo "Type your Mac login password if asked (nothing shows while you type)."
    exec sudo /bin/bash "$0" "$@"
fi
launchctl bootout system "/Library/LaunchDaemons/$LABEL.plist" 2>/dev/null
pkill -x mbox2d 2>/dev/null
rm -f "/Library/LaunchDaemons/$LABEL.plist"
rm -rf /Library/Audio/Plug-Ins/HAL/Mbox2Driver.driver
rm -rf "/Library/Application Support/Mbox2Driver"
pkgutil --forget org.mbox2driver.pkg >/dev/null 2>&1
killall coreaudiod 2>/dev/null
echo "Removed. (The helper's log, /Library/Logs/mbox2d.log, was left for reference.)"
