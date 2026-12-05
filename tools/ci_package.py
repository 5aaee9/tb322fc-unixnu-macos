#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble TB322FC macOS 27.3 Stage-2 embedded-payload boot.img (<= 96 MiB).

Packs BootShim + SILICIUM_UEFI-phase2.fd + FAT32 payload (containing LZMA
kernel.macho, Mac17,11 ADT, TrustCache, NativeSoftMetal/boot-shims addon,
and optional packed APFS data.dbr seed) into an Android v4 boot image.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import lzma
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from build_boot_shim import UEFI_SIZE, build_shim
from ci_firmware import relabel_v4
from tb322fc_bootargs import check_bootargs, load_bootargs

ROOT = Path(__file__).resolve().parents[1]
BOOT_PARTITION_MAX_BYTES = 100_663_296  # 96 MiB exact boot_a / boot_b ceiling


def run(cmd: list[str]) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def ensure_edk2_lzma_header(kernel_path: Path, out_dir: Path) -> Path:
    """Ensure LZMA-alone kernel carries exact 8-byte uncompressed size for EDK2 LzmaUefiDecompress."""
    data = kernel_path.read_bytes()
    if len(data) >= 13 and data[0] == 0x5D and data[5:13] == b"\xff" * 8:
        raw_len = len(lzma.decompress(data, format=lzma.FORMAT_ALONE))
        patched = bytearray(data)
        patched[5:13] = struct.pack("<Q", raw_len)
        fixed = out_dir / "kernel.macho.edk2.lzma"
        fixed.write_bytes(bytes(patched))
        print(f"Patched LZMA-alone uncompressed size header: {raw_len} bytes ({raw_len:#x})")
        return fixed
    return kernel_path


def ensure_adt_aapl_phandle(adt_path: Path, out_dir: Path) -> Path:
    """Ensure interrupt-controller phandle properties use Apple ADT's 'AAPL,phandle' key."""
    data = bytearray(adt_path.read_bytes())
    changed = 0

    def walk(off: int) -> int:
        nonlocal changed
        n_props, n_children = struct.unpack_from("<II", data, off)
        off += 8
        for _ in range(n_props):
            raw_name = bytes(data[off : off + 32])
            name = raw_name.split(b"\x00", 1)[0]
            plen = struct.unpack_from("<I", data, off + 32)[0]
            if name == b"phandle":
                data[off : off + 32] = b"AAPL,phandle".ljust(32, b"\x00")
                changed += 1
            off += 36 + ((plen + 3) & ~3)
        for _ in range(n_children):
            off = walk(off)
        return off

    end = walk(0)
    if end != len(data):
        raise SystemExit(f"Malformed ADT {adt_path}: walked {end} != {len(data)}")
    if changed:
        fixed = out_dir / "kernel.macho.aapl.adt"
        fixed.write_bytes(bytes(data))
        print(f"Patched ADT phandle -> AAPL,phandle ({changed} node(s))")
        return fixed
    return adt_path


def build_fat_payload(
    out_fat: Path,
    size_mib: int,
    kernel_lzma: Path,
    adt: Path,
    trustcache: Path | None,
    data_dbr: Path | None,
    addon: Path | None,
    policies: Path | None,
    root_partition: str,
    extra_args: list[str] | None = None,
) -> None:
    args = [
        f"tb322fc-root-partition={root_partition}" if a.startswith("tb322fc-root-partition=") else a
        for a in load_bootargs()
    ]
    if policies is None:
        args = ["native-source-storage=0" if a == "native-source-storage=1" else a for a in args]
    if extra_args:
        for item in extra_args:
            key = item.split("=", 1)[0] if "=" in item else item
            args = [a for a in args if (a.split("=", 1)[0] if "=" in a else a) != key]
            args.append(item)
    boot_args_str = check_bootargs(args, require_storage=(policies is not None))

    out_fat.parent.mkdir(parents=True, exist_ok=True)
    with out_fat.open("wb") as f:
        f.truncate(size_mib * 1024 * 1024)
    # FAT32 requires >= 32 MiB; use FAT16 automatically for smaller Stage 1C payloads.
    fmt_cmd = ["mformat", "-i", str(out_fat), "-v", "TB322FCOS", "::"]
    if size_mib >= 36:
        fmt_cmd.insert(1, "-F")
    run(fmt_cmd)
    run(["mmd", "-i", str(out_fat), "::/EFI"])
    run(["mmd", "-i", str(out_fat), "::/EFI/UniXNU"])
    run(["mmd", "-i", str(out_fat), "::/EFI/UniXNU/Payloads"])

    initrd_line = 'initrd = "Payloads/scratch-data.img"\n' if (data_dbr and data_dbr.is_file()) else ""
    with tempfile.TemporaryDirectory(prefix="tb322fc-toml-") as tmp:
        toml_path = Path(tmp) / "unixnu.toml"
        lines = [
            "version = 1",
            "[boot]",
            "timeout = 3",
            'default = "xnu"',
            "[ui]",
            'title = "TB322FC macOS 27.3 (26C5035r)"',
            "[kits]",
            "autoload = false",
            "",
            "[[entry]]",
            'id = "xnu"',
            'title = "Boot macOS 27.3"',
            'type = "xnu"',
            'path = "Payloads/kernel.macho"',
            *(["initrd = \"Payloads/scratch-data.img\""] if initrd_line else []),
            f'args = "{boot_args_str}"',
        ]
        if data_dbr and data_dbr.is_file():
            lines += [
                "",
                "[[entry]]",
                'id = "install"',
                'title = "Initialize macOS Data and boot"',
                'type = "xnu"',
                'path = "Payloads/kernel.macho"',
                'initrd = "Payloads/scratch-data.img"',
                f'args = "{boot_args_str} data-reset=1"',
            ]
        lines += [
            "",
            "[[entry]]",
            'id = "fastboot"',
            'title = "Reboot to Fastboot"',
            'type = "action"',
            'action = "fastboot"',
            "",
            "[[entry]]",
            'id = "reset"',
            'title = "Restart"',
            'type = "action"',
            'action = "reset"',
            "",
            "[[entry]]",
            'id = "shutdown"',
            'title = "Power off"',
            'type = "action"',
            'action = "shutdown"',
            "",
        ]
        toml_path.write_text("\n".join(lines), encoding="utf-8")
        run(["mcopy", "-i", str(out_fat), str(toml_path), "::/EFI/UniXNU/unixnu.toml"])

    run(["mcopy", "-i", str(out_fat), str(kernel_lzma), "::/EFI/UniXNU/Payloads/kernel.macho"])
    run(["mcopy", "-i", str(out_fat), str(adt), "::/EFI/UniXNU/Payloads/kernel.macho.adt"])
    if trustcache and trustcache.is_file():
        run(["mcopy", "-i", str(out_fat), str(trustcache), "::/EFI/UniXNU/Payloads/kernel.macho.trustcache"])
    if data_dbr and data_dbr.is_file():
        run(["mcopy", "-i", str(out_fat), str(data_dbr), "::/EFI/UniXNU/Payloads/scratch-data.img"])
    if addon and addon.is_file():
        run(["mcopy", "-i", str(out_fat), str(addon), "::/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"])
    if policies and policies.is_file():
        run(["mcopy", "-i", str(out_fat), str(policies), "::/EFI/UniXNU/Payloads/kernel.macho.vroot"])


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mu", type=Path, required=True)
    parser.add_argument("--fd", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--adt", type=Path, required=True)
    parser.add_argument("--trustcache", type=Path)
    parser.add_argument("--data-dbr", type=Path)
    parser.add_argument("--addon", type=Path)
    parser.add_argument("--policies", type=Path)
    parser.add_argument("--payload-mib", type=int, default=80)
    parser.add_argument("--root-partition", default="unixnu")
    parser.add_argument("--extra-args", default="", help="Space-separated extra/override kernel boot-args")
    parser.add_argument("--clang", default="clang")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()

    fd = args.fd.resolve()
    if fd.stat().st_size != UEFI_SIZE:
        raise SystemExit(f"FD must be exactly {UEFI_SIZE:#x} bytes")

    out_img = args.out.resolve()
    out_img.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="tb322fc-pack-") as tmp_s:
        tmp = Path(tmp_s)
        kernel_in = ensure_edk2_lzma_header(args.kernel.resolve(), tmp)
        adt_in = ensure_adt_aapl_phandle(args.adt.resolve(), tmp)
        fat = tmp / "payload.img"
        build_fat_payload(
            fat,
            args.payload_mib,
            kernel_in,
            adt_in,
            args.trustcache.resolve() if args.trustcache else None,
            args.data_dbr.resolve() if args.data_dbr else None,
            args.addon.resolve() if args.addon else None,
            args.policies.resolve() if args.policies else None,
            args.root_partition,
            args.extra_args.split() if args.extra_args.strip() else None,
        )
        fat_bytes = fat.read_bytes()
        shim = tmp / "BootShim.bin"
        build_shim(shim, clang=args.clang, payload_bytes=len(fat_bytes))

        combined = shim.read_bytes() + fd.read_bytes() + fat_bytes
        kernel_gz = tmp / "Image.gz"
        kernel_gz.write_bytes(gzip.compress(combined, mtime=0))
        empty_rd = tmp / "ramdisk.empty"
        empty_rd.write_bytes(b"")

        mkbootimg = args.mu.resolve() / "Platforms/PakalaPkg/PythonLibs/mkbootimg.py"
        run([
            sys.executable,
            str(mkbootimg),
            "--kernel", str(kernel_gz),
            "--ramdisk", str(empty_rd),
            "--header_version", "3",
            "--pagesize", "4096",
            "-o", str(out_img),
        ])
        relabel_v4(out_img)

    size = out_img.stat().st_size
    if size > BOOT_PARTITION_MAX_BYTES:
        raise SystemExit(
            f"boot.img is {size} bytes, exceeding TB322FC 96 MiB limit ({BOOT_PARTITION_MAX_BYTES})"
        )
    report = {
        "boot_img": out_img.name,
        "bytes": size,
        "sha256": sha256_file(out_img),
        "root_partition": args.root_partition,
        "within_96mib_limit": True,
    }
    out_img.with_suffix(".json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"Packed boot.img OK: {out_img} ({size} bytes, sha256={report['sha256'][:16]}...)")


if __name__ == "__main__":
    main()
