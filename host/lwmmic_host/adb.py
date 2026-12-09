"""Thin, defensive wrapper around adb. USB transport only, by design."""

from __future__ import annotations

import re
import shutil
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from . import config


class AdbError(RuntimeError):
    pass


@dataclass
class Device:
    serial: str
    state: str
    model: str
    usb: bool
    meta: dict[str, str]

    def describe(self) -> str:
        return f"{self.model or 'android'} ({self.serial})"


class Adb:
    def __init__(self, serial: str | None = None, log: Callable[[str], None] = print):
        self.adb = config.adb_path()
        if not self.adb:
            raise AdbError("adb not found (install Android platform-tools or set ADB)")
        self.serial = serial
        self.log = log

    # -- low level ---------------------------------------------------------
    def _base(self) -> list[str]:
        cmd = [self.adb]
        if self.serial:
            cmd += ["-s", self.serial]
        return cmd

    def run(self, args: list[str], timeout: float = 30, check: bool = True) -> subprocess.CompletedProcess:
        cmd = self._base() + args
        try:
            result = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            raise AdbError(f"adb {' '.join(args)} timed out after {timeout}s") from exc
        if check and result.returncode != 0:
            detail = (result.stderr or result.stdout or "").strip()
            raise AdbError(f"adb {' '.join(args)} failed: {detail}")
        return result

    def shell(self, command: str, timeout: float = 30, check: bool = False) -> str:
        result = self.run(["shell", command], timeout=timeout, check=check)
        return (result.stdout or "").strip()

    # -- devices -----------------------------------------------------------
    def list_devices(self) -> list[Device]:
        result = self.run(["devices", "-l"], timeout=15)
        devices: list[Device] = []
        for raw in result.stdout.splitlines()[1:]:
            line = raw.strip()
            if not line:
                continue
            parts = line.split()
            if len(parts) < 2:
                continue
            serial, state = parts[0], parts[1]
            meta: dict[str, str] = {}
            for token in parts[2:]:
                if ":" in token:
                    key, value = token.split(":", 1)
                    meta[key] = value
            tcp = ":" in serial or serial.startswith("adb-") or serial.startswith("emulator-")
            usb = not tcp and ("usb" in meta or "model" in meta or "product" in meta)
            devices.append(Device(serial, state, meta.get("model", ""), usb, meta))
        return devices

    def select_device(self, wait: float = 0) -> Device:
        deadline = time.monotonic() + wait
        last_error = "no USB Android device found"
        while True:
            devices = self.list_devices()
            if self.serial:
                for device in devices:
                    if device.serial != self.serial:
                        continue
                    if not device.usb:
                        raise AdbError(
                            f"{device.serial} is not a USB device; this project only supports USB")
                    if device.state == "device":
                        return device
                    last_error = f"{device.serial} is {device.state}"
            else:
                ready = [d for d in devices if d.usb and d.state == "device"]
                if ready:
                    if len(ready) > 1:
                        self.log(f"multiple USB devices, using {ready[0].serial}")
                    return ready[0]
                problems = [d for d in devices if d.state in ("unauthorized", "offline")]
                if problems:
                    last_error = (f"{problems[0].serial} is {problems[0].state}; "
                                  "unlock the phone and allow USB debugging")
                elif devices:
                    last_error = "connected devices are not USB; Wi-Fi/emulator is not supported"
            if time.monotonic() >= deadline:
                raise AdbError(last_error)
            time.sleep(0.5)

    # -- app management ----------------------------------------------------
    def app_installed(self) -> bool:
        out = self.shell(f"pm path {config.PACKAGE}")
        return "package:" in out

    def app_version(self) -> int | None:
        out = self.shell(f"dumpsys package {config.PACKAGE}")
        match = re.search(r"versionCode=(\d+)", out)
        return int(match.group(1)) if match else None

    def install(self, apk: Path) -> None:
        if not apk.exists():
            raise AdbError(f"APK not found: {apk}")
        self.log(f"installing {apk.name} ...")
        result = self.run(["install", "-r", "-g", "-t", str(apk)], timeout=240, check=False)
        output = ((result.stdout or "") + (result.stderr or "")).strip()
        if "Success" in output:
            return
        if "INSTALL_FAILED_UPDATE_INCOMPATIBLE" in output or "signatures do not match" in output:
            self.log("signature mismatch; uninstalling old app")
            self.shell(f"pm uninstall {config.PACKAGE}", timeout=60)
            result = self.run(["install", "-r", "-g", "-t", str(apk)], timeout=240, check=False)
            output = ((result.stdout or "") + (result.stderr or "")).strip()
            if "Success" in output:
                return
        raise AdbError(f"install failed: {output}")

    def ensure_app(self, apk: Path, expected_version: int | None, force: bool = False) -> None:
        installed = self.app_installed()
        version = self.app_version() if installed else None
        if force or not installed or (expected_version and version != expected_version):
            if installed:
                self.log(f"app version {version} -> {expected_version}, reinstalling")
            self.install(apk)
        self.grant_permissions()

    def grant_permissions(self) -> None:
        permissions = [
            "android.permission.CAMERA",
            "android.permission.RECORD_AUDIO",
            "android.permission.POST_NOTIFICATIONS",
        ]
        for permission in permissions:
            self.run(["shell", "pm", "grant", config.PACKAGE, permission],
                     timeout=15, check=False)
        for op in ("CAMERA", "RECORD_AUDIO"):
            self.run(["shell", "cmd", "appops", "set", config.PACKAGE, op, "allow"],
                     timeout=15, check=False)

    def uninstall(self) -> None:
        self.shell(f"pm uninstall {config.PACKAGE}", timeout=60)

    # -- device preparation ------------------------------------------------
    def prepare(self) -> None:
        try:
            available = int(self.shell(
                "grep MemAvailable /proc/meminfo | tr -dc '0-9'") or "0")
            if 0 < available < 300_000:
                self.log("low device memory, killing cached background apps")
                self.shell("am kill-all")
        except ValueError:
            pass
        self.shell("svc power stayon usb")
        self.shell("settings put global stay_on_while_plugged_in 7")
        self.shell("input keyevent KEYCODE_WAKEUP")
        self.shell("wm dismiss-keyguard")
        self.shell(f"dumpsys deviceidle whitelist +{config.PACKAGE}")
        self.shell(f"am set-standby-bucket {config.PACKAGE} active")
        self.shell(f"cmd appops set {config.PACKAGE} RUN_IN_BACKGROUND allow")
        self.shell("cmd appops set com.lwmmic.bridge START_FOREGROUND allow")

    def start_app(self) -> None:
        output = self.shell(
            f"am start -W -n {config.ACTIVITY}", timeout=30)
        if "Error:" in output or "does not exist" in output:
            raise AdbError(f"failed to start app: {output}")
        self.log("app started")

    def force_stop(self) -> None:
        self.shell(f"am force-stop {config.PACKAGE}")

    def app_pid(self) -> int | None:
        out = self.shell(f"pidof {config.PACKAGE}")
        return int(out.split()[0]) if out.strip() else None

    # -- transport ---------------------------------------------------------
    def forward(self, port: int) -> None:
        self.run(["forward", "--remove", f"tcp:{port}"], timeout=15, check=False)
        result = self.run(["forward", f"tcp:{port}", f"tcp:{port}"], timeout=15, check=False)
        output = ((result.stdout or "") + (result.stderr or "")).strip()
        if result.returncode != 0:
            raise AdbError(f"adb forward failed: {output}")
        self.log(f"adb forward tcp:{port} -> device tcp:{port}")

    def remove_forward(self, port: int) -> None:
        self.run(["forward", "--remove", f"tcp:{port}"], timeout=15, check=False)

    def logcat_tail(self, lines: int = 200) -> str:
        result = self.run(["logcat", "-d", "-t", str(lines)], timeout=30, check=False)
        return result.stdout or ""

    def ensure_usb(self) -> None:
        device = self.select_device(wait=0)
        if not device.usb:
            raise AdbError("USB-only mode: refusing non-USB transport")
