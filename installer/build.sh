#!/bin/bash
# Builds the installer package, build/Mbox2Driver-VERSION.pkg, for Apple
# Silicon and Intel Macs. Run on a Mac with the Xcode Command Line Tools
# (xcode-select --install). The package itself installs on any Mac with
# macOS 12 or later; that Mac doesn't need the tools.
set -e
cd "$(dirname "$0")/.."
VERSION=$(cat VERSION)
OUT=build
STAGE=$OUT/stage
ROOT=$STAGE/root
SUPPORT="$ROOT/Library/Application Support/Mbox2Driver"
rm -rf "$STAGE"
mkdir -p "$SUPPORT" "$ROOT/Library/LaunchDaemons" "$ROOT/Library/Audio/Plug-Ins/HAL" "$STAGE/resources"

echo "== Building version $VERSION"
make -B -C daemon
make -B -C driver
clang -O2 -Wall -Wextra -arch arm64 -arch x86_64 -mmacosx-version-min=12.0 -o "$SUPPORT/mbox2rate" \
    tool/mbox2rate.c -framework CoreAudio -framework CoreFoundation
codesign --force --sign - "$SUPPORT/mbox2rate"

echo "== Staging"
cp daemon/mbox2d "$SUPPORT/mbox2d"
cp uninstall.sh set-latency.sh "$SUPPORT/"
chmod 755 "$SUPPORT"/*
cp installer/org.mbox2driver.helper.plist "$ROOT/Library/LaunchDaemons/"
chmod 644 "$ROOT/Library/LaunchDaemons/org.mbox2driver.helper.plist"
cp -R driver/Mbox2Driver.driver "$ROOT/Library/Audio/Plug-Ins/HAL/"
for f in installer/resources/*.html; do sed "s/@VERSION@/$VERSION/g" "$f" > "$STAGE/resources/$(basename "$f")"; done
sed "s/@VERSION@/$VERSION/g" installer/distribution.xml > "$STAGE/distribution.xml"

# Install the driver bundle exactly where it's staged: without this, macOS's
# installer may "relocate" it onto another copy with the same bundle ID
# (such as the one in driver/ in this folder).
pkgbuild --analyze --root "$ROOT" "$STAGE/components.plist" >/dev/null
N=$(/usr/libexec/PlistBuddy -c "Print" "$STAGE/components.plist" | grep -c "RootRelativeBundlePath")
for ((i = 0; i < N; i++)); do
    /usr/libexec/PlistBuddy -c "Set :$i:BundleIsRelocatable false" "$STAGE/components.plist"
done

echo "== Packaging"
pkgbuild --root "$ROOT" --component-plist "$STAGE/components.plist" --scripts installer/scripts \
    --identifier org.mbox2driver.pkg --version "$VERSION" --install-location / \
    --ownership recommended "$STAGE/component.pkg"
productbuild --distribution "$STAGE/distribution.xml" --resources "$STAGE/resources" \
    --package-path "$STAGE" "$OUT/Mbox2Driver-$VERSION.pkg"
rm -rf "$STAGE"
echo
echo "Built $(pwd)/$OUT/Mbox2Driver-$VERSION.pkg"
