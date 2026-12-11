# Build the Mbox 2 test tool for this Mac (Intel or Apple Silicon).
# Needs the Xcode Command Line Tools:  xcode-select --install
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter

all: mbox2tool mbox2rate

mbox2tool: mbox2tool.c
	clang $(CFLAGS) -o $@ $< -framework IOKit -framework CoreFoundation

mbox2rate: mbox2rate.c
	clang $(CFLAGS) -o $@ $< -framework CoreAudio -framework CoreFoundation

clean:
	rm -f mbox2tool mbox2rate
