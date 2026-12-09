"""macOS virtual camera / audio driver management."""

from __future__ import annotations

import logging
import os
import subprocess
from dataclasses import dataclass
from pathlib import Path

from . import config

log = logging.getLogger("lwmmic")
CAMERA_DEVICE_NAME = "Android Phone Camera"
MIC_DEVICE_NAME = "Android Phone Microphone"
SPEAKER_DEVICE_NAME = "Android Phone Speaker"


@dataclass
class DriverStatus:
    camera_installed: bool
    audio_installed: bool
    camera_visible: bool
    audio_visible: bool
    notes: str = ""


def installed() -> bool:
    from .camera_feeder import extension_state
    return extension_state()[0] and config.AUDIO_DRIVER_INSTALL.exists()


def _visible_devices() -> tuple[bool, bool]:
    camera = False
    audio = False
    ffmpeg = config.ffmpeg_path()
    if ffmpeg:
        try:
            result = subprocess.run(
                [ffmpeg, "-hide_banner", "-f", "avfoundation", "-list_devices", "true",
                 "-i", ""],
                capture_output=True, text=True, timeout=15)
            output = result.stdout + result.stderr
            camera = (CAMERA_DEVICE_NAME in output or "OBS Virtual Camera" in output)
            audio = MIC_DEVICE_NAME in output or SPEAKER_DEVICE_NAME in output
        except (OSError, subprocess.TimeoutExpired):
            pass
    if not audio:
        try:
            result = subprocess.run(["system_profiler", "SPAudioDataType"],
                                    capture_output=True, text=True, timeout=20)
            audio = MIC_DEVICE_NAME in result.stdout or SPEAKER_DEVICE_NAME in result.stdout
        except (OSError, subprocess.TimeoutExpired):
            pass
    return camera, audio


def status() -> DriverStatus:
    from .camera_feeder import extension_state
    camera, audio = _visible_devices()
    return DriverStatus(
        camera_installed=config.CAMERA_DRIVER_INSTALL.exists() or extension_state()[0],
        audio_installed=config.AUDIO_DRIVER_INSTALL.exists(),
        camera_visible=camera,
        audio_visible=audio,
    )


def build(log_: logging.Logger | None = None) -> None:
    script = config.ROOT / "scripts" / "build-drivers.sh"
    if not script.exists():
        raise RuntimeError(f"missing driver build script {script}")
    if log_:
        log_.info("building macOS drivers ...")
    result = subprocess.run(["bash", str(script)], capture_output=True, text=True)
    if result.returncode != 0:
        tail = "\n".join((result.stdout + result.stderr).splitlines()[-25:])
        raise RuntimeError(f"driver build failed:\n{tail}")


def _run_admin(script: Path, log_: logging.Logger | None = None) -> None:
    if os.geteuid() == 0:
        result = subprocess.run(["bash", str(script)], capture_output=True, text=True)
    else:
        quoted = str(script).replace('"', '\\"')
        applescript = f'do shell script "{quoted}" with administrator privileges'
        if log_:
            log_.info("requesting administrator approval for driver installation ...")
        result = subprocess.run(["osascript", "-e", applescript],
                                capture_output=True, text=True)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout or "").strip()
        raise RuntimeError(f"driver installation failed or was cancelled: {detail}")


def ensure_installed(log_: logging.Logger | None = None) -> None:
    from . import camera_feeder
    if not config.AUDIO_DRIVER_INSTALL.exists():
        build(log_)
        script = config.ROOT / "scripts" / "install-drivers.sh"
        _run_admin(script, log_)
    camera_feeder.ensure_obs_extension(log_)
    camera_feeder.ensure_feeder_built(log_)
    camera, audio = _visible_devices()
    if not audio:
        if log_:
            log_.warning("audio driver installed, but devices are not visible yet "
                         "(a re-login or `killall coreaudiod` may be needed)")
    if not camera:
        if log_:
            log_.warning("virtual camera not visible yet; enable the OBS Camera "
                         "Extension under System Settings > General > Login Items & "
                         "Extensions > Camera Extensions")


def install(log_: logging.Logger | None = None) -> None:
    from . import camera_feeder
    build(log_)
    if not config.AUDIO_DRIVER_INSTALL.exists():
        _run_admin(config.ROOT / "scripts" / "install-drivers.sh", log_)
    camera_feeder.ensure_obs_extension(log_)
    camera_feeder.ensure_feeder_built(log_)


def uninstall(log_: logging.Logger | None = None) -> None:
    _run_admin(config.ROOT / "scripts" / "uninstall-drivers.sh", log_)
