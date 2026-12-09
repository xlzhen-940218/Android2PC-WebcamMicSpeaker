# CMIOVirtualCam — CoreMediaIO DAL virtual camera (Android2PC)

Minimal, buildable DAL plug-in that publishes `Android2PC Virtual Camera` to
AVFoundation / QuickTime / Zoom / OBS, fed from the host shared memory segment.
Builds with plain clang (no Xcode project), universal arm64 + x86_64, ad-hoc signed.

See **FINDINGS.md** for the macOS 27 verdict/gates; this file is just usage.

## Build

```sh
make                # build/CMIOVirtualCam.plugin, signed + verified
make load-check     # CFPlugIn ABI test (works without the system override)
make test-shm       # live /tmp/lwmmic/camera.shm frame test + black-frame fallback
make verify         # cmio_probe with CMIO_DAL_Extra_PlugIn_Directory=$PWD/build
```

## Install (requires admin, not done by this repo)

```sh
sudo mkdir -p /Library/CoreMediaIO/Plug-Ins/DAL
sudo cp -R build/CMIOVirtualCam.plugin /Library/CoreMediaIO/Plug-Ins/DAL/
sudo chown -R root:wheel /Library/CoreMediaIO/Plug-Ins/DAL/CMIOVirtualCam.plugin
sudo killall cameracaptured
```

Then, once, in Recovery > Utilities > Terminal: `system-override
legacy-camera-plugins-without-sw-camera-indication=on` and reboot (Apple 108387).

## Frame source

`src/FrameSource.mm` maps `/tmp/lwmmic/camera.shm` read-only (header 4096 bytes,
magic `0x4C574D43`, version 1; data at 4096 + slot*1920*1080*4; slot metadata at
64/96/128). It emits a buffer only when `latest_seq` changes, otherwise the stream
skips that tick; opaque black frames are produced when the host is absent.
Only `-copyFrameIntoPixelBuffer:frameIndex:` needs replacing if the transport changes.

## Layout

```
src/PlugInMain.mm        CFPlugIn entry point (PlugInMain), checks kCMIOHardwarePlugInTypeID
src/PlugInInterface.mm   CMIOHardwarePlugInInterface vtable; creates+publishes device/stream
src/Device.mm            CMIODevice property table (UID, model, transport, streams)
src/Stream.mm            CMSimpleQueue + CMIOStreamClock + 30 fps BGRA sample buffers
src/FrameSource.mm       /tmp/lwmmic/camera.shm reader (BGRA, seq gating, black fallback)
Info.plist               CFPlugInFactories/Types (30010C1C-93BF-11D8-8B5B-000A95AF9C6A)
tests/shm_test.mm        frame-path tests
tools/                   cmio_probe (device lister) + cfplugin_harness (ABI loader)
```

Derived from elisescu/johnboiles `coremediaio-dal-minimal-example` (MIT); see LICENSE.
The upstream source headers say GPLv2 while its LICENSE file is MIT — treat as MIT here.
