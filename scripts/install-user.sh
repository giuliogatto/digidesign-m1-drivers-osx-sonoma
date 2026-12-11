#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
make all
TARGET="${HOME}/Library/Audio/Plug-Ins/HAL/Mbox1.driver"
mkdir -p "${HOME}/Library/Audio/Plug-Ins/HAL"
rm -rf "$TARGET"
cp -R build/Mbox1.driver "$TARGET"
chmod -R a+rX "$TARGET"
xattr -dr com.apple.quarantine "$TARGET" 2>/dev/null || true
codesign --force --sign - "$TARGET"
sudo killall coreaudiod || true
echo "Driver installato per questo utente. In Configurazione MIDI Audio cerca Digidesign Mbox."
