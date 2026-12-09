"""Setup orchestration and reconnect supervisor."""

from __future__ import annotations

import json
import logging
import shutil
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path

from . import config
from .adb import Adb, AdbError
from .audio_shm import AudioShm
from .bridge import Session, open_connection
from .camera_shm import CameraShm

log = logging.getLogger("lwmmic")


@dataclass
class Options:
    serial: str | None = None
    width: int = config.DEFAULT_WIDTH
    height: int = config.DEFAULT_HEIGHT
    fps: int = config.DEFAULT_FPS
    bitrate: int = config.DEFAULT_BITRATE
    camera: str = config.DEFAULT_CAMERA
    rotate: int = config.DEFAULT_ROTATE
    mirror: bool = False
    port: int = config.DEFAULT_PORT
    install_drivers: bool = False

    def hello(self) -> dict:
        return {
            "width": self.width,
            "height": self.height,
            "fps": self.fps,
            "bitrate": self.bitrate,
            "camera": self.camera,
            "rotate": self.rotate,
            "mic_rate": config.AUDIO_RATE,
            "mic_channels": 1,
            "speaker_rate": config.AUDIO_RATE,
            "speaker_channels": 2,
        }


class Supervisor:
    def __init__(self, options: Options):
        self.options = options
        self.adb = Adb(serial=options.serial, log=log.info)
        self.camera_shm = CameraShm()
        self.audio_shm = AudioShm()
        self._shm_ready = False

    # -- artifacts ---------------------------------------------------------
    def ensure_shm(self) -> None:
        if self._shm_ready:
            return
        self.camera_shm.create(self.options.width, self.options.height, self.options.fps)
        self.audio_shm.attach(force=True)
        self._shm_ready = True
        log.debug("shared memory ready in %s", config.SHM_DIR)

    def ensure_apk(self) -> tuple[Path, int | None]:
        expected = None
        if config.VERSION_FILE.exists():
            try:
                expected = int(config.VERSION_FILE.read_text().split()[0])
            except (ValueError, IndexError):
                expected = None
        if not config.APK_PATH.exists():
            log.info("APK not built yet, building it now ...")
            script = config.ROOT / "scripts" / "build-android.sh"
            if not script.exists():
                raise RuntimeError(f"missing build script {script}")
            result = subprocess.run(["bash", str(script)], capture_output=True, text=True)
            if result.returncode != 0 or not config.APK_PATH.exists():
                tail = "\n".join((result.stdout + result.stderr).splitlines()[-20:])
                raise RuntimeError(f"android build failed:\n{tail}")
        return config.APK_PATH, expected

    # -- device setup ------------------------------------------------------
    def setup_device(self, wait: float = 12.0, install_drivers: bool | None = None) -> None:
        self.ensure_shm()
        if install_drivers is None:
            install_drivers = self.options.install_drivers
        if install_drivers:
            from . import drivers
            drivers.ensure_installed(log)

        device = self.adb.select_device(wait=wait)
        if not self.adb.serial:
            self.adb.serial = device.serial
        log.info("USB device: %s", device.describe())

        apk, expected = self.ensure_apk()
        self.adb.ensure_app(apk, expected)
        self.adb.prepare()
        self.adb.forward(self.options.port)
        self.adb.start_app()

    def connect(self) -> tuple:
        return open_connection(self.options.port, self.options.hello(), log=log.info)

    # -- commands ----------------------------------------------------------
    def setup_once(self) -> None:
        self.setup_device()
        conn, ack = self.connect()
        log.info("setup OK: %s", json.dumps(ack, ensure_ascii=False))
        from . import drivers
        if drivers.installed():
            log.info("virtual devices: OBS Virtual Camera / Android Phone Microphone / "
                     "Android Phone Speaker")
        else:
            log.warning("macOS virtual drivers are not installed yet; run "
                        "`./bin/lwmmic setup` once (admin approval) for apps to see "
                        "the camera/microphone/speaker")
        conn.close()

    def run_forever(self) -> None:
        self.ensure_shm()
        from . import drivers
        from .camera_feeder import CameraFeeder
        if not drivers.installed():
            log.warning("virtual camera/audio drivers are not installed; run "
                        "`./bin/lwmmic setup` (one-time setup)")
        feeder = CameraFeeder(log)
        feeder.start()
        backoff = 1.0
        try:
            while True:
                try:
                    self.setup_device()
                    conn, ack = self.connect()
                    log.info("connected to %s", ack.get("camera", "camera"))
                    session = Session(conn, ack, self.options, self.camera_shm,
                                      self.audio_shm, log=log.info)
                    session.run()
                    log.warning("session ended; reconnecting")
                    backoff = 1.0
                except KeyboardInterrupt:
                    log.info("stopping")
                    break
                except SystemExit:
                    raise
                except (AdbError, RuntimeError, OSError) as exc:
                    log.error("%s", exc)
                    if log.isEnabledFor(logging.DEBUG):
                        try:
                            tail = self.adb.logcat_tail(80)
                            for line in tail.splitlines()[-20:]:
                                if "LWMMIC" in line:
                                    log.debug("device: %s", line)
                        except Exception:  # noqa: BLE001
                            pass
                    time.sleep(backoff)
                    backoff = min(8.0, backoff * 1.5)
                except Exception as exc:  # noqa: BLE001
                    log.exception("unexpected error: %s", exc)
                    time.sleep(backoff)
                    backoff = min(8.0, backoff * 1.5)
        finally:
            feeder.stop()
            try:
                self.adb.remove_forward(self.options.port)
            except Exception:  # noqa: BLE001
                pass

    def stop(self) -> None:
        try:
            self.adb.force_stop()
        except Exception:  # noqa: BLE001
            pass
        feeder.stop()
        try:
            self.adb.remove_forward(self.options.port)
        except Exception:  # noqa: BLE001
            pass

    def uninstall(self, remove_drivers: bool = False) -> None:
        self.stop()
        try:
            self.adb.uninstall()
        except Exception as exc:  # noqa: BLE001
            log.warning("uninstall: %s", exc)
        if remove_drivers:
            from . import drivers
            drivers.uninstall(log=log)


def doctor(options: Options) -> int:
    problems = 0

    def line(ok: bool, text: str, warn: bool = False) -> None:
        nonlocal problems
        mark = "OK  " if ok else ("WARN" if warn else "FAIL")
        if not ok and not warn:
            problems += 1
        print(f"[{mark}] {text}")

    import platform
    line(platform.system() == "Darwin", f"macOS host ({platform.platform()})")

    adb_bin = config.adb_path()
    line(bool(adb_bin), f"adb: {adb_bin or 'not found'}")
    ffmpeg = config.ffmpeg_path()
    line(bool(ffmpeg), f"ffmpeg: {ffmpeg or 'not found'}")

    if adb_bin:
        adb = Adb(serial=options.serial)
        try:
            device = adb.select_device(wait=0)
            line(device.usb, f"USB device: {device.describe()}")
            if not adb.serial:
                adb.serial = device.serial
            line(adb.app_installed(), "LWMMIC app installed")
            version = adb.app_version()
            line(version is not None, f"installed version: {version}")
            info = adb.shell(f"dumpsys package {config.PACKAGE}")
            for permission in ("android.permission.CAMERA",
                               "android.permission.RECORD_AUDIO"):
                granted = f"{permission}: granted=true" in info
                line(granted, f"{permission.split('.')[-1]} granted")
            code = adb.shell("getprop ro.build.version.sdk")
            line(bool(code), f"Android SDK {code}")
            out = adb.shell("service check media.camera")
            line("found" in out.lower() or "not found" not in out.lower(),
                 f"camera service: {out or 'unknown'}")
        except Exception as exc:  # noqa: BLE001
            line(False, f"device: {exc}")
    else:
        line(False, "device: skipped (no adb)")

    from . import camera_feeder, drivers
    status = drivers.status()
    enabled, waiting = camera_feeder.extension_state()
    line(status.audio_installed, f"audio HAL driver installed: {status.audio_installed}")
    line(enabled, "OBS Camera Extension enabled", warn=waiting)
    line(status.camera_visible, "virtual camera visible to AVFoundation",
         warn=not status.camera_visible)
    line(status.audio_visible, "virtual microphone/speaker visible to CoreAudio",
         warn=not status.audio_visible)
    line(config.FEEDER_PATH.exists(), f"camera feeder: {config.FEEDER_PATH}")

    line(config.APK_PATH.exists(), f"APK: {config.APK_PATH}")
    try:
        config.ensure_shm_dir()
        line(config.SHM_DIR.exists(), f"shared memory dir: {config.SHM_DIR}")
    except OSError as exc:
        line(False, f"shared memory dir: {exc}")
    return 1 if problems else 0
