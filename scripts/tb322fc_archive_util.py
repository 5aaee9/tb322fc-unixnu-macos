#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Shared helpers for TB322FC XNU static driver archive build scripts."""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import struct
import subprocess
from pathlib import Path


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def load_helper(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(module)
    return module


def resolve_context() -> tuple[Path, Path, Path, dict]:
    device = Path(os.environ["UNIXNU_DEVICE"]).resolve()
    tree = Path.cwd().resolve()
    catalog = tree / "components.toml"
    if not catalog.is_symlink():
        raise SystemExit("Expected framework components.toml symlink in resolved UniXNU tree")
    framework = catalog.resolve().parent
    lock = json.loads((device / "upstream.lock.json").read_text())
    return device, tree, framework, lock


def load_compile_record(tree: Path, rel: str) -> dict:
    records = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    path = records / rel
    if not path.is_file():
        raise SystemExit(f"Missing XNU compile record: {path}")
    return json.loads(path.read_text().strip().rstrip(","))


def build_compile_cmd(
    record: dict,
    source: Path,
    output: Path,
    include_dirs: list[Path],
    extra_flags: list[str],
    *,
    c_only: bool = False,
) -> list[str]:
    args = record["arguments"]
    cmd: list[str] = []
    i = 0
    replaced = False
    while i < len(args):
        val = args[i]
        if val == record["file"]:
            cmd.append(str(source))
            replaced = True
        elif val == "-o":
            cmd.extend(["-o", str(output)])
            i += 1
        elif val in ("-MF", "-MT", "-MQ", "-MJ"):
            i += 1
        elif val in ("-MD", "-MMD", "-MP"):
            pass
        elif val == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif val.startswith("--target="):
            cmd.append("--target=arm64e-apple-ios27.0")
        elif not val.startswith("-W"):
            cmd.append(val)
        i += 1
    if not replaced:
        raise SystemExit("XNU compile record did not contain its source file argument")
    base_warn = ["-Wall", "-Wextra", "-Wno-unused-parameter", "-mgeneral-regs-only"]
    if not c_only:
        base_warn += [
            "-Wno-c99-designator",
            "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion",
            "-Wno-unnecessary-virtual-specifier",
        ]
    cmd += extra_flags + base_warn
    for inc in include_dirs:
        cmd += ["-I", str(inc)]
    cmd += ["-MD", "-MF", str(output.with_suffix(".d"))]
    return cmd


def defer_constructor(obj: Path, late: Path, init_symbol: str) -> None:
    """Rename __mod_init_func -> __mod_deferred and expose init_symbol externally."""
    data = bytearray(obj.read_bytes())
    if struct.unpack_from("<I", data)[0] != 0xFEEDFACF:
        raise SystemExit(f"{obj}: not a 64-bit Mach-O object")
    count = struct.unpack_from("<I", data, 16)[0]
    symtab, renamed, offset = None, 0, 32
    for _ in range(count):
        command, size = struct.unpack_from("<II", data, offset)
        if command == 0x19:
            nsects = struct.unpack_from("<I", data, offset + 64)[0]
            for idx in range(nsects):
                sect = offset + 72 + idx * 80
                if data[sect : sect + 16].rstrip(b"\0") == b"__mod_init_func":
                    data[sect : sect + 16] = b"__mod_deferred\0\0"
                    flags = struct.unpack_from("<I", data, sect + 64)[0]
                    struct.pack_into("<I", data, sect + 64, flags & ~0xFF)
                    renamed += 1
        elif command == 0x2:
            symtab = struct.unpack_from("<IIII", data, offset + 8)
        offset += size
    if not renamed:
        raise SystemExit(f"{obj}: missing __mod_init_func section")
    if symtab is None:
        raise SystemExit(f"{obj}: missing LC_SYMTAB")
    symoff, nsyms, stroff, _ = symtab
    exposed = 0
    target_bytes = init_symbol.encode()
    for idx in range(nsyms):
        entry = symoff + idx * 16
        strx, n_type = struct.unpack_from("<IB", data, entry)
        name = bytes(data[stroff + strx :]).split(b"\0", 1)[0]
        if name == target_bytes:
            struct.pack_into("<B", data, entry + 4, n_type | 0x01)
            exposed += 1
    if not exposed:
        raise SystemExit(f"{obj}: deferred constructor symbol {init_symbol} not found")
    late.write_bytes(bytes(data))


def pack_archive_and_invalidate(
    tree: Path,
    archive: Path,
    objects: list[Path],
    stamp_name: str,
) -> None:
    archive.parent.mkdir(parents=True, exist_ok=True)
    archive.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objects]], check=True)
    digest = sha256_file(archive)
    stamp = archive.parent / f".tb322fc-{stamp_name}-link-input.json"
    prev = json.loads(stamp.read_text()).get("archive_sha256") if stamp.is_file() else None
    if prev != digest:
        kernel_dir = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
        for target in (
            kernel_dir / "mach.development.bcm2837",
            kernel_dir / "mach.development.bcm2837.unstripped",
            kernel_dir / "mach.development.bcm2837.unstripped.noctf",
        ):
            target.unlink(missing_ok=True)
    stamp.write_text(json.dumps({"archive": str(archive), "archive_sha256": digest}, indent=2) + "\n")
    print(f"archive: {archive.name} sha256={digest[:16]}...")
