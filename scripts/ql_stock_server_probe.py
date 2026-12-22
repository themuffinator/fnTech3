# SPDX-License-Identifier: GPL-2.0-or-later
"""Opt-in private join check for the unmodified Linux QLDS 1168250 depot."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

if __package__:
    from .ql_linux_inventory import PAK, fingerprint, inventory, read_file
    from .ql_linux_steam_probe import mapped_images, private_bind, runtime
else:
    from ql_linux_inventory import PAK, fingerprint, inventory, read_file
    from ql_linux_steam_probe import mapped_images, private_bind, runtime


REFERENCE = Path(__file__).resolve().parents[1] / "docs/fntech3/2026-12-22-ql-linux-inventory.json"


def check_depot(root: Path) -> dict:
    # Pin both executables, their APIs and the packaged game modules. A depot
    # update needs fresh observations before relying on the same console format.
    expected = json.loads(REFERENCE.read_text(encoding="utf-8"))["sources"]["qlds"]
    observed = inventory(root, server=True)
    if not observed["complete"] or observed != expected:
        raise ValueError("the installed files do not match the recorded QLDS build")
    return expected["files"]


def sessions(text: str) -> tuple[int, bool]:
    """Only count ordered begin, active and matching end records for one player."""
    player = None
    opened = active = False
    count = 0
    for line in text.splitlines():
        if line.startswith("Called BeginAuthSession"):
            start = re.fullmatch(r"Called BeginAuthSession on steam id ([1-9]\d*), got response 0", line)
            if not start or opened or (player and player != start[1]):
                return count, False
            player, opened = start[1], True
        elif line.startswith("Going from CS_PRIMED to CS_ACTIVE for "):
            if not opened or active:
                return count, False
            active = True
        elif line.startswith("Called EndAuthSession"):
            if not active or line != f"Called EndAuthSession on steam id {player}":
                return count, False
            count += 1
            opened = active = False
    return count, not opened


def report(text: str) -> dict:
    # QLDS writes buffered console blocks. A read can end in the middle of
    # a cvar value or a Steam ID. Only parse lines the server has finished.
    text = re.sub(r"\^[0-9]", "", text[:text.rfind("\n") + 1])
    count, closed = sessions(text)
    lines = text.splitlines()

    def current(name: str, value: str) -> bool:
        prefix = f'"{name}" is:"'
        latest = next((line for line in reversed(lines) if line.startswith(prefix)), "")
        return latest.startswith(f'{prefix}{value}"')

    connected = next((line for line in reversed(lines)
                      if line in ("Connected to Steam servers", "Disconnected from Steam servers")), "")
    return {
        "connected": connected == "Connected to Steam servers",
        "unlisted": current("sv_master", "0"),
        "pure": current("sv_pure", "1"),
        "map": current("mapname", "campgrounds"),
        "completed_sessions": count,
        "sessions_closed": closed,
    }


def run(args: argparse.Namespace, home: Path) -> bool:
    ip = private_bind(args.bind)
    api, client = runtime(args.qlds, args.arch)
    root = args.qlds.resolve(strict=True)
    files = check_depot(root)
    exe = root / ("qzeroded.x86" if args.arch == "i686" else "qzeroded.x64")
    module = "qagamei386.so" if args.arch == "i686" else "qagamex64.so"
    settings = {
        "com_headless": 1, "fs_homepath": home, "fs_basepath": root,
        "net_enabled": 1, "net_ip": ip, "net_port": args.port,
        "sv_serverType": 2, "sv_master": 0, "sv_pure": 1, "sv_hostname": "QLDS local check",
        "developer": 1, "serverstartup": "map campgrounds ffa",
    }
    argv = [str(exe)]
    for key, value in settings.items():
        argv.extend(("+set", key, str(value)))
    env = dict(os.environ, HOME=str(home), LD_LIBRARY_PATH=str(api.parent),
               FNQL_HEADLESS="1", FNTECH3_HEADLESS="1")
    env.pop("LD_PRELOAD", None)
    log = home / "server.log"
    ready = passed = False
    results = {}
    with log.open("wb") as stream, subprocess.Popen(
            argv, cwd=root, env=env, stdin=subprocess.PIPE, stdout=stream,
            stderr=subprocess.STDOUT) as proc:
        deadline = time.monotonic() + 45
        try:
            while proc.poll() is None and time.monotonic() < deadline:
                proc.stdin.write(b"sv_master\nsv_pure\nmapname\nstatus\n")
                proc.stdin.flush()
                time.sleep(1)
                if proc.poll() is not None:
                    break
                results = report(log.read_text(errors="replace"))
                images = mapped_images(proc.pid)
                game = home / "baseq3" / module
                results.update(
                    api=api in images, steamclient=client in images,
                    retail_game=(game in images and
                                 fingerprint(read_file(home, f"baseq3/{module}"))["sha256"]
                                 == files[f"{PAK}/{module}"]["sha256"]))
                if not all(v for k, v in results.items()
                           if k not in {"completed_sessions", "sessions_closed"}):
                    if ready:
                        break
                    continue
                if not ready:
                    print("READY", flush=True)
                    ready = True
                    deadline = time.monotonic() + args.ticket_timeout
                if (results["sessions_closed"] and
                        results["completed_sessions"] == args.completed_sessions):
                    passed = True
                    break
        finally:
            if proc.poll() is None:
                try:
                    proc.communicate(b"quit\n", timeout=12)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        final = log.read_text(errors="replace")
        # Never count a session that the probe itself closed by stopping the server.
        results["shutdown"] = (proc.returncode == 0 and "==== ShutdownGame ====" in
                               final.rpartition("Connected to Steam servers")[2])
        passed = passed and sessions(re.sub(r"\^[0-9]", "", final)) == (args.completed_sessions, True)
    print(json.dumps(results, sort_keys=True))
    return passed and results["shutdown"]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qlds", type=Path, required=True, help="clean Linux SteamCMD app 349090 root")
    parser.add_argument("--arch", required=True, choices=("i686", "x86_64"))
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=28140)
    parser.add_argument("--ticket-timeout", type=int, default=120)
    parser.add_argument("--completed-sessions", type=int, choices=(1, 2), default=1)
    args = parser.parse_args()
    if not 1024 <= args.port <= 65535 or args.ticket_timeout < 10:
        parser.error("use an unprivileged port and allow at least ten seconds")
    try:
        with tempfile.TemporaryDirectory(prefix="ql-stock-") as directory:
            return 0 if run(args, Path(directory).resolve()) else 1
    except (ValueError, OSError, RuntimeError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    raise SystemExit(main())
