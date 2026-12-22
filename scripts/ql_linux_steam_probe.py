# SPDX-License-Identifier: GPL-2.0-or-later
"""Opt-in, unlisted Linux QLDS Steam check. Print no player data or raw logs."""
from __future__ import annotations

import argparse
import ipaddress
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

if __package__:
    from .ql_linux_inventory import inspect_elf
else:
    from ql_linux_inventory import inspect_elf


def check_image(path: Path, arch: str, *, executable: bool = False) -> Path:
    if not path.is_absolute() or not path.is_file():
        raise ValueError(f"expected an absolute file path for {path.name}")
    with path.open("rb") as source:
        header = source.read(64)
    info = inspect_elf(header, arch)
    if executable and info.get("elf_type") == 2:
        info = inspect_elf(header, arch, executable=True)
    if "error" in info:
        raise ValueError(f"{path.name} ({arch}) - {info['error']}")
    return path.resolve(strict=True)


def runtime(root: Path, arch: str) -> tuple[Path, Path]:
    if arch not in ("i686", "x86_64") or not root.is_absolute():
        raise ValueError("expected a supported QLDS architecture and absolute root")
    root = root.resolve(strict=True)
    folder = root / "linux64" if arch == "x86_64" else root
    api, client = (check_image(folder / name, arch)
                   for name in ("libsteam_api.so", "steamclient.so"))
    if not (api.is_relative_to(root) and client.is_relative_to(root)
            and api.parent == client.parent):
        raise ValueError("Steam libraries must share a directory inside the depot")
    return api, client


def mapped(pid: int, image: Path) -> bool:
    # Verify what Valve actually loaded, even if another SDK is installed.
    for line in Path(f"/proc/{pid}/maps").read_text().splitlines():
        fields = line.split(None, 5)
        if len(fields) == 6 and fields[5] == str(image):
            return True
    return False


def report(text: str) -> dict[str, bool]:
    # Strip console colours before testing the final status. An earlier
    # successful callback must not mask a disconnect or a failed restart.
    text = re.sub(r"\^[0-9]", "", text)
    latest = text.rsplit("Steam provider: ", 1)[-1]
    auth = set(re.findall(r"Platform authentication validated client (\d+)\.", text))
    began = set(re.findall(r"ClientBegin: (\d+)\b", text))
    return {
        "logged_on": "game server logged on: yes" in latest,
        "connected": '"sv_steamServerState" is:"connected"' in latest,
        "unlisted": '"sv_master" is:"0"' in latest,
        "pure": '"sv_pure" is:"1"' in latest,
        "map": '"mapname" is:"campgrounds"' in latest,
        "retail_game": bool(re.search(r"VM_LoadDLL 'qagame(?:i386|x64)\.so' ok", text)),
        "ticket": bool(auth & began),
        "disconnect": bool(re.search(r"ClientDisconnect: \d+|authentication rejected client", text)),
    }


def run(args: argparse.Namespace, home: Path) -> bool:
    ip = ipaddress.IPv4Address(args.bind)
    if not (ip.is_loopback or any(ip in ipaddress.ip_network(net)
            for net in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"))):
        raise ValueError("bind to loopback or a private test network")
    api, client = runtime(args.qlds, args.arch)
    provider = check_image(args.provider, args.arch)
    engine = check_image(args.engine, args.arch, executable=True)
    settings = {
        "com_gameProfile": "quakelive", "com_headless": 1, "dedicated": 1,
        "fs_homepath": home, "fs_basepath": args.qlds, "fs_steampath": args.qlds,
        "com_steamProvider": provider, "sv_steamSecure": 1, "sv_master": 0,
        "net_ip": ip, "net_port": args.port, "net_enabled": 1,
        "sv_serverType": 1, "sv_hostname": "QL Linux local check", "sv_pure": 1,
        "developer": 1, "vm_gameProvider": "retail", "serverstartup": "map campgrounds ffa",
    }
    if args.explicit_api:
        settings["com_steamApi"] = api
    argv = [str(engine)]
    for key, value in settings.items():
        argv.extend(("+set", key, str(value)))
    env = dict(os.environ, FNQL_HEADLESS="1", FNTECH3_HEADLESS="1",
               LD_LIBRARY_PATH=str(api.parent))
    # An isolated home keeps the probe independent of desktop Steam settings.
    env["HOME"] = str(home)
    with (home / "server.log").open("wb") as output, subprocess.Popen(
            argv, cwd=home, env=env, stdin=subprocess.PIPE,
            stdout=output, stderr=subprocess.STDOUT) as proc:
        ready = False
        passed = False
        entered = None
        results = {}
        deadline = time.monotonic() + 45
        try:
            while proc.poll() is None and time.monotonic() < deadline:
                proc.stdin.write(b"steam_status\nsv_steamServerState\nsv_master\nsv_pure\nmapname\n")
                proc.stdin.flush()
                time.sleep(1)
                text = (home / "server.log").read_text(errors="replace")
                results = report(text)
                if proc.poll() is not None:
                    break
                results.update(provider=mapped(proc.pid, provider), api=mapped(proc.pid, api),
                               steamclient=mapped(proc.pid, client))
                if not all(value for key, value in results.items()
                           if key not in {"ticket", "disconnect"}):
                    continue
                if not ready:
                    print("READY", flush=True)
                    ready = True
                    deadline = time.monotonic() + args.ticket_timeout
                if not args.require_ticket:
                    passed = True
                    break
                if results["ticket"] and not results["disconnect"]:
                    if entered is None:
                        entered = time.monotonic()
                    if time.monotonic() - entered >= 8:
                        passed = True
                        break
        finally:
            if proc.poll() is None:
                try:
                    proc.communicate(b"quit\n", timeout=12)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        results["shutdown"] = proc.returncode == 0 and "ShutdownGame" in (
            home / "server.log").read_text(errors="replace")
    print(json.dumps(results, sort_keys=True))
    return passed and results["shutdown"]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("engine", "provider", "qlds"):
        parser.add_argument(f"--{name}", required=True, type=Path)
    parser.add_argument("--arch", required=True, choices=("i686", "x86_64"))
    parser.add_argument("--explicit-api", action="store_true")
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--ticket-timeout", type=int, default=120)
    parser.add_argument("--port", type=int, default=28140)
    parser.add_argument("--require-ticket", action="store_true",
                        help="wait for a real LAN client's validated ticket and ClientBegin")
    args = parser.parse_args()
    if args.ticket_timeout < 10:
        parser.error("allow at least ten seconds to observe a ticket")
    if not 1024 <= args.port <= 65535:
        parser.error("use an unprivileged port")
    try:
        with tempfile.TemporaryDirectory(prefix="ql-steam-") as directory:
            return 0 if run(args, Path(directory)) else 1
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    raise SystemExit(main())
