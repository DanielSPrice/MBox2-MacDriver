# Builds mbox2d, the background helper (Apple Silicon + Intel).
# Needs the Xcode Command Line Tools:  xcode-select --install
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
ARCHS = -arch arm64 -arch x86_64

mbox2d: mbox2d.c ../common/mbox2_shared.h
	clang $(CFLAGS) $(ARCHS) -mmacosx-version-min=12.0 -o $@ mbox2d.c -framework IOKit -framework CoreFoundation
	codesign --force --sign - $@

clean:
	rm -f mbox2d
