#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile BootShim.S for TB322FC (SM8750P) without requiring llvm-objcopy."""
from __future__ import annotations

import argparse
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "firmware/overlays/mu_wide_platforms/BootShim/BootShim.S"
UEFI_BASE = 0xFF300000
UEFI_SIZE = 0x00400000


def extract_alloc_sections(elf: bytes) -> bytes:
    if elf[:4] != b"\x7fELF" or elf[4] != 2 or elf[5] != 1:
        raise ValueError("expected a little-endian ELF64 object")
    shoff = struct.unpack_from("<Q", elf, 40)[0]
    shentsize = struct.unpack_from("<H", elf, 58)[0]
    shnum = struct.unpack_from("<H", elf, 60)[0]
    if shoff == 0 or shentsize < 64 or shnum == 0:
        raise ValueError("ELF section table is missing")
    headers = [
        struct.unpack_from("<IIQQQQIIQQ", elf, shoff + index * shentsize)
        for index in range(shnum)
    ]
    sections = []
    for header in headers:
        _, section_type, flags, address, offset, size, *_ = header
        if section_type == 8 or size == 0 or not (flags & 0x2):
            continue
        sections.append((address, size, elf[offset : offset + size]))
    if not sections:
        raise ValueError("ELF has no allocated sections")

    base = min(s[0] for s in sections)
    end = max(s[0] + s[1] for s in sections)
    output = bytearray(end - base)
    for address, size, data in sections:
        start = address - base
        output[start : start + size] = data
    return bytes(output)


def build_shim(
    output: Path,
    clang: str = "clang",
    payload_bytes: int = 0,
    source: Path = SOURCE,
) -> bytes:
    if payload_bytes < 0:
        raise ValueError("payload_bytes must be non-negative")
    with tempfile.TemporaryDirectory(prefix="tb322fc-shim-") as temp:
        obj = Path(temp) / "BootShim.elf"
        cmd = [
            clang,
            "--target=aarch64-none-elf",
            "-c",
            str(source),
            "-o",
            str(obj),
            f"-DUEFI_BASE=0x{UEFI_BASE:08X}",
            f"-DUEFI_SIZE=0x{UEFI_SIZE:08X}",
        ]
        if payload_bytes:
            cmd.append(f"-DEMBEDDED_PAYLOAD_SIZE={payload_bytes}")
        subprocess.run(cmd, check=True)
        image = extract_alloc_sections(obj.read_bytes())

    if image[0x38:0x3C] != b"ARM\x64":
        raise ValueError("BootShim ARM64 header magic is missing")
    if struct.unpack_from("<Q", image, 0x08)[0] != UEFI_BASE:
        raise ValueError("BootShim text_offset does not match UEFI_BASE")
    if struct.unpack_from("<Q", image, 0x10)[0] != UEFI_SIZE + payload_bytes:
        raise ValueError("BootShim image_size does not match UEFI_SIZE + payload_bytes")

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(image)
    return image


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--clang", default="clang")
    parser.add_argument("--payload-bytes", type=int, default=0)
    args = parser.parse_args()
    img = build_shim(args.output, clang=args.clang, payload_bytes=args.payload_bytes)
    print(f"bootshim: {args.output} ({len(img)} bytes)")


if __name__ == "__main__":
    main()
