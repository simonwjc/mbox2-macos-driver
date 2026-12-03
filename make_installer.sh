#!/bin/bash
# Builds MboxDIY-1.0.pkg — a double-click macOS installer for the Mbox 2 driver.
# Run on a Mac with the Xcode Command Line Tools:   bash make_installer.sh
set -e
cd "$(dirname "$0")"
VERSION=$(/usr/libexec/PlistBuddy -c "Print CFBundleShortVersionString" Info.plist)
OUT="MboxDIY-$VERSION.pkg"
WORK=build/pkg

echo "== Building driver v$VERSION"
rm -rf build
mkdir -p "$WORK/root/Library/Audio/Plug-Ins/HAL/MboxDIY.driver/Contents/MacOS" "$WORK/scripts"
BUNDLE="$WORK/root/Library/Audio/Plug-Ins/HAL/MboxDIY.driver"
cp Info.plist "$BUNDLE/Contents/"

FLAGS="-O2 -Wall -bundle -mmacosx-version-min=10.13 -framework CoreAudio -framework CoreFoundation -framework IOKit"
# Universal (Intel + Apple Silicon) if this SDK can, otherwise Intel only
if clang $FLAGS -arch x86_64 -arch arm64 -o "$BUNDLE/Contents/MacOS/MboxDIY" MboxDIY.c 2>/dev/null; then
    echo "   built universal (Intel + Apple Silicon)"
else
    clang $FLAGS -o "$BUNDLE/Contents/MacOS/MboxDIY" MboxDIY.c
    echo "   built for this Mac's processor"
fi
codesign --force --deep --sign - "$BUNDLE"

# helper (frees the Mbox from usbaudiod on macOS 14+)
mkdir -p "$WORK/root/Library/Application Support/MboxDIY" "$WORK/root/Library/LaunchDaemons"
HFLAGS="-O2 -Wall -mmacosx-version-min=10.13 -framework IOKit -framework CoreFoundation"
clang $HFLAGS -arch x86_64 -arch arm64 -o "$WORK/root/Library/Application Support/MboxDIY/mboxdiy-helper" helper/mboxdiy-helper.c 2>/dev/null \
  || clang $HFLAGS -o "$WORK/root/Library/Application Support/MboxDIY/mboxdiy-helper" helper/mboxdiy-helper.c
codesign --force --sign - "$WORK/root/Library/Application Support/MboxDIY/mboxdiy-helper"
cp helper/uk.co.hlsaudio.MboxDIY.helper.plist "$WORK/root/Library/LaunchDaemons/"
chmod 644 "$WORK/root/Library/LaunchDaemons/uk.co.hlsaudio.MboxDIY.helper.plist"

cat > "$WORK/scripts/postinstall" <<'EOS'
#!/bin/bash
chown -R root:wheel "/Library/Audio/Plug-Ins/HAL/MboxDIY.driver" "/Library/Application Support/MboxDIY"
P=/Library/LaunchDaemons/uk.co.hlsaudio.MboxDIY.helper.plist
chown root:wheel "$P"; chmod 644 "$P"
launchctl bootout system "$P" 2>/dev/null
launchctl bootstrap system "$P"
launchctl kickstart -k system/com.apple.audio.coreaudiod 2>/dev/null || killall -9 coreaudiod 2>/dev/null
exit 0
EOS
chmod +x "$WORK/scripts/postinstall"

echo "== Packaging"
pkgbuild --root "$WORK/root" --install-location / --scripts "$WORK/scripts" \
         --identifier uk.co.hlsaudio.MboxDIY --version "$VERSION" \
         "$WORK/MboxDIY-component.pkg"

cat > "$WORK/distribution.xml" <<EOX
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="1">
    <title>Mbox 2 (DIY) Driver $VERSION</title>
    <welcome file="welcome.txt" mime-type="text/plain"/>
    <options customize="never" require-scripts="false" hostArchitectures="x86_64,arm64"/>
    <domains enable_localSystem="true"/>
    <choices-outline><line choice="default"/></choices-outline>
    <choice id="default" title="Mbox 2 (DIY) Driver"><pkg-ref id="uk.co.hlsaudio.MboxDIY"/></choice>
    <pkg-ref id="uk.co.hlsaudio.MboxDIY" version="$VERSION" onConclusion="none">MboxDIY-component.pkg</pkg-ref>
</installer-gui-script>
EOX
mkdir -p "$WORK/res"
cat > "$WORK/res/welcome.txt" <<'EOW'
Mbox 2 (DIY) Driver

A Core Audio driver for the Digidesign Mbox 2 and Mbox 2 Mini.

After installing, plug in the Mbox. It appears as "Mbox 2 (DIY)" with
2 inputs and 2 outputs at 48 kHz in System Preferences > Sound and in
any audio app.

To remove it later, run "Uninstall MboxDIY.command".
EOW

productbuild --distribution "$WORK/distribution.xml" --package-path "$WORK" \
             --resources "$WORK/res" "$OUT"

echo
echo "Done: $(pwd)/$OUT"
echo "Double-click it to install (first time: right-click > Open, because it is not notarised)."
