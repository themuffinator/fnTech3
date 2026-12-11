#!/usr/bin/env python3
"""Load damaged copies of an American McGee's Alice savegame and classify each.

First a fnTech3 client writes a well-formed save (`savegame faultbase`) on a
level (`garden1`) with the retail game module. An Alice save is three engine/
module files under `base/save/config_<name>.{ssv,sav,spv}` plus a `.tga`
saveshot (docs/fntech3/2026-09-23-alice-savegames.md). From it this writes
damaged variants and loads each with `loadgame faultcase` in a fresh process
and isolated home:

  ssv-empty              0-byte .ssv
  ssv-short-header       100-byte .ssv (half of the 200-byte header)
  ssv-missing            .ssv absent while .sav/.spv exist
  ssv-map-traversal      .ssv header names "../../evil"
  ssv-map-missing        .ssv header names "nosuchmap"
  ssv-map-dollar         .ssv header names "garden1$bad"
  ssv-map-colon          .ssv header names "c:garden1"
  ssv-areas-mismatch     portal block claims numAreas = 999
  ssv-areas-negative     portal block claims numAreas = -1
  ssv-areas-huge         portal block claims numAreas = 2147483647
  ssv-portals-truncated  portal block ends halfway through the area counts
  sav-empty              0-byte .sav
  sav-short-header       12-byte .sav
  sav-bad-magic          .sav magic changed from ALIC
  sav-bad-version        .sav version changed to 999
  sav-missing            .sav absent while .ssv/.spv exist
  spv-empty              0-byte .spv
  spv-bad-magic          .spv magic changed from ALIC
  spv-missing            .spv absent while .ssv/.sav exist
  name-traversal         `loadgame ../faultcase` refused as Bad savedir
  fuzz-ssv-SEED-NNN      (--fuzz) 1-16 seeded byte changes inside .ssv

Each load ends in one of: `loaded`, `rejected`, `crashed`, `faulted`, or `hung`.
`crashed`, `faulted`, and `hung` fail. Windows only: windowed on unswitched
private desktops, sound/mouse/joystick off, console commands only.
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import random
import re
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from windows_private_process import WindowsPrivateProcess  # noqa: E402

GAME = 'base'
HEADER_BYTES = 200
MAP_OFFSET = 0x48
MAP_BYTES = 64
OUTCOMES = ('loaded', 'rejected', 'crashed', 'faulted', 'hung')
FAULT = 'Unhandled exception caught'
REJECT = re.compile(
    r'^(?:ERROR: .*|Savegame not found\.|Bad savedir\.|Couldn\'t read .*|'
    r'Can\'t find map .*|dialog "" "" "loadbrokengame .*|'
    r'Invalid save game.*|Archive .*|.*numareaportals differs.*|'
    r'.*area portals are cut short.*)$',
    re.M,
)
LOADED = 'SAVE_FAULT_ALIVE'
SPAWNED = re.compile(r'Alice level read back from|CL_FirstSnapshot', re.M)


def patch_bytes(data, offset, payload):
    buf = bytearray(data)
    buf[offset:offset + len(payload)] = payload
    return bytes(buf)


def patch_map_name(ssv, name):
    raw = name.encode('ascii')[:MAP_BYTES]
    padded = raw + b'\x00' * (MAP_BYTES - len(raw))
    return patch_bytes(ssv, MAP_OFFSET, padded)


def variants(ssv, sav, spv, fuzz, seed):
    out = {}
    # Engine-owned .ssv header and area portal block
    out['ssv-empty'] = (b'', sav, spv, 'faultcase', 'rejected')
    out['ssv-short-header'] = (ssv[:100], sav, spv, 'faultcase', 'rejected')
    out['ssv-missing'] = (None, sav, spv, 'faultcase', 'rejected')
    out['ssv-map-traversal'] = (patch_map_name(ssv, '../../evil'), sav, spv, 'faultcase', 'rejected')
    out['ssv-map-missing'] = (patch_map_name(ssv, 'nosuchmap_xyz'), sav, spv, 'faultcase', 'rejected')
    out['ssv-map-dollar'] = (patch_map_name(ssv, 'garden1$bad'), sav, spv, 'faultcase', 'rejected')
    out['ssv-map-colon'] = (patch_map_name(ssv, 'c:garden1'), sav, spv, 'faultcase', 'rejected')
    out['ssv-areas-mismatch'] = (patch_bytes(ssv, HEADER_BYTES, struct.pack('<i', 999)), sav, spv, 'faultcase', 'rejected')
    out['ssv-areas-negative'] = (patch_bytes(ssv, HEADER_BYTES, struct.pack('<i', -1)), sav, spv, 'faultcase', 'rejected')
    out['ssv-areas-huge'] = (patch_bytes(ssv, HEADER_BYTES, struct.pack('<i', 0x7fffffff)), sav, spv, 'faultcase', 'rejected')
    portal_tail = max(HEADER_BYTES + 4, HEADER_BYTES + (len(ssv) - HEADER_BYTES) // 2)
    out['ssv-portals-truncated'] = (ssv[:portal_tail], sav, spv, 'faultcase', 'rejected')

    # Game-module .sav level archive (validated via LevelArchiveValid before spawn)
    out['sav-empty'] = (ssv, b'', spv, 'faultcase', 'rejected')
    out['sav-short-header'] = (ssv, sav[:12], spv, 'faultcase', 'rejected')
    out['sav-bad-magic'] = (ssv, b'XXXX' + sav[4:], spv, 'faultcase', 'rejected')
    out['sav-bad-version'] = (ssv, patch_bytes(sav, 4, struct.pack('<i', 999)), spv, 'faultcase', 'rejected')
    out['sav-missing'] = (ssv, None, spv, 'faultcase', 'rejected')

    # Game-module .spv persistent archive
    out['spv-empty'] = (ssv, sav, b'', 'faultcase', 'loaded-or-rejected')
    out['spv-bad-magic'] = (ssv, sav, b'XXXX' + spv[4:], 'faultcase', 'loaded-or-rejected')
    out['spv-missing'] = (ssv, sav, None, 'faultcase', 'loaded-or-rejected')

    # Path traversal in loadgame argument
    out['name-traversal'] = (ssv, sav, spv, '../faultcase', 'rejected')

    # Seeded fuzzing of engine-parsed .ssv bytes
    rng = random.Random(seed)
    for n in range(fuzz):
        buf = bytearray(ssv)
        for _ in range(rng.randint(1, 16)):
            buf[rng.randrange(len(buf))] = rng.randrange(256)
        out[f'fuzz-ssv-{seed}-{n:03d}'] = (bytes(buf), sav, spv, 'faultcase', 'loaded-or-rejected')
    return out


def settings(installation, home):
    return dict(
        com_gameProfile='alice',
        fs_basepath=str(installation),
        fs_homepath=str(home),
        fs_game='',
        fs_cdpath='',
        r_fullscreen='0',
        r_mode='-1',
        r_customWidth='640',
        r_customHeight='480',
        in_mouse='0',
        in_joystick='0',
        in_nograb='1',
        s_initsound='0',
        com_steamIntegration='0',
        fs_skipWorkshop='1',
        cl_webuiEnable='0',
        cl_renderer='glx',
        logfile='4',
        net_ip='127.0.0.1',
        net_port='0',
        net_enabled='1',
        developer='1',
        sv_errorExit='0',
    )


def launch(client, installation, home, script, output, name, limit):
    game = home / GAME
    game.mkdir(parents=True, exist_ok=True)
    (game / 'probe.cfg').write_text(script, encoding='latin1')
    command = [str(client)]
    for k, v in settings(installation, home).items():
        command += ['+set', k, v]
    command += ['+exec', 'probe.cfg']
    log = game / 'qconsole.log'
    read = lambda: log.read_text(encoding='latin1', errors='replace') if log.exists() else ''
    process = WindowsPrivateProcess(command, client.parent, output / f'{name}-stdout.log')
    begin = time.monotonic()
    rejected_at, alive_after = None, False
    try:
        while process.poll() is None and time.monotonic() - begin < limit:
            text = read()
            if rejected_at is None and REJECT.search(text):
                rejected_at = time.monotonic()
            if rejected_at is not None and time.monotonic() - rejected_at >= 2.0:
                alive_after = process.poll() is None
                break
            time.sleep(0.1)
        forced = process.poll() is None
        code = process.poll()
    finally:
        try:
            process.close()
        except subprocess.TimeoutExpired:
            process.wait(60)
            process.close()
    text = read()
    (output / f'{name}-console.log').write_text(text, encoding='utf-8')
    return command, text, forced, alive_after, code, round(time.monotonic() - begin, 2)


def make_base(client, installation, output, map_name):
    home = output / 'base-home'
    # A gamemap transition writes config_current.spv so savegame copies all
    # three files (.ssv, .sav and .spv) for the fault variants below.
    script = (
        f'devmap {map_name}\n'
        'wait 2000\n'
        f'gamemap {map_name}\n'
        'wait 3000\n'
        'skipcinematic\n'
        'wait 1500\n'
        'savegame faultbase\n'
        'wait 1500\n'
        'quit\n'
    )
    command, text, _, _, code, seconds = launch(client, installation, home, script, output, 'base', 120)
    save_dir = home / GAME / 'save'
    ssv = save_dir / 'config_faultbase.ssv'
    sav = save_dir / 'config_faultbase.sav'
    spv = save_dir / 'config_faultbase.spv'
    if not (ssv.is_file() and sav.is_file() and spv.is_file()):
        raise SystemExit(f'base save incomplete (exit {code}); see {output / "base-console.log"}')
    return ssv.read_bytes(), sav.read_bytes(), spv.read_bytes(), dict(
        command=command, exitCode=code, seconds=seconds,
        ssvBytes=ssv.stat().st_size, savBytes=sav.stat().st_size, spvBytes=spv.stat().st_size,
    )


def run_case(client, installation, output, name, ssv, sav, spv, load_arg, expected):
    home = output / f'{name}-home'
    save_dir = home / GAME / 'save'
    save_dir.mkdir(parents=True, exist_ok=True)
    written = []
    for ext, blob in (('ssv', ssv), ('sav', sav), ('spv', spv)):
        if blob is not None:
            p = save_dir / f'config_faultcase.{ext}'
            p.write_bytes(blob)
            written.append(p)
    # Wait briefly past client startup, attempt loadgame, then verify engine is
    # still responsive (or quit cleanly after load).
    script = (
        'wait 1500\n'
        f'loadgame {load_arg}\n'
        'wait 3000\n'
        f'echo {LOADED}\n'
        'wait 500\n'
        'quit\n'
    )
    _, text, forced, alive_after, code, seconds = launch(client, installation, home, script, output, name, 60)
    for p in written:
        if p.exists():
            p.unlink()
    rejects = REJECT.findall(text)
    if FAULT in text:
        outcome = 'faulted'
    elif not forced and code not in (0, None):
        outcome = 'crashed'
    elif rejects and (alive_after or code == 0):
        outcome = 'rejected'
    elif code == 0 and LOADED in text and SPAWNED.search(text):
        outcome = 'loaded'
    elif code == 0 and LOADED in text and rejects:
        outcome = 'rejected'
    elif code == 0 and LOADED in text:
        # loadgame returned silently or showed dialog without error text; check for dialog/invalid
        outcome = 'rejected'
    else:
        outcome = 'hung'
    ok = outcome in ('rejected', 'loaded') and (expected == 'loaded-or-rejected' or outcome == expected)
    return dict(
        outcome=outcome,
        expected=expected,
        matched=ok,
        exitCode=code,
        forcedTermination=forced,
        elapsedSeconds=seconds,
        messages=rejects[:3],
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--client', type=Path, required=True)
    parser.add_argument('--installation', type=Path, required=True)
    parser.add_argument('--map', default='garden1')
    parser.add_argument('--fuzz', type=int, default=12)
    parser.add_argument('--seed', type=int, default=20261211)
    parser.add_argument('--only', help='comma-separated variant names')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if os.name != 'nt':
        parser.error('This probe requires the Windows private-desktop harness')
    client, installation = args.client.resolve(strict=True), args.installation.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)

    ssv, sav, spv, base_info = make_base(client, installation, output, args.map)
    cases = variants(ssv, sav, spv, args.fuzz, args.seed)
    if args.only:
        cases = {k: cases[k] for k in args.only.split(',')}

    rows = {}
    for name, (v_ssv, v_sav, v_spv, load_arg, expected) in cases.items():
        rows[name] = run_case(client, installation, output, name, v_ssv, v_sav, v_spv, load_arg, expected)
        print(f"{name:24s} {rows[name]['outcome']:10s} expected={expected} msgs={rows[name]['messages'][:1]}", flush=True)

    outcomes = {o: sum(r['outcome'] == o for r in rows.values()) for o in OUTCOMES}
    passed = not any(outcomes[o] for o in ('crashed', 'faulted', 'hung')) and all(r['matched'] for r in rows.values())
    report = dict(
        profile='alice',
        map=args.map,
        base=base_info,
        clientSha256=hashlib.sha256(client.read_bytes()).hexdigest(),
        fuzz=dict(count=args.fuzz, seed=args.seed),
        outcomes=outcomes,
        passed=passed,
        variants=rows,
        sourceCommit=subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True,
                                    capture_output=True).stdout.strip(),
    )
    (output / 'result.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(outcomes))
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
