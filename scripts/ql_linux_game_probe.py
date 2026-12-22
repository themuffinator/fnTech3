# SPDX-License-Identifier: GPL-2.0-or-later
"""Run an unlisted headless FnQL-game bot test against a local QLDS installation."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

if __package__:
    from .ql_linux_steam_probe import check_image
else:
    from ql_linux_steam_probe import check_image


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("engine", "module", "qlds"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--arch", required=True, choices=("i686", "x86_64", "aarch64"))
    parser.add_argument("--qemu-arm64", action="store_true",
                        help="use the Ubuntu ARM64 cross sysroot and qemu-aarch64")
    args = parser.parse_args()
    if args.qemu_arm64 and args.arch != "aarch64":
        parser.error("QEMU mode requires an ARM64 target")
    suffix = "i386" if args.arch == "i686" else args.arch
    name = f"fnql_qagame{suffix}.so"
    if args.module.name != name:
        parser.error(f"expected {name}")
    if not args.qlds.is_absolute() or not (args.qlds / "baseq3/bin.pk3").is_file():
        parser.error("supply the absolute QLDS root containing baseq3/bin.pk3")
    try:
        engine = check_image(args.engine, args.arch, executable=True)
        module = check_image(args.module, args.arch)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    with tempfile.TemporaryDirectory(prefix="ql-game-") as directory:
        home = Path(directory)
        (home / "baseq3").mkdir()
        shutil.copyfile(module, home / "baseq3" / name)
        argv = ["qemu-aarch64", "-L", "/usr/aarch64-linux-gnu"] if args.qemu_arm64 else []
        argv.append(str(engine))
        settings = {
            "com_gameProfile": "quakelive", "com_headless": 1, "dedicated": 1,
            "fs_basepath": args.qlds, "fs_steampath": args.qlds, "fs_homepath": home,
            "vm_gameProvider": "fnql", "net_ip": "127.0.0.1", "net_port": 28298,
            "net_enabled": 1, "sv_master": 0, "sv_serverType": 1, "sv_pure": 1,
            "sv_hostname": "QL Linux local check", "bot_enable": 1,
            "serverstartup": "map campgrounds ffa",
        }
        for key, value in settings.items():
            argv.extend(("+set", key, str(value)))
        log = home / "server.log"
        env = dict(os.environ, HOME=directory, FNQL_HEADLESS="1", FNTECH3_HEADLESS="1")
        with log.open("wb") as output, subprocess.Popen(
                argv, cwd=home, env=env, stdin=subprocess.PIPE,
                stdout=output, stderr=subprocess.STDOUT) as proc:
            try:
                deadline = time.monotonic() + 60
                while proc.poll() is None and time.monotonic() < deadline:
                    if "Game Initialization" in log.read_text(errors="replace"):
                        break
                    time.sleep(0.5)
                if proc.poll() is None:
                    proc.stdin.write(b"addbot sarge 2\n")
                    proc.stdin.flush()
                    time.sleep(6)
                    proc.communicate(b"status\nquit\n", timeout=20)
            except (BrokenPipeError, subprocess.TimeoutExpired):
                proc.kill()
                proc.wait()
        text = log.read_text(errors="replace")
        checks = {
            "module": f"VM_LoadDLL '{name}' ok" in text
                      and "loading the retail module instead" not in text,
            "map": "map: campgrounds" in text,
            "bot": bool(re.search(r"(?m)^\s*\d+\s+-?\d+\s+\d+\s+Sarge.*\bbot\b", text)),
            "shutdown": proc.returncode == 0 and "ShutdownGame" in text,
        }
        print(json.dumps({"arch": args.arch, "emulated": args.qemu_arm64, "checks": checks}))
        return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
