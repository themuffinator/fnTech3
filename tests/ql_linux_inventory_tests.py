# SPDX-License-Identifier: GPL-2.0-or-later
"""Synthetic fixtures for the offline Linux Quake Live inventory."""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from scripts import ql_linux_inventory as inventory
from scripts import ql_linux_steam_probe as steam
from scripts import ql_steam_client_probe as client_probe
from scripts import ql_retail_join_probe as retail_probe
from scripts import ql_stock_server_probe as stock_probe


def elf(bits: int, kind: int = 3) -> bytes:
    header = bytearray(52 if bits == 32 else 64)
    header[:7] = b"\x7fELF" + bytes((1 if bits == 32 else 2, 1, 1))
    struct.pack_into("<HHI", header, 16, kind, 3 if bits == 32 else 62, 1)
    struct.pack_into("<H", header, 40 if bits == 32 else 52, len(header))
    return bytes(header)


def write_pak(root: Path, x64: bytes = elf(64)) -> None:
    (root / "baseq3").mkdir(exist_ok=True)
    with zipfile.ZipFile(root / "baseq3/bin.pk3", "w") as pak:
        pak.writestr("qagamei386.so", elf(32))
        pak.writestr("qagamex64.so", x64, compress_type=zipfile.ZIP_DEFLATED)


class LinuxInventoryTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name) / "private install"
        (self.root / "linux64").mkdir(parents=True)
        (self.root / "qzeroded.x86").write_bytes(elf(32, 2))
        (self.root / "qzeroded.x64").write_bytes(elf(64, 2))
        (self.root / "libsteam_api.so").write_bytes(elf(32))
        (self.root / "linux64/libsteam_api.so").write_bytes(elf(64))
        write_pak(self.root)

    def run_cli(self, *args, expected=0):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(inventory.main(list(map(str, args))), expected)
        self.assertNotIn("private install", output.getvalue())
        return json.loads(output.getvalue())

    def test_runtime_requires_both_libraries_for_the_selected_process(self):
        for arch, folder, bits in (("i686", self.root, 32),
                                   ("x86_64", self.root / "linux64", 64)):
            with self.subTest(arch=arch):
                with self.assertRaises(ValueError):
                    steam.runtime(self.root, arch)
                client = folder / "steamclient.so"
                client.write_bytes(elf(96 - bits))
                with self.assertRaisesRegex(ValueError, "architecture"):
                    steam.runtime(self.root, arch)
                client.write_bytes(elf(bits))
                self.assertEqual(steam.runtime(self.root, arch),
                                 ((folder / "libsteam_api.so").resolve(), client.resolve()))
        with self.assertRaises(ValueError):
            steam.runtime(self.root, "aarch64")

    def test_client_package_must_contain_exactly_one_matching_native_pair(self):
        path = self.root / "client.pk3"
        stage = self.root / "stage"
        for arch, suffix, bits in (("i686", "i386", 32), ("x86_64", "x86_64", 64)):
            with zipfile.ZipFile(path, "w", compression=zipfile.ZIP_DEFLATED) as package:
                for module in ("ui", "cgame"):
                    package.writestr(f"fnql_{module}{suffix}.so", elf(bits))
            self.assertEqual(steam.stage_client_package(path, stage, arch), arch)
            self.assertEqual((stage / "fnql_game_client.pk3").read_bytes(), path.read_bytes())
            with self.assertRaises(ValueError):
                steam.stage_client_package(path, stage, "i686" if bits == 64 else "x86_64")
        with zipfile.ZipFile(path, "a") as package:
            package.writestr("autoexec.cfg", "echo unexpected")
        with self.assertRaises(ValueError):
            steam.stage_client_package(path, stage)
        with zipfile.ZipFile(path, "w") as package:
            package.writestr("fnql_cgamei386.so", elf(32))
            package.writestr("fnql_uii386.so", elf(64))
        with self.assertRaises(ValueError):
            steam.stage_client_package(path, stage)

    def test_loader_shadow_must_be_the_same_game_module(self):
        module = self.root / "fnql_qagamex86_64.so"
        module.write_bytes(elf(64))
        shadow = self.root / ".tmp" / "native" / "copy" / module.name
        shadow.parent.mkdir(parents=True)
        shadow.write_bytes(elf(64))
        self.assertTrue(steam.game_mapped({module}, module, self.root))
        self.assertTrue(steam.game_mapped({shadow}, module, self.root))
        shadow.write_bytes(elf(32))
        self.assertFalse(steam.game_mapped({shadow}, module, self.root))
        other = self.root / "linux64" / module.name
        other.write_bytes(elf(64))
        self.assertFalse(steam.game_mapped({other}, module, self.root))

    def test_live_gate_requires_callback_and_the_same_players_ticket(self):
        log = ("Steam provider: active\ngame server logged on: yes\n"
               '"sv_steamServerState" is:"connected^7"\n'
               "Platform authentication validated client 3.\nClientBegin: 1\n")
        self.assertTrue(steam.report(log)["connected"])
        self.assertFalse(steam.report(log)["ticket"])
        # Neither a historic slot number nor a game log proves that its
        # current occupant is active and still holds a validated ticket.
        self.assertFalse(steam.report(log + "ClientBegin: 3\n")["ticket"])
        snapshot = ("Steam auth state: secure=1 ready=1 time=10203\n"
                    "Steam auth slot=3 start=21 validated=1 active=1 pure=1\n"
                    "Steam auth end.\n")
        self.assertTrue(steam.report(log + snapshot)["ticket"])
        self.assertFalse(steam.report(log + snapshot + "Steam provider: active\n")["ticket"])
        for field in ("secure", "ready", "validated", "active", "pure"):
            with self.subTest(field=field):
                incomplete = snapshot.replace(field + "=1", field + "=0")
                self.assertFalse(steam.report(log + snapshot + incomplete)["ticket"])
        self.assertFalse(steam.report(log + snapshot.split("Steam auth end")[0])["ticket"])
        self.assertTrue(steam.report(log + snapshot + "Going to CS_ZOMBIE\n")["disconnect"])
        lost = steam.report(log + "Steam provider: active\ngame server logged on: no\n")
        self.assertFalse(lost["connected"])
        self.assertFalse(lost["logged_on"])

    def test_ticket_window_needs_fresh_continuous_samples_of_one_session(self):
        window = steam.TicketWindow()
        self.assertFalse(window.observe(100, {(3, 1)}, 0.0))
        self.assertFalse(window.observe(4100, {(3, 1)}, 4.0))
        self.assertFalse(window.observe(8100, {(3, 2)}, 8.0))
        self.assertFalse(window.observe(10100, set(), 10.0))
        self.assertFalse(window.observe(18100, {(3, 2)}, 18.0))
        self.assertFalse(window.observe(18100, {(3, 2)}, 26.0))
        self.assertFalse(window.observe(27100, {(3, 2)}, 27.0))
        self.assertTrue(window.observe(34100, {(3, 2), (4, 3)}, 34.0))
        self.assertFalse(window.observe(100, {(3, 2)}, 42.0))
        old = "Steam auth ended slot=3 start=1 validated=1\n"
        denied = "Steam auth ended slot=3 start=2 validated=0\n"
        released = "Steam auth ended slot=3 start=2 validated=1\n"
        self.assertEqual(window.completed(old + denied), 0)
        self.assertEqual(window.completed(old + released + released), 1)
        self.assertEqual(window.completed("^5" + released), 1)

    def test_map_change_requires_the_original_session_on_the_new_map(self):
        status = 'Steam provider: active\n"mapname" is:"bloodrun^7"\n'
        self.assertTrue(steam.report(status, "bloodrun")["map"])
        self.assertFalse(steam.report(status)["map"])
        window = steam.TicketWindow()
        first, second = (3, 10), (3, 40)
        first_end = "Steam auth ended slot=3 start=10 validated=1\n"
        second_end = "Steam auth ended slot=3 start=40 validated=1\n"
        window.observe(1000, {first}, 1.0)
        self.assertTrue(window.observe(10000, {first, second}, 10.0))
        window.change_map()
        self.assertEqual(window.before_change, {first})
        self.assertFalse(window.observe(12000, {first}, 12.0))
        window.observe_new_map({second})
        self.assertFalse(window.carried)
        self.assertEqual(window.completed(first_end), 0)
        window.observe_new_map({first})
        self.assertEqual(window.carried, {first})
        window.observe(15000, {second}, 15.0)
        window.observe(24000, {second}, 24.0)
        self.assertEqual(window.completed(second_end), 0)
        self.assertEqual(window.completed(first_end + second_end), 2)

    def test_client_gate_checks_every_connection_and_the_last_sample(self):
        login = "Steam provider: active\nclient logged on: yes\n"
        start = "QL steam check start\n"
        issue = "Steam issued the client session ticket.\n"
        sample = "Steam client ticket: signed=1 held=1 issued=1 retail=1 pure=1 active=1 time="
        match = start + issue + sample + "100\n" + sample + "8100\n"
        self.assertTrue(client_probe.report(login + match * 2, 2)["pure_play"])
        self.assertFalse(client_probe.report(login + match, 2)["pure_play"])
        self.assertFalse(client_probe.report(login + match + start, 2)["issued"])
        self.assertFalse(client_probe.report(login + match.replace("8100", "8099"), 1)["pure_play"])
        for flag in ("signed", "held", "issued", "retail", "pure", "active"):
            late = sample.replace(flag + "=1", flag + "=0") + "9000\n"
            self.assertFalse(client_probe.report(login + match + late, 1)["pure_play"])
        rejected = client_probe.report(start + "No Steam auth token.\n", 1)
        self.assertTrue(rejected["missing_ticket"] and rejected["refused"])
        self.assertFalse(rejected["pure_play"] or rejected["issued"])
        self.assertEqual(rejected["refusal"], "missing_ticket")
        for message, kind in (
                ("Steam authentication is unavailable on this server.", "server_auth_unavailable"),
                ("Failed to authenticate with Steam: Auth ticket invalid", "ticket_rejected"),
                ("Failed to verify Steam auth token", "ticket_rejected"),
                ("Platform authentication timed out", "validation_timeout"),
                ("Steam could not issue the client ticket", "ticket_issuance_failed"),
                ("Unpure client detected", "pure_rejected")):
            denied = client_probe.report(start + message + " [private message]", 1)
            self.assertEqual(denied["refusal"], kind)
            self.assertTrue(denied["refused"])
            self.assertNotIn("[private message]", json.dumps(denied))

    def test_retail_commands_never_send_quit_to_the_steam_launcher(self):
        command = retail_probe.steam_command(Path("steam.exe"), self.root, 29998)
        self.assertEqual(command[1:3], ["-applaunch", "282440"])
        self.assertNotIn("+quit", command)
        self.assertNotIn("quit", command)
        self.assertEqual(command[-2:], ["+exec", f"{self.root.name}.cfg"])
        config = retail_probe.client_config("127.0.0.1:29999").splitlines()
        self.assertEqual(config.count("connect 127.0.0.1:29999"), 2)
        self.assertEqual(config.count("disconnect"), 2)
        self.assertEqual(config[-1], "quit")
        with self.assertRaises(ValueError):
            retail_probe.client_config("127.0.0.1:29999\nquit")

    def test_win32_client_requires_matching_pe32_engine_and_provider(self):
        path = self.root / "image"
        image = bytearray(90)
        image[:2] = b"MZ"
        struct.pack_into("<I4sH", image, 60, 64, b"PE\0\0", 0x14C)
        struct.pack_into("<H", image, 88, 0x10B)
        path.write_bytes(image)
        client_probe.check_win32(path, dll=False)
        with self.assertRaises(ValueError):
            client_probe.check_win32(path, dll=True)
        struct.pack_into("<H", image, 86, 0x2000)
        path.write_bytes(image)
        client_probe.check_win32(path, dll=True)
        struct.pack_into("<H", image, 68, 0x8664)
        path.write_bytes(image)
        with self.assertRaises(ValueError):
            client_probe.check_win32(path, dll=True)

    def test_stock_depot_requires_the_recorded_executables_and_api(self):
        reference = self.root / "reference.json"
        observed = inventory.inventory(self.root, server=True)
        reference.write_text(json.dumps({"sources": {"qlds": observed}}), encoding="utf-8")
        with patch.object(stock_probe, "REFERENCE", reference):
            self.assertEqual(stock_probe.check_depot(self.root), observed["files"])
            for name in ("qzeroded.x86", "qzeroded.x64", "libsteam_api.so",
                         "linux64/libsteam_api.so", "baseq3/bin.pk3"):
                with self.subTest(name=name):
                    path = self.root / name
                    original = path.read_bytes()
                    path.write_bytes(original + b"changed")
                    with self.assertRaises(ValueError):
                        stock_probe.check_depot(self.root)
                    path.write_bytes(original)

    def test_stock_sessions_match_each_start_to_active_play_and_release(self):
        begin = "Called BeginAuthSession on steam id 123, got response 0\n"
        active = "Going from CS_PRIMED to CS_ACTIVE for test player\n"
        end = "Called EndAuthSession on steam id 123\n"
        complete = begin + active + end
        self.assertEqual(stock_probe.sessions(complete * 2), (2, True))
        for bad in (begin, begin + active, active + end, begin + end, end, active,
                    begin + complete, begin + active * 2 + end,
                    begin.replace("response 0", "response 1") + active + end,
                    begin + active + end.replace("123", "456")):
            with self.subTest(bad=bad):
                self.assertEqual(stock_probe.sessions(bad), (0, False))
        self.assertEqual(stock_probe.sessions(complete + complete.replace("123", "456")),
                         (1, False))
        self.assertEqual(stock_probe.sessions("No Steam auth token.\n"), (0, True))
        report = stock_probe.report(complete * 2)
        self.assertEqual(report["completed_sessions"], 2)
        self.assertNotIn("123", json.dumps(report))
        self.assertNotIn("test player", json.dumps(report))

    def test_stock_server_requires_current_pure_unlisted_state(self):
        startup = ('Connected to Steam servers\n"sv_master" is:"^20"\n'
                   '"sv_pure" is:"1"\n"mapname" is:"campgrounds"\n')
        state = stock_probe.report(startup)
        for key in ("connected", "pure", "unlisted", "map"):
            self.assertTrue(state[key])
        self.assertEqual(state["completed_sessions"], 0)
        for partial in ('"mapname" is:"camp', '"sv_pure" is:"', '"sv_master" is:"',
                        "Called BeginAuthSession on steam id 12"):
            self.assertEqual(stock_probe.report(startup + partial), state)
        changed = stock_probe.report(startup + '"sv_master" is:"1"\n"sv_pure" is:"0"\n'
                                     '"mapname" is:"bloodrun"\nDisconnected from Steam servers\n')
        for key in ("connected", "pure", "unlisted", "map"):
            self.assertFalse(changed[key])

    def test_client_gate_accepts_only_a_local_numeric_endpoint(self):
        for address in ("127.0.0.1:27960", "10.0.1.2:27960", "172.24.0.3:28280"):
            self.assertEqual(client_probe.endpoint(address), address)
        for address in ("0.0.0.0:27960", "8.8.8.8:27960", "127.0.0.1:0",
                        "127.0.0.1:65536", "localhost:27960", "127.0.0.1:27960\nquit"):
            with self.assertRaises(ValueError):
                client_probe.endpoint(address)


    def test_dual_arch_depot_only_reads_named_files_and_is_repeatable(self):
        report = self.run_cli("--qlds", self.root)
        (self.root / "server.cfg").write_text("private")
        self.assertEqual(report, self.run_cli("--qlds", self.root))
        files = report["sources"]["qlds"]["files"]
        self.assertEqual(files["libsteam_api.so"]["arch"], "i686")
        self.assertEqual(files["linux64/libsteam_api.so"]["arch"], "x86_64")
        self.assertEqual(files["baseq3/bin.pk3/qagamex64.so"]["sha256"],
                         hashlib.sha256(elf(64)).hexdigest())
        self.assertNotIn("same_module_bytes", report)
        self.assertNotIn("server.cfg", files)

    def test_retail_archive_alone_and_valid_but_distinct_modules(self):
        desktop = self.root.parent / "desktop"
        desktop.mkdir()
        write_pak(desktop, elf(64) + b"different build")
        report = self.run_cli("--retail", desktop)
        self.assertEqual(list(report["sources"]), ["retail"])
        self.assertNotIn("same_module_bytes", report)
        report = self.run_cli("--retail", desktop, "--qlds", self.root)
        self.assertEqual(report["same_module_bytes"],
                         {"qagamei386.so": True, "qagamex64.so": False})

    def test_missing_files_and_misplaced_api_are_independent_errors(self):
        (self.root / "qzeroded.x86").unlink()
        (self.root / "linux64/libsteam_api.so").write_bytes(elf(32))
        report = self.run_cli("--qlds", self.root, expected=1)
        files = report["sources"]["qlds"]["files"]
        self.assertIn("error", files["qzeroded.x86"])
        self.assertNotIn("error", files["libsteam_api.so"])
        self.assertEqual(files["linux64/libsteam_api.so"]["arch"], "i686")
        self.assertIn("error", files["linux64/libsteam_api.so"])
        self.run_cli("--qlds", self.root / "missing", expected=1)

    def test_bad_class_endianness_machine_version_type_and_truncation(self):
        self.assertIn("error", inventory.inspect_elf(elf(64), "x86_64", executable=True))
        for offset, value in ((4, 1), (5, 2), (6, 0), (16, 2), (18, 183), (20, 0), (52, 0)):
            with self.subTest(offset=offset):
                data = bytearray(elf(64))
                data[offset] = value
                self.assertIn("error", inventory.inspect_elf(data, "x86_64"))
        for data in (b"", b"not ELF" * 10, elf(64)[:-1]):
            self.assertIn("error", inventory.inspect_elf(data, "x86_64"))

    def test_bad_archive_and_ambiguous_member_never_compare_equal(self):
        path = self.root / "baseq3/bin.pk3"
        with zipfile.ZipFile(path, "a") as pak:
            pak.writestr("QAGAMEX64.SO", elf(64))
        report = self.run_cli("--retail", self.root, "--qlds", self.root, expected=1)
        self.assertEqual(report["same_module_bytes"], {"qagamei386.so": True})
        path.write_bytes(b"broken")
        self.run_cli("--retail", self.root, expected=1)

    def test_crc_failure_does_not_discard_the_other_module(self):
        path = self.root / "baseq3/bin.pk3"
        path.write_bytes(path.read_bytes().replace(elf(32), elf(32)[:-1] + b"x", 1))
        result = self.run_cli("--retail", self.root, expected=1)
        files = result["sources"]["retail"]["files"]
        self.assertIn("error", files["baseq3/bin.pk3/qagamei386.so"])
        self.assertNotIn("error", files["baseq3/bin.pk3/qagamex64.so"])

    def test_size_limits_apply_to_loose_and_compressed_files(self):
        write_pak(self.root, elf(64) + bytes(4096))
        (self.root / "qzeroded.x86").write_bytes(elf(32, 2) + bytes(4096))
        with patch.object(inventory, "MAX_BYTES", 1024):
            report = self.run_cli("--qlds", self.root, expected=1)
        files = report["sources"]["qlds"]["files"]
        self.assertIn("error", files["qzeroded.x86"])
        self.assertIn("error", files["baseq3/bin.pk3/qagamex64.so"])

    def test_symlink_cannot_read_past_install_root(self):
        external = self.root.parent / "outside"
        external.write_bytes(elf(64))
        api = self.root / "linux64/libsteam_api.so"
        api.unlink()
        try:
            api.symlink_to(external)
        except OSError:
            self.skipTest("creating symlinks is unavailable")
        report = self.run_cli("--qlds", self.root, expected=1)
        row = report["sources"]["qlds"]["files"]["linux64/libsteam_api.so"]
        self.assertIn("error", row)
        self.assertNotIn("sha256", row)


if __name__ == "__main__":
    unittest.main()
