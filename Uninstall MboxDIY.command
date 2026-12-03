#!/bin/bash
# Removes the Mbox 2 (DIY) driver. Double-click, then enter your password.
echo "Removing the Mbox 2 (DIY) driver..."
sudo launchctl bootout system /Library/LaunchDaemons/uk.co.hlsaudio.MboxDIY.helper.plist 2>/dev/null
sudo rm -f /Library/LaunchDaemons/uk.co.hlsaudio.MboxDIY.helper.plist
sudo rm -rf "/Library/Application Support/MboxDIY"
sudo rm -rf "/Library/Audio/Plug-Ins/HAL/MboxDIY.driver"
sudo pkgutil --forget uk.co.hlsaudio.MboxDIY >/dev/null 2>&1
sudo launchctl kickstart -k system/com.apple.audio.coreaudiod 2>/dev/null || sudo killall -9 coreaudiod
echo "Done. You can close this window."
