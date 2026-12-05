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
import shutil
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
) -> None:
    args = [
        f"tb322fc-root-partition={root_partition}" if a.startswith("tb322fc-root-partition=") else a
        for a in load_bootargs()
    ]
    boot_args_str = check_bootargs(args)

    out_fat.parent.mkdir(parents=True, exist_ok=True)
    with out_fat.open("wb") as f:
        f.truncate(size_mib * 1024 * 1024)
    run(["mformat", "-i", str(out_fat), "-F", "-v", "TB322FCOS", "::"])
    run(["mmd", "-i", str(out_fat), "::/EFI"])
    run(["mmd", "-i", str(out_fat), "::/EFI/UniXNU"])
    run(["mmd", "-i", str(out_fat), "::/Payloads"])

    with tempfile.TemporaryDirectory(prefix="tb322fc-toml-") as tmp:
        toml_path = Path(tmp) / "unixnu.toml"
        lines = [
            'title = "TB322FC macOS 27.3 (26C5035r)"',
            "timeout = 3",
            "",
            "[[entry]]",
            'title = "Boot macOS 27.3"',
            'loader = "darwin"',
            'kernel = "\\\\Payloads\\\\kernel.macho"',
            f'args = "{boot_args_str}"',
        ]
        if data_dbr and data_dbr.is_file():
            lines += [
                "",
                "[[entry]]",
                'title = "Initialize macOS Data and boot"',
                'loader = "darwin"',
                'kernel = "\\\\Payloads\\\\kernel.macho"',
                f'args = "{boot_args_str} data-reset=1"',
            ]
        lines += [
            "",
            "[[entry]]",
            'title = "Reboot to Fastboot"',
            'action = "fastboot"',
            "",
        ]
        toml_path.write_text("\n".join(lines), encoding="utf-8")
        run(["mcopy", "-i", str(out_fat), str(toml_path), "::/EFI/UniXNU/unixnu.toml"])

    run(["mcopy", "-i", str(out_fat), str(kernel_lzma), "::/Payloads/kernel.macho"])
    run(["mcopy", "-i", str(out_fat), str(adt), "::/Payloads/kernel.macho.adt"])
    if trustcache and trustcache.is_file():
        run(["mcopy", "-i", str(out_fat), str(trustcache), "::/Payloads/kernel.macho.trustcache"])
    if data_dbr and data_dbr.is_file():
        run(["mcopy", "-i", str(out_fat), str(data_dbr), "::/Payloads/kernel.macho.ramdisk"])
    if addon and addon.is_file():
        run(["mcopy", "-i", str(out_fat), str(addon), "::/Payloads/kernel.macho.gpuaddon"])
    if policies and policies.is_file():
        run(["mcopy", "-i", str(out_fat), str(policies), "::/Payloads/kernel.macho.policies"])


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
        fat = tmp / "payload.img"
        build_fat_payload(
            fat,
            args.payload_mib,
            args.kernel.resolve(),
            args.adt.resolve(),
            args.trustcache.resolve() if args.trustcache else None,
            args.data_dbr.resolve() if args.data_dbr else None,
            args.addon.resolve() if args.addon else None,
            args.policies.resolve() if args.policies else None,
            args.root_partition,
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
