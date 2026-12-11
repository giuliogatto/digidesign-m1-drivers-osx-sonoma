#!/bin/sh
set -eu
sudo rm -rf /Library/Audio/Plug-Ins/HAL/Mbox1.driver
rm -rf "${HOME}/Library/Audio/Plug-Ins/HAL/Mbox1.driver"
sudo killall coreaudiod || true
echo "Driver rimosso."
