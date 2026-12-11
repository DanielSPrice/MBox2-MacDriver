#!/bin/bash
# Step 2a test: runs the background helper in monitor mode and saves its
# output to mbox2d-log.txt. Press Ctrl-C to stop it.
cd "$(dirname "$0")"
rm -f mbox2d
make || exit 1
echo
echo ">>> Turn the Mbox 2's volume knob LOW. Your inputs will play through the outputs."
echo ">>> Type your Mac login password if asked (nothing shows while you type)."
echo ">>> Then: make sound into inputs 1-2 and listen for 1-2 minutes."
echo ">>>       Unplug the Mbox 2, wait 5 seconds, plug it back in, listen again."
echo ">>>       Press Ctrl-C to stop."
echo
sudo ./mbox2d --monitor 2>&1 | tee mbox2d-log.txt
echo
echo "Send back: $(pwd)/mbox2d-log.txt"
