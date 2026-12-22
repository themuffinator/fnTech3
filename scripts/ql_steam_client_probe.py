# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise a local protocol-91 client without displaying a window or printing player data."""
from __future__ import annotations

import argparse
import ipaddress
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time
import zipfile

if __package__:
    from .ql_linux_steam_probe import check_image, runtime, stage_client_package
else:
    from ql_linux_steam_probe import check_image, runtime, stage_client_package


TICKET = re.compile(
    r"^Steam client ticket: signed=([01]) held=([01]) issued=([01]) "
    r"retail=([01]) pure=([01]) active=([01]) time=(\d+)$", re.MULTILINE)


def endpoint(value: str) -> str:
    host, _, port = value.rpartition(":")
    ip = ipaddress.IPv4Address(host)
    if not (ip.is_loopback or any(ip in ipaddress.ip_network(block)
            for block in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"))):
        raise ValueError("use a loopback or private test server")
    if not port.isascii() or not port.isdecimal() or not 1024 <= int(port) <= 65535:
        raise ValueError("use an unprivileged server port")
    return f"{ip}:{int(port)}"


def report(text: str, attempts: int) -> dict:
    # The issuing Steam user and the validating GameServer have separate
    # callbacks. Only report what this process actually saw.
    text = re.sub(r"\^[0-9]", "", text)
    runs = re.split(r"^QL steam check start[ \t]*$", text, flags=re.MULTILINE)[1:]
    passes = 0
    for run in runs:
        since = last = None
        for fields in TICKET.findall(run):
            tick = int(fields[-1])
            if fields[:-1] != ("1",) * 6:
                since = last = None
                continue
            if last is None or tick <= last:
                since = tick
            last = tick
        if since is not None and last - since >= 8000:
            passes += 1
    # Return a fixed category, never the raw server-supplied message.
    refusals = {
        "missing_ticket": ("No Steam auth token.",),
        "server_auth_unavailable": ("Steam authentication is unavailable",),
        "ticket_rejected": ("Failed to verify Steam auth token",
                            "Failed to authenticate with Steam", "Platform authentication failed"),
        "ticket_issuance_failed": ("Steam could not issue the client ticket",),
        "validation_timeout": ("Platform authentication timed out",),
        "pure_rejected": ("Cannot validate pure client", "Unpure client detected",
                          "pure server does not accept the pinned package",
                          "Cannot load the local FnQL-game UI", "Pure server did not accept",
                          "this pure server does not accept the FnQL-game package"),
    }
    reason = next((key for key, messages in refusals.items()
                   if any(message in text for message in messages)), None)
    return {
        "signed_in": "client logged on: yes" in text,
        "issued": len(runs) == attempts and all(
            "Steam issued the client session ticket." in run for run in runs),
        "pure_play": passes == len(runs) == attempts,
        "missing_ticket": reason == "missing_ticket",
        "refused": reason is not None,
        "refusal": reason,
    }


def check_win32(path: Path, *, dll: bool) -> None:
    with path.open("rb") as stream:
        dos = stream.read(64)
        if len(dos) != 64 or not dos.startswith(b"MZ"):
            raise ValueError("expected a Windows image")
        stream.seek(int.from_bytes(dos[60:], "little"))
        header = stream.read(26)
    if (len(header) != 26 or header[:6] != b"PE\0\0\x4c\x01" or header[24:] != b"\x0b\x01"
            or bool(int.from_bytes(header[22:24], "little") & 0x2000) != dll):
        raise ValueError("expected a Win32 x86 engine and provider")


def stage_linux(args: argparse.Namespace, base: Path, env: dict[str, str]) -> Path:
    if not args.qlds or not args.client_package:
        raise ValueError("Linux needs --qlds and --client-package")
    arch = args.arch
    api, _ = runtime(args.qlds, arch)
    check_image(args.engine, arch, executable=True)
    check_image(args.provider, arch)
    stage_client_package(args.client_package, base, arch)
    paths = [str(api.parent)]
    cef = args.engine.parent / "cef"
    if (cef / "libcef.so").is_file():
        paths.append(str(cef))
    if env.get("LD_LIBRARY_PATH"):
        paths.append(env["LD_LIBRARY_PATH"])
    env["LD_LIBRARY_PATH"] = os.pathsep.join(paths)
    return args.qlds


def run(args: argparse.Namespace, home: Path) -> bool:
    address = endpoint(args.server)
    base = home / "baseq3"
    base.mkdir()
    env = dict(os.environ, FNQL_HEADLESS="2", FNTECH3_HEADLESS="2")
    windows = args.arch == "win32"
    if windows != (os.name == "nt") or (not windows and not sys.platform.startswith("linux")):
        raise ValueError("run the client on its own operating system")
    if not args.engine.is_file() or not args.provider.is_file() or not args.retail.is_dir():
        raise ValueError("expected an engine file, a provider file and a retail directory")
    for path in (args.engine, args.provider, args.retail):
        if not path.is_absolute() or not path.exists():
            raise ValueError("supply absolute paths to the engine, provider and retail installation")
    if args.engine.name.casefold() not in {
            "win32": {"fnql.exe", "fntech3.exe"}, "i686": {"fnql", "fntech3"},
            "x86_64": {"fnql.x86_64"}}[args.arch]:
        raise ValueError("use the matching engine executable directly")
    if windows:
        check_win32(args.engine, dll=False)
        check_win32(args.provider, dll=True)
    steam = args.retail if windows else stage_linux(args, base, env)
    settings = {
        "com_headless": 2, "com_gameProfile": "quakelive", "fs_homepath": home,
        "fs_basepath": args.retail, "fs_steampath": steam, "com_steamProvider": args.provider,
        "com_steamLoginPrompt": 0, "com_steamRepairActiveProcess": 0, "logfile": 2,
        "developer": 1, "sv_master": 0, "net_enabled": 1, "net_port": args.client_port,
        "r_fullscreen": 0, "r_mode": -1, "r_customwidth": 960, "r_customheight": 540,
        "s_initsound": 0, "cl_allowDownload": 0, "com_maxfps": 60,
    }
    for vm in ("game", "cgame", "ui"):
        settings[f"vm_{vm}Provider"] = "retail" if windows else "fnql"
    attempts = 2 if args.reconnect else 1
    commands = ["steam_status"]
    for visit in range(attempts):
        commands.extend(("echo QL steam check start", f"connect {address}"))
        # Leave room after the first eight seconds for a server map change.
        samples = 15 if visit == 0 else 9
        commands.extend(["wait 120", "steam_ticket_status"] * samples)
    commands.append("quit")
    (base / "ql_steam_check.cfg").write_text("\n".join(commands) + "\n", encoding="ascii")
    argv = [str(args.engine)]
    for key, value in settings.items():
        argv.extend(("+set", key, str(value)))
    argv.extend(("+exec", "ql_steam_check.cfg"))
    if len(subprocess.list2cmdline(argv).encode()) >= 1024:
        raise ValueError("shorten the paths to fit the engine startup command line")
    options = {}
    if windows:
        startup = subprocess.STARTUPINFO()
        startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        startup.wShowWindow = subprocess.SW_HIDE
        options.update(startupinfo=startup, creationflags=subprocess.CREATE_NO_WINDOW)
    log = base / "qconsole.log"
    with subprocess.Popen(argv, cwd=home, env=env, stdin=subprocess.DEVNULL,
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **options) as proc:
        try:
            deadline = time.monotonic() + 60 * attempts
            while proc.poll() is None and time.monotonic() < deadline:
                time.sleep(0.5)
                if log.exists():
                    status = report(log.read_text(errors="replace"), attempts)
                    if status["refused"] or status["missing_ticket"]:
                        break
        finally:
            stopped = proc.poll() is None
            if stopped:
                proc.terminate()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
    result = report(log.read_text(errors="replace") if log.exists() else "", attempts)
    result["shutdown"] = not stopped and proc.returncode == 0
    print(json.dumps(result, sort_keys=True))
    return (all(result[key] for key in ("signed_in", "issued", "pure_play", "shutdown"))
            and not result["missing_ticket"] and not result["refused"])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("engine", "provider", "retail"):
        parser.add_argument(f"--{name}", required=True, type=Path)
    parser.add_argument("--arch", required=True, choices=("win32", "i686", "x86_64"))
    parser.add_argument("--server", required=True, help="private IPv4 address and port")
    parser.add_argument("--client-port", type=int, default=27991)
    parser.add_argument("--reconnect", action="store_true")
    parser.add_argument("--qlds", type=Path, help="Linux Steam runtime root")
    parser.add_argument("--client-package", type=Path, help="native Linux FnQL-game package")
    args = parser.parse_args()
    if not 1024 <= args.client_port <= 65535:
        parser.error("use an unprivileged client port")
    try:
        with tempfile.TemporaryDirectory(prefix="ql-client-") as folder:
            return 0 if run(args, Path(folder)) else 1
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    raise SystemExit(main())
