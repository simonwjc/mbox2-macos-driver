#!/bin/bash
# Builds and installs the MboxDIY Core Audio driver.
#   ./install.sh            build + install + restart Core Audio
#   ./install.sh uninstall  remove it again
set -e
cd "$(dirname "$0")"
DEST="/Library/Audio/Plug-Ins/HAL/MboxDIY.driver"

HELPER_DIR="/Library/Application Support/MboxDIY"
HELPER_PLIST="/Library/LaunchDaemons/uk.co.hlsaudio.MboxDIY.helper.plist"

if [ "$1" = "uninstall" ]; then
    sudo launchctl bootout system "$HELPER_PLIST" 2>/dev/null || true
    sudo rm -f "$HELPER_PLIST"
    sudo rm -rf "$HELPER_DIR"
    sudo rm -rf "$DEST"
    sudo launchctl kickstart -k system/com.apple.audio.coreaudiod 2>/dev/null || sudo killall -9 coreaudiod
    echo "Removed. Core Audio restarted."
    exit 0
fi

echo "== Building"
rm -rf build
mkdir -p build/MboxDIY.driver/Contents/MacOS
cp Info.plist build/MboxDIY.driver/Contents/
clang -O2 -Wall -bundle -mmacosx-version-min=10.13 \
    -o build/MboxDIY.driver/Contents/MacOS/MboxDIY MboxDIY.c \
    -framework CoreAudio -framework CoreFoundation -framework IOKit
codesign --force --deep --sign - build/MboxDIY.driver
clang -O2 -Wall -mmacosx-version-min=10.13 -o build/mboxdiy-helper helper/mboxdiy-helper.c \
    -framework IOKit -framework CoreFoundation
codesign --force --sign - build/mboxdiy-helper

echo "== Installing (asks for your password)"
sudo mkdir -p /Library/Audio/Plug-Ins/HAL
sudo rm -rf "$DEST"
sudo cp -R build/MboxDIY.driver "$DEST"
sudo chown -R root:wheel "$DEST"
sudo mkdir -p "$HELPER_DIR"
sudo cp build/mboxdiy-helper "$HELPER_DIR/"
sudo cp helper/uk.co.hlsaudio.MboxDIY.helper.plist "$HELPER_PLIST"
sudo chown -R root:wheel "$HELPER_DIR" "$HELPER_PLIST"
sudo chmod 644 "$HELPER_PLIST"
sudo launchctl bootout system "$HELPER_PLIST" 2>/dev/null || true
sudo launchctl bootstrap system "$HELPER_PLIST"
sudo launchctl kickstart -k system/com.apple.audio.coreaudiod 2>/dev/null || sudo killall -9 coreaudiod

echo "== Done. Waiting for Core Audio to restart..."
sleep 6
echo "Driver log so far:"
log show --last 30s --predicate 'eventMessage CONTAINS "MboxDIY"' --style compact | tail -20
echo
echo "Now look for 'Mbox 2 (DIY)' in System Preferences > Sound > Input, or Renoise's audio device list."
