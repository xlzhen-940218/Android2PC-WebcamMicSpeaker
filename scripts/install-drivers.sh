#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/drivers/build"

if [[ "$(id -u)" -ne 0 ]]; then
  echo "error: install-drivers.sh must run as root (use sudo or the lwmmic setup prompt)" >&2
  exit 1
fi
if [[ ! -d "$BUILD/AndroidPhoneAudio.driver" ]]; then
  echo "error: $BUILD/AndroidPhoneAudio.driver not built; run scripts/build-drivers.sh first" >&2
  exit 1
fi

echo "==> installing CoreAudio HAL plug-in"
mkdir -p /Library/Audio/Plug-Ins/HAL
rm -rf "/Library/Audio/Plug-Ins/HAL/AndroidPhoneAudio.driver"
ditto "$BUILD/AndroidPhoneAudio.driver" \
  "/Library/Audio/Plug-Ins/HAL/AndroidPhoneAudio.driver"
chown -R root:wheel "/Library/Audio/Plug-Ins/HAL/AndroidPhoneAudio.driver"
chmod -R go-w "/Library/Audio/Plug-Ins/HAL/AndroidPhoneAudio.driver"

# The legacy CoreMediaIO DAL camera path still works on older macOS, but on
# macOS 15+ Apple disables third-party DAL plug-ins unless the system override
# is enabled from Recovery.  The default camera path is OBS's signed Camera
# Extension; set LWMMIC_INSTALL_DAL=1 if you have enabled the override.
if [[ "${LWMMIC_INSTALL_DAL:-0}" == "1" && -d "$BUILD/AndroidPhoneCamera.plugin" ]]; then
  echo "==> installing legacy CoreMediaIO camera plug-in"
  mkdir -p /Library/CoreMediaIO/Plug-Ins/DAL
  rm -rf "/Library/CoreMediaIO/Plug-Ins/DAL/AndroidPhoneCamera.plugin"
  ditto "$BUILD/AndroidPhoneCamera.plugin" \
    "/Library/CoreMediaIO/Plug-Ins/DAL/AndroidPhoneCamera.plugin"
  chown -R root:wheel "/Library/CoreMediaIO/Plug-Ins/DAL/AndroidPhoneCamera.plugin"
  chmod -R go-w "/Library/CoreMediaIO/Plug-Ins/DAL/AndroidPhoneCamera.plugin"
  killall cameracaptured 2>/dev/null || true
fi

echo "==> restarting coreaudiod"
killall coreaudiod 2>/dev/null || true
sleep 1

echo "==> installed:"
echo "    /Library/Audio/Plug-Ins/HAL/AndroidPhoneAudio.driver"
