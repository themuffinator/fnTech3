# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the installed Win32 retail client against an unlisted local test server.

Opt in with FNQL_ALLOW_RETAIL_CLIENT=1. Pair this with the server probe's
--completed-sessions 2 and --map-change. Only the server can attest to
validation of both tickets. Keep raw logs and player details out of reports.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

if __package__:
    from .ql_steam_client_probe import endpoint
else:
    from ql_steam_client_probe import endpoint


def client_config(address: str) -> str:
    target = endpoint(address)
    # Let the server sample the first map, change maps and see the same
    # player enter again. Give the old session time to close before rejoining.
    return (f"connect {target}\nwait 1900\ndisconnect\nwait 160\n"
            f"connect {target}\nwait 1300\ndisconnect\nwait 90\nquit\n")


def steam_command(steam: Path, home: Path, port: int) -> list[str]:
    if not 1024 <= port <= 65535:
        raise ValueError("use an unprivileged client port")
    settings = dict(r_fullscreen=0, r_mode=-1, r_customwidth=960, r_customheight=540,
                    in_mouse=0, in_nograb=1, r_ignorehwgamma=1, com_ignoreCrash=1, cl_allowDownload=0,
                    net_port=port, com_maxfps=60, developer=1, logfile=2, fs_homepath=home)
    command = [str(steam), "-applaunch", "282440"]
    for key, value in settings.items():
        command.extend(("+set", key, str(value)))
    # Steam handles +quit itself. Put all game commands inside the private
    # config file so stopping the game never stops the Steam desktop client.
    command.extend(("+exec", f"{home.name}.cfg"))
    if len(subprocess.list2cmdline(command).encode()) >= 1024:
        raise ValueError("shorten the path to the temporary home")
    return command


def run(args: argparse.Namespace, home: Path) -> bool:
    if sys.platform != "win32" or os.environ.get("FNQL_ALLOW_RETAIL_CLIENT") != "1":
        raise ValueError("requires Windows and explicit FNQL_ALLOW_RETAIL_CLIENT=1")
    import winreg
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam\ActiveProcess") as key:
        if not winreg.QueryValueEx(key, "ActiveUser")[0]:
            raise ValueError("sign in to the Steam desktop client first")
    scripts = args.fnql_game.resolve(strict=True) / "scripts"
    if not all((scripts / name).is_file() for name in ("headless.py", "retail_client_probe.py")):
        raise ValueError("supply a trusted FnQL-game checkout with the retail test harness")
    sys.path.insert(0, str(scripts))
    import headless
    import retail_client_probe as retail

    install = args.retail.resolve(strict=True)
    if not (install / retail.RETAIL_CLIENT).is_file() or not (install / "baseq3/pak00.pk3").is_file():
        raise ValueError("supply the installed Steam copy of Quake Live")
    steam = retail.steam_exe()
    if not headless.retail_client_allowed() or not steam or retail.client_pids():
        raise ValueError("sign in to Steam and close any running Quake Live client first")
    base = home / "baseq3"
    base.mkdir()
    (base / f"{home.name}.cfg").write_text(client_config(args.server), encoding="ascii")
    command = steam_command(steam, home, args.client_port)
    saved = retail.retail_files(install)
    if any(not path.resolve().is_relative_to(install) for path in saved):
        raise ValueError("retail settings must reside inside the installation")
    pid = None
    modules = {"steam_api.dll", "awesomium.dll", "cgamex86.dll", "uix86.dll"}
    log = base / "qconsole.log"
    pure = False
    exited = False
    with headless.RetailWindowHider(retail.RETAIL_CLIENT) as hider:
        try:
            subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=40, check=True, **headless.popen_options())
            started = time.monotonic()
            while time.monotonic() - started < 115:
                time.sleep(0.5)
                clients = retail.client_pids()
                if pid is None:
                    if not clients and time.monotonic() - started < 40:
                        continue
                    if len(clients) != 1:
                        raise RuntimeError("no unique retail client process")
                    pid = next(iter(clients))
                if pid not in clients:
                    exited = True
                    break
                if log.is_file() and not pure:
                    pure = "Connected to a pure server" in log.read_text(errors="replace")
                if pure and modules:
                    modules = {name for name in modules if not retail.loaded_modules(pid, name)}
        finally:
            if pid is not None and pid in retail.client_pids():
                # Only the new client using our disposable home may be stopped.
                if log.is_file() and (install / retail.RETAIL_CLIENT) in retail.loaded_modules(
                        pid, retail.RETAIL_CLIENT):
                    retail.kill_tree(pid)
            deadline = time.monotonic() + 15
            while retail.client_pids() and time.monotonic() < deadline:
                time.sleep(0.5)
            if retail.client_pids():
                raise RuntimeError("retail client still running, cannot restore files safely")
            for path in retail.retail_files(install):
                if (path not in saved and path.name in {"qconsole.log", "profile.pid", "awesomium.log"}
                        and path.resolve().is_relative_to(install)):
                    path.unlink()
            retail.restore_files(saved)
    result = dict(hidden=hider.hidden > 0, modules=not modules, pure_seen=pure, exited=exited,
                  restored=all(path.read_bytes() == data for path, data in saved.items()))
    print(json.dumps(result, sort_keys=True))
    return all(result.values())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, help="private IPv4 address and port")
    parser.add_argument("--retail", required=True, type=Path)
    parser.add_argument("--fnql-game", type=Path, default=Path(__file__).resolve().parents[2] / "FnQL-game")
    parser.add_argument("--client-port", type=int, default=27991)
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory(prefix="ql-retail-") as folder:
            return 0 if run(args, Path(folder)) else 1
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    raise SystemExit(main())
