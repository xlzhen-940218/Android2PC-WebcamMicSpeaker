"""Central configuration for the LWMMIC host."""

from __future__ import annotations

import os
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

PACKAGE = "com.lwmmic.bridge"
ACTIVITY = "com.lwmmic.bridge/.MainActivity"
APP_LABEL = "LWMMIC Bridge"

DEFAULT_PORT = 27183
DEFAULT_WIDTH = 1280
DEFAULT_HEIGHT = 720
DEFAULT_FPS = 30
DEFAULT_BITRATE = 6_000_000
DEFAULT_CAMERA = "back"
DEFAULT_ROTATE = 0

SHM_DIR = Path("/tmp/lwmmic")
CAMERA_SHM = SHM_DIR / "camera.shm"
AUDIO_SHM = SHM_DIR / "audio.shm"

DIST_DIR = ROOT / "dist"
APK_PATH = DIST_DIR / "lwmmic-android.apk"
VERSION_FILE = DIST_DIR / "android-version.txt"
ANDROID_DIR = ROOT / "android"
DRIVER_BUILD_DIR = ROOT / "drivers" / "build"
CAMERA_DRIVER_NAME = "AndroidPhoneCamera.plugin"
AUDIO_DRIVER_NAME = "AndroidPhoneAudio.driver"
FEEDER_PATH = DRIVER_BUILD_DIR / "lwmmic-camera-feeder"
CAMERA_DRIVER_INSTALL = Path("/Library/CoreMediaIO/Plug-Ins/DAL") / CAMERA_DRIVER_NAME
AUDIO_DRIVER_INSTALL = Path("/Library/Audio/Plug-Ins/HAL") / AUDIO_DRIVER_NAME

# Shared-memory layout (keep in sync with drivers/common/lwmmic_shm.h).
CAM_MAX_W = 1920
CAM_MAX_H = 1080
CAM_SLOTS = 4
CAM_SLOT_STRIDE = CAM_MAX_W * CAM_MAX_H * 4
CAM_HEADER_SIZE = 4096
CAM_MAGIC = 0x4C574D43  # "LWDC"
CAM_VERSION = 1

AUDIO_RATE = 48000
AUDIO_CHANNELS = 2
AUDIO_CAPACITY_FRAMES = 96000  # 2 seconds
AUDIO_HEADER_SIZE = 4096
AUDIO_MAGIC = 0x4C574D41  # "LWDA"
AUDIO_VERSION = 1


def ffmpeg_path() -> str | None:
    candidates = [os.environ.get("FFMPEG"), shutil.which("ffmpeg"),
                  "/opt/homebrew/bin/ffmpeg", "/usr/local/bin/ffmpeg"]
    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return candidate
    return None


def adb_path() -> str | None:
    candidates = [os.environ.get("ADB"), shutil.which("adb"),
                  "/opt/homebrew/bin/adb",
                  str(Path.home() / "Library/Android/sdk/platform-tools/adb")]
    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return candidate
    return None


def ensure_shm_dir() -> Path:
    SHM_DIR.mkdir(mode=0o755, parents=True, exist_ok=True)
    try:
        SHM_DIR.chmod(0o755)
    except OSError:
        pass
    return SHM_DIR
