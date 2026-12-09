#!/usr/bin/env bash
set -euo pipefail
if [[ "$(id -u)" -ne 0 ]]; then
  echo "error: uninstall-drivers.sh must run as root" >&2
  exit 1
fi
rm -rf "/Library/CoreMediaIO/Plug-Ins/DAL/AndroidPhoneCamera.plugin"
rm -rf "/Library/Audio/Plug-Ins/HAL/AndroidPhoneAudio.driver"
killall coreaudiod 2>/dev/null || true
killall cameracaptured 2>/dev/null || true
killall com.apple.cmio.registerassistantservice 2>/dev/null || true
echo "removed AndroidPhoneCamera.plugin and AndroidPhoneAudio.driver"
