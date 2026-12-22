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

    def test_live_gate_requires_callback_and_the_same_players_ticket(self):
        log = ("Steam provider: active\ngame server logged on: yes\n"
               '"sv_steamServerState" is:"connected^7"\n'
               "Platform authentication validated client 3.\nClientBegin: 1\n")
        self.assertTrue(steam.report(log)["connected"])
        self.assertFalse(steam.report(log)["ticket"])
        self.assertTrue(steam.report(log + "ClientBegin: 3\n")["ticket"])
        lost = steam.report(log + "Steam provider: active\ngame server logged on: no\n")
        self.assertFalse(lost["connected"])
        self.assertFalse(lost["logged_on"])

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
