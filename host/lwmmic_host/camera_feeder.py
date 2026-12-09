"""Supervises the native CMIO feeder that drives the OBS Virtual Camera extension."""

from __future__ import annotations

import logging
import shutil
import subprocess
import threading
import time
from pathlib import Path

from . import config

log = logging.getLogger("lwmmic")
OBS_APP = Path("/Applications/OBS.app")
OBS_BIN = OBS_APP / "Contents/MacOS/OBS"
OBS_EXTENSION = "com.obsproject.obs-studio.mac-camera-extension"


def extension_state() -> tuple[bool, bool]:
    """Returns (enabled, waiting_for_user) based on systemextensionsctl."""
    try:
        out = subprocess.run(["systemextensionsctl", "list"], capture_output=True,
                             text=True, timeout=20).stdout
    except (OSError, subprocess.TimeoutExpired):
        return False, False
    found = False
    enabled = False
    waiting = False
    for line in out.splitlines():
        if "OBS Virtual Camera" not in line:
            continue
        found = True
        if "activated enabled" in line or ("enabled" in line and "waiting" not in line):
            enabled = True
        if "waiting for user" in line:
            waiting = True
    return enabled, waiting


def camera_visible() -> bool:
    ffmpeg = config.ffmpeg_path()
    if not ffmpeg:
        return False
    try:
        result = subprocess.run(
            [ffmpeg, "-hide_banner", "-f", "avfoundation", "-list_devices", "true",
             "-i", ""], capture_output=True, text=True, timeout=15)
        return "OBS Virtual Camera" in (result.stdout + result.stderr)
    except (OSError, subprocess.TimeoutExpired):
        return False


def ensure_obs_extension(log_: logging.Logger | None = None) -> None:
    enabled, waiting = extension_state()
    if enabled:
        return
    if not OBS_BIN.exists():
        if log_:
            log_.info("installing OBS Studio (only for its signed Camera Extension) ...")
        brew = shutil.which("brew")
        if not brew:
            raise RuntimeError("OBS.app is required for the macOS virtual camera; "
                               "install it with: brew install --cask obs")
        result = subprocess.run([brew, "install", "--cask", "obs"],
                                capture_output=True, text=True)
        if result.returncode != 0:
            tail = "\n".join((result.stdout + result.stderr).splitlines()[-15:])
            raise RuntimeError(f"OBS installation failed:\n{tail}")

    if log_:
        log_.info("requesting the OBS Camera Extension (one-time approval needed) ...")
    proc = subprocess.Popen([str(OBS_BIN), "--startvirtualcam", "--disable-shutdown-check",
                             "--multi"], stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        time.sleep(1.0)
        enabled, waiting = extension_state()
        if enabled:
            break
    if not enabled:
        subprocess.run(["open", "x-apple.systempreferences:com.apple.LoginItems-Settings.extension"],
                       check=False)
        try:
            proc.terminate()
        except OSError:
            pass
        raise RuntimeError(
            "macOS is waiting for you to approve OBS Virtual Camera. Open System "
            "Settings > General > Login Items & Extensions > Camera Extensions, "
            "enable OBS Virtual Camera, then re-run `./bin/lwmmic setup`.")
    try:
        proc.terminate()
        proc.wait(timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        subprocess.run(["pkill", "-f", str(OBS_BIN)], check=False)
    time.sleep(1.0)


def ensure_feeder_built(log_: logging.Logger | None = None) -> Path:
    if config.FEEDER_PATH.exists():
        return config.FEEDER_PATH
    from . import drivers
    drivers.build(log_)
    if not config.FEEDER_PATH.exists():
        raise RuntimeError(f"camera feeder not found: {config.FEEDER_PATH}")
    return config.FEEDER_PATH


class CameraFeeder:
    """Keeps one feeder process alive while the bridge runs."""

    def __init__(self, log_: logging.Logger | None = None):
        self.log = log_ or log
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._proc: subprocess.Popen | None = None
        self._missing_warned = False

    def start(self) -> None:
        if self._thread is not None:
            return
        try:
            ensure_feeder_built(self.log)
        except Exception as exc:  # noqa: BLE001
            self.log.error("camera feeder unavailable: %s", exc)
            return
        self._thread = threading.Thread(target=self._loop, name="camera-feeder",
                                        daemon=True)
        self._thread.start()

    def _loop(self) -> None:
        while not self._stop.is_set():
            try:
                proc = subprocess.Popen(
                    [str(config.FEEDER_PATH)], stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE, text=True, bufsize=1)
            except OSError as exc:
                self.log.error("cannot start camera feeder: %s", exc)
                self._stop.wait(5)
                continue
            self._proc = proc
            if proc.stderr is not None:
                for line in proc.stderr:
                    text = line.rstrip()
                    if text:
                        self.log.debug("camera: %s", text)
            code = proc.wait()
            self._proc = None
            if self._stop.is_set():
                break
            if code == 2:
                if not self._missing_warned:
                    self.log.warning(
                        "OBS Virtual Camera is not available; enable the OBS Camera "
                        "Extension (see `./bin/lwmmic setup`)")
                    self._missing_warned = True
            else:
                self.log.warning("camera feeder exited (%s), restarting", code)
            self._stop.wait(5)

    def stop(self) -> None:
        self._stop.set()
        proc = self._proc
        if proc is not None:
            try:
                proc.terminate()
                proc.wait(timeout=3)
            except (OSError, subprocess.TimeoutExpired):
                try:
                    proc.kill()
                except OSError:
                    pass
        if self._thread is not None:
            self._thread.join(timeout=3)
            self._thread = None
