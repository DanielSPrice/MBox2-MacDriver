# Build the Mbox 2 background helper. Needs Xcode Command Line Tools.
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter

mbox2d: mbox2d.c
	clang $(CFLAGS) -o $@ $< -framework IOKit -framework CoreFoundation

clean:
	rm -f mbox2d
