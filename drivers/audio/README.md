# AndroidPhoneAudio.driver

Minimal AudioServerPlugIn (HAL plug-in) that publishes two virtual CoreAudio devices
backed by POSIX shared memory:

| device | direction | ring | facts |
|---|---|---|---|
| `Android Phone Microphone` (object 3, stream 4) | input | `/lwmmic.mic` (host writes, plug-in reads) | 48 kHz, 2 ch, float32 interleaved |
| `Android Phone Speaker` (object 5, stream 6) | output | `/lwmmic.speaker` (plug-in writes, host reads) | 48 kHz, 2 ch, float32 interleaved |

Ring: 8192 frames (170.7 ms), header 64 B, indices at 64…127, samples at 128,
total 65 664 B. Details, layout and the Python `ctypes` attach snippet:
[`../../research/hal/FINDINGS.md`](../../research/hal/FINDINGS.md).

## Build, verify, test (no admin)

```bash
make          # -> build/AndroidPhoneAudio.driver, ad-hoc signed
make verify   # plutil, codesign --verify, lipo, exports
make test     # 139-check in-process harness (dlopen + vtable + real shm IO)
```

## Install (admin)

```bash
sudo cp -R build/AndroidPhoneAudio.driver /Library/Audio/Plug-Ins/HAL/
sudo killall coreaudiod
```

## Verify

```bash
system_profiler SPAudioDataType | grep -A6 -i "Android Phone"
ffmpeg -f avfoundation -list_devices true -i ""
build/ringtool info          # rings, indices, xrun counters
```

## Notes

* The plug-in **creates** `/lwmmic.mic` and `/lwmmic.speaker` (mode 0666) if they are
  missing; the Python host must only `shm_open(name, O_RDWR, 0)`. Creating POSIX shm
  from Python via ctypes yields a mode-0 object that nothing else can open — see
  FINDINGS.md §5.1.
* Uninstall: `sudo rm -rf /Library/Audio/Plug-Ins/HAL/AndroidPhoneAudio.driver && sudo killall coreaudiod`.
* Source of record for the research, evidence and pitfalls: `research/hal/`.
