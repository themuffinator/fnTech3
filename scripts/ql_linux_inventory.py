# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only Linux Quake Live binary inventory for FnQL and fnTech3."""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import struct
import zipfile
import zlib
from pathlib import Path


# Fixed inputs only. An installation may also contain account data, Workshop
# files, operator secrets and untrusted downloads. Never walk the install.
DEPOT_FILES = {
    "qzeroded.x86": "i686",
    "libsteam_api.so": "i686",
    "qzeroded.x64": "x86_64",
    "linux64/libsteam_api.so": "x86_64",
}
PAK = "baseq3/bin.pk3"
MODULES = {"qagamei386.so": "i686", "qagamex64.so": "x86_64"}
MAX_BYTES = 8 * 1024 * 1024  # per loose binary, bin.pk3 or expanded member


def read_file(root: Path, name: str) -> bytes:
    path = (root / name).resolve(strict=True)
    if root not in path.parents or not path.is_file():
        raise ValueError("not a regular file within the installation")
    with path.open("rb") as stream:
        data = stream.read(MAX_BYTES + 1)
    if len(data) > MAX_BYTES:
        raise ValueError("file too large")
    return data


def fingerprint(data: bytes) -> dict:
    return {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}


def inspect_elf(data: bytes, expected: str, *, executable: bool = False) -> dict:
    """Check the ELF header only. Never run ldd or load an inspected object."""
    result = {"expected": expected, **fingerprint(data)}
    if len(data) < 52 or data[:4] != b"\x7fELF" or data[5:7] != b"\x01\x01":
        return {**result, "error": "expected a little-endian ELF header"}
    kind, machine, version = struct.unpack_from("<HHI", data, 16)
    elf_class = data[4]
    arch = {(1, 3): "i686", (2, 62): "x86_64", (2, 183): "aarch64"}.get(
        (elf_class, machine), "unknown"
    )
    result.update(arch=arch, elf_class=elf_class, machine=machine, elf_type=kind)
    size = {1: 52, 2: 64}.get(elf_class)
    # e_ehsize is the first of the six halfwords at the end of either header.
    if (not size or len(data) < size or version != 1
            or struct.unpack_from("<H", data, size - 12)[0] != size):
        result["error"] = "invalid ELF header"
    elif arch != expected:
        result["error"] = "wrong ELF architecture"
    # Both qzeroded images in build 1168250 are ET_EXEC. Flag a future PIE
    # build for review rather than accepting a shared library in its place.
    elif kind != (2 if executable else 3):
        result["error"] = "wrong ELF type"
    return result


def read_module(pak: zipfile.ZipFile, name: str) -> bytes:
    matches = [entry for entry in pak.infolist() if entry.filename.casefold() == name.casefold()]
    if len(matches) != 1 or matches[0].orig_filename != name:
        raise ValueError("missing, misnamed or ambiguous module")
    entry = matches[0]
    if entry.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
        raise ValueError("unsupported compression")
    if entry.file_size > MAX_BYTES:
        raise ValueError("module too large")
    with pak.open(entry) as stream:
        data = stream.read(MAX_BYTES + 1)
    if len(data) != entry.file_size:
        raise ValueError("invalid module size")
    return data


def inventory(directory: Path, *, server: bool) -> dict:
    try:
        root = directory.resolve(strict=True)
        if not root.is_dir():
            return {"error": "expected an installation directory"}
    except (OSError, RuntimeError):
        return {"error": "installation directory unavailable"}

    files = {}
    if server:
        for name, arch in DEPOT_FILES.items():
            try:
                files[name] = inspect_elf(
                    read_file(root, name), arch, executable=name.startswith("qzeroded.")
                )
            except (OSError, RuntimeError, ValueError):
                files[name] = {"error": "missing, unsafe or unreadable file"}

    try:
        data = read_file(root, PAK)
        files[PAK] = fingerprint(data)
        with zipfile.ZipFile(io.BytesIO(data)) as pak:
            for name, arch in MODULES.items():
                key = f"{PAK}/{name}"
                try:
                    files[key] = inspect_elf(read_module(pak, name), arch)
                except (OSError, RuntimeError, ValueError, zipfile.BadZipFile, zlib.error):
                    files[key] = {"error": "missing, ambiguous or invalid module"}
    except (OSError, RuntimeError, ValueError, zipfile.BadZipFile):
        files[PAK] = {"error": "missing, unsafe or invalid archive"}
    return {"files": files, "complete": all("error" not in row for row in files.values())}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qlds", type=Path, help="Linux dedicated server root (Steam app 349090)")
    parser.add_argument("--retail", type=Path, help="desktop Quake Live root (Steam app 282440)")
    args = parser.parse_args(argv)
    if not args.qlds and not args.retail:
        parser.error("supply --qlds, --retail or both")
    sources = {}
    if args.qlds:
        sources["qlds"] = inventory(args.qlds, server=True)
    if args.retail:
        sources["retail"] = inventory(args.retail, server=False)
    report = {"schema": 1, "sources": sources}
    if len(sources) == 2:
        matches = {}
        for name in MODULES:
            key = f"{PAK}/{name}"
            left = sources["qlds"].get("files", {}).get(key, {})
            right = sources["retail"].get("files", {}).get(key, {})
            if left and right and "error" not in left and "error" not in right:
                matches[name] = left["sha256"] == right["sha256"]
        report["same_module_bytes"] = matches
    print(json.dumps(report, indent=2, sort_keys=True))
    return 0 if all(src.get("complete") for src in sources.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
