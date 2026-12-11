#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
make all
TARGET="/Library/Audio/Plug-Ins/HAL/Mbox1.driver"
sudo mkdir -p /Library/Audio/Plug-Ins/HAL
sudo rm -rf "$TARGET"
sudo cp -R build/Mbox1.driver "$TARGET"
sudo chmod -R a+rX "$TARGET"
sudo xattr -dr com.apple.quarantine "$TARGET" 2>/dev/null || true
sudo codesign --force --sign - "$TARGET"
sudo killall coreaudiod || true
echo "Driver installato. In Configurazione MIDI Audio cerca Digidesign Mbox."
