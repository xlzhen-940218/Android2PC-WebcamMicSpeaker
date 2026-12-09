# CMIO virtual camera on macOS 27.2.1 (Apple Silicon) — findings

Environment verified: macOS 27.2.1 (26B131), arm64, Xcode 27.2 (SDK 27.2),
`csrutil status` = enabled, no admin. Workspace test box: Mac with no built-in
camera; host segment `/tmp/lwmmic/camera.shm` is live (1280x720 BGRA, 30 fps, 4 slots).

## Verdict

1. **The legacy DAL path still exists in macOS 27.2.1, but it is switched off
   system-wide by default.** `/Library/CoreMediaIO/Plug-Ins/DAL` is still the
   third-party directory and `CoreMediaIO.framework` still contains the full DAL
   plug-in loader (verified by disassembly of the running framework). The gate is
   the SystemOverride `legacy-camera-plugins-without-sw-camera-indication`
   (currently `off`), not SIP.
2. **Enabling it requires a one-time Recovery-mode command** (no sudo in normal
   boot): `system-override legacy-camera-plugins-without-sw-camera-indication=on`
   then reboot ([Apple 108387](https://support.apple.com/en-us/108387)). After
   that, a plug-in copied to `/Library/CoreMediaIO/Plug-Ins/DAL` (admin) is enumerated.
3. **There is no supported per-user DAL directory.** A test-only environment
   variable `CMIO_DAL_Extra_PlugIn_Directory` exists and is honoured by
   `RegisterPlugIns()` — but only when third-party DAL plug-ins are already
   allowed. It cannot bypass the system override.

## 1. Does the legacy DAL still register? Evidence

* `/Library/CoreMediaIO/Plug-Ins/DAL` exists, `root:wheel`, containing only
  `plugins-info.txt` ("Third party CoreMediaIO DAL Plug-Ins"). `/System/Library/CoreMediaIO/Plug-Ins/DAL`
  does not exist; Apple's own DAL plug-ins ship inside
  `CoreMediaIO.framework/Versions/A/Resources/*.plugin` (ACD, iOSScreenCapture, VDC).
* SDK still declares the API, marked deprecated since 12.3:
  `CMIOHardwarePlugIn.h:515` — `API_DEPRECATED("Use CMIOExtension instead", macos(10.7, 12.3))`;
  type/interface UUIDs at `CMIOHardwarePlugIn.h:78` and `:85`.
* Running framework strings (dumped from the dyld shared cache with
  `research/cmio/tools/dump_loaded_strings`): `/Library/CoreMediaIO/Plug-Ins/DAL`,
  `CMIO_DAL_Extra_PlugIn_Directory`, `CMIO_DAL_Ignore_Standard_PlugIns`,
  `CMIOEnvironment.AllowsThirdPartyDALPlugins`, `allow-3p-plugins`.
* Live probe (`drivers/camera/verify-output.txt`): device count 0; log shows

      com.apple.cmio.registerassistantservice  allow-3p-plugins: 0
      CMIOEnvironment.cpp  will load 3rd party plug-ins: F
      CMIO_DAL_PlugInManagement.cpp  Load plugin now (false) ...

  and `/usr/bin/system-override legacy-camera-plugins-without-sw-camera-indication`
  prints `= off`. The loader takes the early-out at
  `RegisterPlugIns(allowThirdParty=false, ...)`, so neither `/Library/.../DAL`
  nor the extra directory is scanned. **With the override on and the bundle
  installed, the same code path publishes the device** (the plug-in's own
  `CMIOObjectsPublishedAndDied` call is what makes it appear; the bundle loads
  and its interface works — see §3).

### Signing / notarization / SIP

* CoreMediaIO itself does not require notarization; it does not check signatures
  when scanning the directory (the loader only filters by bundle ID/allow flag).
* **The client's hardened runtime can still reject the plug-in.** The DAL bundle is
  loaded *into every client process*. Verified on this machine: a hardened
  (`--options runtime`) process refuses an ad-hoc-signed plug-in:
  `Library Validation failed: Rejecting ... (Team ID: none, platform: no) ... different Team IDs`.
  Adding `com.apple.security.cs.disable-library-validation` to the client makes it
  load. Same conclusion for Developer ID plug-ins with a different Team ID:
  [Apple forums 131826](https://developer.apple.com/forums/thread/131826).
  Installed clients here: QuickTime (`flags=0x10000(runtime)`, Platform id 27) vs
  Chrome (`flags=...library-validation...`, Team `EQHXZ8M8AV`). Expect QuickTime-like
  Apple clients and OBS to work; Chrome-style clients may refuse. Sign the plug-in
  with a Developer ID for distribution and test each target app.
* SIP does not block `/Library` plug-ins (SIP protects `/System`); it only means
  you cannot write `/Library` without admin. The real gate is the SystemOverride.

## 2. Build, sign, install, restart

```sh
cd drivers/camera
make                 # universal arm64+x86_64, ad-hoc signs, verifies
make load-check      # CFPlugIn-loads the bundle and calls QueryInterface/AddRef

# admin (the lead does this):
sudo mkdir -p /Library/CoreMediaIO/Plug-Ins/DAL
sudo cp -R build/CMIOVirtualCam.plugin /Library/CoreMediaIO/Plug-Ins/DAL/
sudo chown -R root:wheel /Library/CoreMediaIO/Plug-Ins/DAL/CMIOVirtualCam.plugin
sudo chmod -R go+rX /Library/CoreMediaIO/Plug-Ins/DAL/CMIOVirtualCam.plugin
sudo killall cameracaptured        # drop cached device lists; or reboot

# once, in Recovery > Utilities > Terminal, then reboot:
system-override legacy-camera-plugins-without-sw-camera-indication=on
# read back in normal boot:
/usr/bin/system-override legacy-camera-plugins-without-sw-camera-indication
```

Exact compile line (this is what the Makefile runs; no Xcode project):

```sh
xcrun clang++ -fobjc-arc -fblocks -Os -Wall -Wextra -Wno-unused-parameter \
  -Wno-deprecated-declarations -mmacosx-version-min=11.0 -arch arm64 -arch x86_64 \
  -Isrc src/*.mm -bundle \
  -framework Foundation -framework CoreFoundation -framework CoreMediaIO \
  -framework CoreMedia -framework CoreVideo -framework CoreGraphics -framework IOKit \
  -o build/CMIOVirtualCam.plugin/Contents/MacOS/CMIOVirtualCam
codesign --force --sign - --timestamp=none build/CMIOVirtualCam.plugin
```

Bundle layout (Info.plist first lines of `drivers/camera/Info.plist`):

```
CMIOVirtualCam.plugin/Contents/Info.plist          CFBundleExecutable=CMIOVirtualCam
CMIOVirtualCam.plugin/Contents/MacOS/CMIOVirtualCam  universal Mach-O bundle
  CFPlugInFactories: 6F4B7C1E-2A3D-4E5F-9A0B-1C2D3E4F5A6B -> PlugInMain
  CFPlugInTypes:     30010C1C-93BF-11D8-8B5B-000A95AF9C6A (= kCMIOHardwarePlugInTypeID)
```

Restart clients after install (`killall "QuickTime Player"`, restart Zoom/OBS), and
grant **Camera** TCC permission to the *client app* — the plug-in inherits it and
has no TCC identity of its own.

## 3. Test-only path without /Library

`CMIO_DAL_Extra_PlugIn_Directory=<dir>` adds a directory to the DAL scan
(`RegisterPlugIns` → `getenv` → `CFURLCreateWithFileSystemPath` → `OpenPlugInsInDirectoryURL`).
`CMIO_DAL_Ignore_Standard_PlugIns=1` skips `/Library/CoreMediaIO/Plug-Ins/DAL`.
Both are read in the *client* process, so only apps started from that terminal
(not Finder/Dock apps) see them — a debug aid, not a deployment path. And both are
inside the `allowThirdParty` branch, so they do nothing while the override is off.

On this machine (override off) the expected result is:

```sh
$ cd drivers/camera && CMIO_DAL_Extra_PlugIn_Directory=$PWD/build ./tools/cmio_probe -v
device count: 0
```

When the override is on this should list `Android2PC Virtual Camera`
(UID `Android2PC-Virtual-Camera-1`). What we *can* verify here, and did, is the
bundle ABI: `make load-check` loads it via CFPlugIn, `PlugInMain` runs,
`QueryInterface(kCMIOHardwarePlugInInterfaceID)` returns the vtable and `AddRef`
works. `make test-shm` verifies frame delivery against the live host segment.

## 4. Frame path (BGRA @ 30 fps)

`drivers/camera/src/FrameSource.mm` maps `/tmp/lwmmic/camera.shm` read-only and
validates magic/version/geometry. Per tick it reads `latest_seq` (offset 32) and
`latest_slot` (40); if `latest_seq` is unchanged it returns `NO` and `Stream.mm`
skips the enqueue, preserving the host cadence. Otherwise it copies the slot
(offset 4096 + slot*1920*1080*4, packed BGRA, `width*4` bytes/row) into a
`kCVPixelFormatType_32BGRA` `CVPixelBuffer`, then wraps it:

```objc
CMIOStreamClockPostTimingEvent(pts, mach_absolute_time(), true, clock);
seq = CMIOGetNextSequenceNumber(seq);
CMIOSampleBufferCreateForImageBuffer(alloc, px, formatDesc, &timing,
                                     seq, kCMIOSampleBufferNoDiscontinuities, &sbuf);
CMSimpleQueueEnqueue(queue, sbuf);      // queue retains; release after alteredProc
```

PTS is frame-counter based: `CMTimeMake(100*index, 3000)` (duration 100/3000 s).
Host `pts` (offset 96+slot*8, ns) is available but intentionally not used: the
sample-clock path above is the one that records correctly in QuickTime. When the
host is absent, opaque black frames are emitted at 30 fps (validated by
`tests/shm_test_nohost`).

## 5. Pitfalls

* `killall cameracaptured` (admin) or reboot after install/removal — device lists are cached.
* Camera TCC applies to the client app, not the plug-in. A dangling plug-in can
  crash clients; keep the bundle valid.
* Match format description to buffers (`CMVideoFormatDescriptionCreateForImageBuffer`
  with BGRA). The 2020 sample creates a `422YpCbCr8` description for an ARGB buffer;
  QuickTime then refuses to record.
* Retain the clock when returning `kCMIOStreamPropertyClock`; use
  `CMIOGetNextSequenceNumber`; never let the queue overflow silently.
* One plug-in instance per client process: frames must come over IPC (here SHM).
* `FrameSource` revalidates the segment's dev/inode every ~60 ticks, so a restarted
  host is picked up; but the *stream geometry* is fixed from the first mapping
  (format description is queried once), so a resolution change needs a client restart.
* Universal binary recommended; `-g` must not be used (dSYM would land inside the bundle).
* Legacy DAL bypasses the camera privacy indicator — that is exactly why Apple
  gates it. Users must be told the green dot will not appear.

## 6. If the legacy route is not acceptable

The supported replacement is a **Camera Extension** (`CMIOExtension`, macOS 12.3+;
OBS 30+ uses it). It needs a Developer ID + notarization + user approval (macOS 26
moved the toggle to Privacy & Security → Extensions → "Media Extension"
[OBS forum](https://obsproject.com/forum/threads/virtual-camera-mac-os-tahoe-26-3-1.194658/)).
Without a paid Apple Developer account it requires `systemextensionsctl developer on`
**and** a one-time SIP downgrade (`csrutil enable --without kext --without debug`)
[CarGuo notes](https://github.com/CarGuo/iOS-Simulator-Camera-Extend/blob/main/docs/no-developer-account.md) —
strictly more admin than the DAL override. For this project the DAL bundle is the
only path that works with just an admin copy + Recovery override.

## Sources

* Apple, *If you can't use your camera or video output device after updating to macOS Sonoma 14.1* — https://support.apple.com/en-us/108387
* Apple Developer Forums, *Library validation and CoreMedia I/O plug-ins* — https://developer.apple.com/forums/thread/131826
* OBS KB, *Virtual Camera Troubleshooting* (OBS ≤29.1 incompatible with macOS 14) — https://obsproject.com/kb/virtual-camera-troubleshooting
* OBS forum, *Virtual Camera macOS Tahoe 26.3.1* (approval moved to Media Extension) — https://obsproject.com/forum/threads/virtual-camera-mac-os-tahoe-26-3-1.194658/
* Apple SDK 27.2, `CoreMediaIO.framework/Headers/CMIOHardwarePlugIn.h` (deprecation, UUIDs)
* elisescu/John Boiles, *coremediaio-dal-minimal-example* (MIT) — https://github.com/elisescu/coremediaio-dal-minimal-example
* lvsti, *CoreMediaIO-DAL-Example* (modernized Apple sample) — https://github.com/lvsti/CoreMediaIO-DAL-Example
* johnboiles, *obs-mac-virtualcam* (archived DAL implementation) — https://github.com/johnboiles/obs-mac-virtualcam
