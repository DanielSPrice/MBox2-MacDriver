# Builds Mbox2Driver.driver, the Core Audio driver bundle (Apple Silicon + Intel).
# Needs the Xcode Command Line Tools:  xcode-select --install
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
ARCHS = -arch arm64 -arch x86_64
BUNDLE = Mbox2Driver.driver
VERSION := $(shell cat ../VERSION 2>/dev/null || echo 0.0.0)

$(BUNDLE): Mbox2Driver.c ../common/mbox2_shared.h Info.plist ../VERSION
	rm -rf $(BUNDLE)
	mkdir -p $(BUNDLE)/Contents/MacOS
	cp Info.plist $(BUNDLE)/Contents/Info.plist
	plutil -replace CFBundleShortVersionString -string $(VERSION) $(BUNDLE)/Contents/Info.plist
	plutil -replace CFBundleVersion -string $(VERSION) $(BUNDLE)/Contents/Info.plist
	clang $(CFLAGS) $(ARCHS) -mmacosx-version-min=12.0 -bundle -fvisibility=hidden \
		-o $(BUNDLE)/Contents/MacOS/Mbox2Driver Mbox2Driver.c \
		-framework CoreFoundation -framework CoreAudio
	codesign --force --sign - $(BUNDLE)

clean:
	rm -rf $(BUNDLE)
