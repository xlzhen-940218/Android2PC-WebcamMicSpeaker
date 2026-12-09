"""Command line entry point: ./bin/lwmmic"""

from __future__ import annotations

import argparse
import logging
import signal
import sys

from . import config
from .supervisor import Options, Supervisor, doctor


def add_session_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--serial", help="adb serial (must be a USB device)")
    parser.add_argument("--width", type=int, default=config.DEFAULT_WIDTH)
    parser.add_argument("--height", type=int, default=config.DEFAULT_HEIGHT)
    parser.add_argument("--fps", type=int, default=config.DEFAULT_FPS)
    parser.add_argument("--bitrate", type=int, default=config.DEFAULT_BITRATE)
    parser.add_argument("--camera", choices=("back", "front"), default=config.DEFAULT_CAMERA)
    parser.add_argument("--rotate", type=int, choices=(0, 90, 180, 270),
                        default=config.DEFAULT_ROTATE)
    parser.add_argument("--mirror", action="store_true")
    parser.add_argument("--port", type=int, default=config.DEFAULT_PORT)
    parser.add_argument("-v", "--verbose", action="store_true")


def parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(
        prog="lwmmic",
        description="Use an Android phone as a USB webcam, microphone and speaker "
                    "(ADB transport, no Wi-Fi/Bluetooth).")
    sub = root.add_subparsers(dest="command")

    run = sub.add_parser("run", help="install/connect and keep the bridge running")
    add_session_args(run)

    setup = sub.add_parser("setup", help="one-time setup: drivers, app, permissions, test")
    add_session_args(setup)
    setup.add_argument("--no-drivers", action="store_true",
                       help="skip virtual driver installation")

    doctor_p = sub.add_parser("doctor", help="diagnose the full stack")
    add_session_args(doctor_p)

    stop = sub.add_parser("stop", help="stop the device app and remove adb forward")
    stop.add_argument("--serial")

    uninstall = sub.add_parser("uninstall", help="uninstall the Android app")
    uninstall.add_argument("--serial")
    uninstall.add_argument("--drivers", action="store_true",
                           help="also remove the macOS virtual drivers")

    inst = sub.add_parser("install-drivers", help="build and install macOS drivers")
    inst.add_argument("--serial")
    uninst = sub.add_parser("uninstall-drivers", help="remove macOS drivers")
    uninst.add_argument("--serial")

    status = sub.add_parser("status", help="show device and driver status")
    status.add_argument("--serial")
    status.add_argument("-v", "--verbose", action="store_true")
    return root


def options_from(args: argparse.Namespace) -> Options:
    return Options(
        serial=getattr(args, "serial", None),
        width=getattr(args, "width", config.DEFAULT_WIDTH),
        height=getattr(args, "height", config.DEFAULT_HEIGHT),
        fps=getattr(args, "fps", config.DEFAULT_FPS),
        bitrate=getattr(args, "bitrate", config.DEFAULT_BITRATE),
        camera=getattr(args, "camera", config.DEFAULT_CAMERA),
        rotate=getattr(args, "rotate", config.DEFAULT_ROTATE),
        mirror=getattr(args, "mirror", False),
        port=getattr(args, "port", config.DEFAULT_PORT),
        install_drivers=False,
    )


def main(argv: list[str] | None = None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if not argv:
        argv = ["run"]
    elif argv[0].startswith("-"):
        argv.insert(0, "run")
    args = parser().parse_args(argv)
    level = logging.DEBUG if getattr(args, "verbose", False) else logging.INFO
    logging.basicConfig(level=level, format="[%(asctime)s] %(message)s",
                        datefmt="%H:%M:%S")
    logging.getLogger("lwmmic").setLevel(level)

    options = options_from(args)
    command = args.command

    if command == "run":
        def _terminate(signum, frame):
            raise SystemExit(0)

        signal.signal(signal.SIGTERM, _terminate)
        Supervisor(options).run_forever()
        return 0
    if command == "setup":
        options.install_drivers = not args.no_drivers
        Supervisor(options).setup_once()
        return 0
    if command == "doctor":
        return doctor(options)
    if command == "stop":
        Supervisor(options).stop()
        return 0
    if command == "uninstall":
        Supervisor(options).uninstall(remove_drivers=args.drivers)
        return 0
    if command == "install-drivers":
        from . import drivers
        drivers.install(logging.getLogger("lwmmic"))
        return 0
    if command == "uninstall-drivers":
        from . import drivers
        drivers.uninstall(logging.getLogger("lwmmic"))
        return 0
    if command == "status":
        from . import drivers
        sup = Supervisor(options)
        print(f"drivers: {drivers.status()}")
        try:
            device = sup.adb.select_device(wait=0)
            print(f"device: {device.describe()} state={device.state}")
            print(f"app installed: {sup.adb.app_installed()} "
                  f"version={sup.adb.app_version()} pid={sup.adb.app_pid()}")
        except Exception as exc:  # noqa: BLE001
            print(f"device: {exc}")
        return 0
    parser().print_help()
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
