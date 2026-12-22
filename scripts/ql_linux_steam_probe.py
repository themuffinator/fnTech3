# SPDX-License-Identifier: GPL-2.0-or-later
"""Opt-in, unlisted Linux QLDS Steam check. Print no player data or raw logs."""
from __future__ import annotations

import argparse
import filecmp
import io
import ipaddress
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import zipfile

if __package__:
    from .ql_linux_inventory import MAX_BYTES, inspect_elf, read_module
else:
    from ql_linux_inventory import MAX_BYTES, inspect_elf, read_module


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


def stage_client_package(source: Path, base: Path, expected: str | None = None) -> str:
    """Use the same two-module FnQL-game archive on the client and the server."""
    if not source.is_absolute() or not source.is_file():
        raise ValueError("supply an absolute path to the FnQL-game client package")
    with source.open("rb") as stream:
        data = stream.read(MAX_BYTES + 1)
    if len(data) > MAX_BYTES:
        raise ValueError("client package too large")
    with zipfile.ZipFile(io.BytesIO(data)) as package:
        for arch, suffix in (("i686", "i386"), ("x86_64", "x86_64")):
            names = [f"fnql_{module}{suffix}.so" for module in ("cgame", "ui")]
            if sorted(package.namelist()) != names or (expected and arch != expected):
                continue
            for name in names:
                if "error" in inspect_elf(read_module(package, name), arch):
                    raise ValueError(f"invalid {arch} client module")
            base.mkdir(exist_ok=True)
            (base / "fnql_game_client.pk3").write_bytes(data)
            return arch
    raise ValueError("expected matching native FnQL-game cgame and UI modules only")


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


def mapped_images(pid: int) -> set[Path]:
    # Check what this process actually loaded, even if another SDK is installed.
    images = set()
    for line in Path(f"/proc/{pid}/maps").read_text().splitlines():
        fields = line.split(None, 5)
        if len(fields) == 6 and fields[5].startswith("/"):
            images.add(Path(fields[5]))
    return images


def game_mapped(images: set[Path], module: Path, home: Path) -> bool:
    # The VM loader can isolate a native module in a per-run shadow directory.
    # A matching basename alone cannot tell us which binary the VM is running.
    for image in images:
        if image.name != module.name or not image.is_file():
            continue
        if image == module:
            return True
        if (image.resolve().is_relative_to(home / ".tmp" / "native")
                and filecmp.cmp(image, module, shallow=False)):
            return True
    return False


def latest_status(text: str) -> str:
    return re.sub(r"\^[0-9]", "", text).rsplit("Steam provider: ", 1)[-1]


def active_sessions(latest: str) -> tuple[int, set[tuple[int, int]]]:
    """Read one complete engine snapshot. The retail module can omit ClientBegin."""
    state = latest.rpartition("Steam auth state: ")[2]
    snapshot = re.match(r"secure=1 ready=1 time=(\d+)\n(.*?)^Steam auth end\.$",
                        state, re.MULTILINE | re.DOTALL)
    if not snapshot:
        return 0, set()
    sessions = re.findall(
        r"^Steam auth slot=(\d+) start=(\d+) validated=1 active=1 pure=1$",
        snapshot[2], re.MULTILINE)
    return int(snapshot[1]), {(int(slot), int(start)) for slot, start in sessions}


class TicketWindow:
    """Require eight seconds of fresh observations of the same remote session."""

    def __init__(self) -> None:
        self.entered: dict[tuple[int, int], tuple[int, float]] = {}
        self.last_tick = -1
        self.qualified: set[tuple[int, int]] = set()
        self.active: set[tuple[int, int]] = set()
        self.before_change: set[tuple[int, int]] = set()
        self.carried: set[tuple[int, int]] = set()

    def observe(self, tick: int, sessions: set[tuple[int, int]], now: float) -> bool:
        if tick <= self.last_tick:
            self.entered.clear()
        self.last_tick = tick
        self.entered = {key: self.entered.get(key, (tick, now)) for key in sessions}
        self.active = {key for key, (start, since) in self.entered.items()
                       if tick - start >= 8000 and now - since >= 8}
        self.qualified.update(self.active)
        return bool(self.active)

    def change_map(self) -> None:
        self.before_change = self.active.copy()
        self.entered.clear()
        self.active.clear()

    def observe_new_map(self, sessions: set[tuple[int, int]]) -> None:
        # A new player in the same slot cannot prove the original player
        # crossed the map transition with a validated session.
        self.carried.update(self.before_change & sessions)

    def completed(self, text: str) -> int:
        ended = re.findall(r"^Steam auth ended slot=(\d+) start=(\d+) validated=1$",
                           re.sub(r"\^[0-9]", "", text), re.MULTILINE)
        completed = self.qualified & {(int(slot), int(start)) for slot, start in ended}
        if self.before_change and not (self.carried & completed):
            return 0
        return len(completed)


def report(text: str, map_name: str = "campgrounds") -> dict[str, bool]:
    latest = latest_status(text)
    _, sessions = active_sessions(latest)
    return {
        "logged_on": "game server logged on: yes" in latest,
        "connected": '"sv_steamServerState" is:"connected"' in latest,
        "unlisted": '"sv_master" is:"0"' in latest,
        "pure": '"sv_pure" is:"1"' in latest,
        "map": f'"mapname" is:"{map_name}"' in latest,
        "retail_game": bool(re.search(r"VM_LoadDLL 'qagame(?:i386|x64)\.so' ok", text)),
        "ticket": bool(sessions),
        "disconnect": bool(re.search(
            r"ClientDisconnect: \d+|authentication rejected client|authentication timed out|"
            r"Steam auth unavailable|to CS_ZOMBIE", latest)),
    }


def private_bind(value: str) -> ipaddress.IPv4Address:
    ip = ipaddress.IPv4Address(value)
    if not (ip.is_loopback or any(ip in ipaddress.ip_network(net)
            for net in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"))):
        raise ValueError("use loopback or a private IPv4 test network")
    return ip


def run(args: argparse.Namespace, home: Path) -> bool:
    ip = private_bind(args.bind)
    api, client = runtime(args.qlds, args.arch)
    provider = check_image(args.provider, args.arch)
    engine = check_image(args.engine, args.arch, executable=True)
    module = None
    if args.module:
        name = "fnql_qagamei386.so" if args.arch == "i686" else "fnql_qagamex86_64.so"
        if args.module.name != name:
            raise ValueError(f"expected {name}")
        module = home / "baseq3" / name
        module.parent.mkdir()
        shutil.copyfile(check_image(args.module, args.arch), module)
    settings = {
        "com_gameProfile": "quakelive", "com_headless": 1, "dedicated": 1,
        "fs_homepath": home, "fs_basepath": args.qlds, "fs_steampath": args.qlds,
        "com_steamProvider": provider, "sv_steamSecure": 1, "sv_master": 0,
        "net_ip": ip, "net_port": args.port, "net_enabled": 1,
        "sv_serverType": 1, "sv_hostname": "QL Linux local check", "sv_pure": 1,
        "developer": 1, "vm_gameProvider": "fnql" if module else "retail",
        "serverstartup": "map campgrounds ffa",
    }
    if args.client_package:
        stage_client_package(args.client_package, home / "baseq3")
        settings["sv_fnqlClientModules"] = 1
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
        window = TicketWindow()
        results = {}
        queries = (b"steam_status\nsv_steamServerState\nsv_master\nsv_pure\n"
                   b"mapname\nsteam_auth_status\n")
        if args.client_package:
            queries += b"sv_fnqlClientPaks\n"
        deadline = time.monotonic() + 45
        try:
            while proc.poll() is None and time.monotonic() < deadline:
                proc.stdin.write(queries)
                proc.stdin.flush()
                time.sleep(1)
                text = (home / "server.log").read_text(errors="replace")
                results = report(text, "bloodrun" if window.before_change else "campgrounds")
                if proc.poll() is not None:
                    break
                images = mapped_images(proc.pid)
                results.update(provider=provider in images, api=api in images,
                               steamclient=client in images)
                if module:
                    results["fnql_game"] = (not results.pop("retail_game")
                                            and f"VM_LoadDLL '{module.name}' ok" in text
                                            and "loading the retail module instead" not in text
                                            and game_mapped(images, module, home))
                latest = latest_status(text)
                if args.client_package:
                    results["package_advertised"] = bool(re.search(
                        r'"sv_fnqlClientPaks" is:"-?\d+(?: -?\d+)*"', latest))
                if args.require_ticket:
                    results["secure"] = "Steam auth state: secure=1 ready=1 " in latest
                if not all(value for key, value in results.items()
                           if key not in {"ticket", "disconnect"}):
                    window.observe(0, set(), time.monotonic())
                    continue
                if not ready:
                    print("READY", flush=True)
                    ready = True
                    deadline = time.monotonic() + args.ticket_timeout
                if not args.require_ticket:
                    passed = True
                    break
                tick, sessions = active_sessions(latest)
                if results["disconnect"]:
                    sessions.clear()
                active = window.observe(tick, sessions, time.monotonic())
                if args.map_change:
                    if not window.before_change:
                        if active:
                            window.change_map()
                            proc.stdin.write(b"map bloodrun ffa\n")
                            proc.stdin.flush()
                        continue
                    window.observe_new_map(sessions)
                    results["map_change"] = bool(window.carried)
                    if not window.carried:
                        continue
                    active = bool(window.active & window.carried)
                if args.completed_sessions:
                    completed = window.completed(text)
                    results["completed_sessions"] = completed
                    results["ticket"] = bool(completed)
                    passed = completed >= args.completed_sessions
                else:
                    passed = active
                if passed:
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
    parser.add_argument("--module", type=Path, help="load this FnQL-game qagame instead of retail")
    parser.add_argument("--client-package", type=Path,
                        help="advertise this trusted native client package to pure clients")
    parser.add_argument("--map-change", action="store_true",
                        help="carry the same validated player from Campgrounds to Blood Run")
    parser.add_argument("--completed-sessions", type=int, default=0,
                        help="wait for this many validated sessions to finish and release their tickets")
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--ticket-timeout", type=int, default=120)
    parser.add_argument("--port", type=int, default=28140)
    parser.add_argument("--require-ticket", action="store_true",
                        help="require eight seconds of active, pure play on one validated ticket")
    args = parser.parse_args()
    if args.completed_sessions < 0:
        parser.error("the completed session count cannot be negative")
    if args.completed_sessions or args.map_change:
        args.require_ticket = True
    if args.ticket_timeout < 10:
        parser.error("allow at least ten seconds to observe a ticket")
    if not 1024 <= args.port <= 65535:
        parser.error("use an unprivileged port")
    try:
        with tempfile.TemporaryDirectory(prefix="ql-steam-") as directory:
            return 0 if run(args, Path(directory)) else 1
    except (ValueError, OSError, zipfile.BadZipFile) as error:
        parser.error(str(error))


if __name__ == "__main__":
    raise SystemExit(main())
