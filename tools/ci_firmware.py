#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Clean-room UEFI firmware builder for TB322FC (SM8750P / lenovo-y700g4).

Supports:
  --phase 1: Builds SILICIUM_UEFI.fd + tb322fc-uefi-phase1.img (EldenRamDiskDxe
             with embedded 4 MiB FAT16 UniXNU menu test image for immediate
             non-destructive `fastboot boot` hardware verification).
  --phase 2: Builds SILICIUM_UEFI.fd with EldenPayloadDxe (mounts embedded
             FAT32 payload behind BootShim + FD) and DarwinBoot LZMA kernel
             decompression support.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path

from build_boot_shim import UEFI_SIZE, build_shim
from uefi_fv import inspect as inspect_fv

ROOT = Path(__file__).resolve().parents[1]
LOCK = json.loads((ROOT / "upstream.lock.json").read_text())

# FFS GUID verification: required modules present, broken vendor UFSDxe absent.
UFSDXE_GUID = "0d51905b-b77e-452a-a2c0-eca0cc8d514a"
REQUIRED_COMMON_GUIDS = {
    "UniXNU": "9b665204-a133-47a2-9396-9e2b370a4e25",
    "UniXNUDxe": "29b950cf-586d-49ea-9d71-f88645ccdaf6",
    "DarwinBoot": "1b64af87-8415-4b57-9b16-680d70913b9f",
}
PHASE_DRIVER_GUIDS = {
    1: ("EldenRamDiskDxe", "03ad2b0e-0e8e-46d9-a976-c424b7f2d7f6"),
    2: ("EldenPayloadDxe", "8c2f0d5e-41b7-4e63-9a2d-5f6b8c1e3a70"),
}


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, check=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def ensure_crypto_bin(cache_dir: Path) -> Path:
    dest = cache_dir / "basecrypto"
    marker = dest / "Driver/Bin/CryptoDriver.inc.dsc"
    if marker.is_file():
        return dest
    archive = cache_dir / "Mu_CryptoBin_v1_1_3.zip"
    cache_dir.mkdir(parents=True, exist_ok=True)
    expected = LOCK["uefi"]["crypto_bin_sha256"]
    if not archive.is_file() or sha256_file(archive) != expected:
        url = LOCK["uefi"]["crypto_bin_url"]
        print(f"Fetching Mu CryptoBin from {url}")
        urllib.request.urlretrieve(url, archive)
        got = sha256_file(archive)
        if got != expected:
            raise SystemExit(f"CryptoBin SHA-256 mismatch: got {got}, expected {expected}")
    if dest.exists():
        shutil.rmtree(dest)
    with zipfile.ZipFile(archive) as zf:
        zf.extractall(dest)
    if not marker.is_file():
        raise SystemExit(f"Extracted CryptoBin missing {marker}")
    return dest


def apply_patch_idempotent(repo_dir: Path, patch: Path) -> None:
    rev = subprocess.run(["git", "-C", str(repo_dir), "apply", "--reverse", "--check", str(patch)],
                         capture_output=True)
    if rev.returncode == 0:
        print(f"patch already applied: {patch.name}")
        return
    run(["git", "-C", str(repo_dir), "apply", str(patch)])


def apply_overlays_and_patches(mu_dir: Path, unixnu_dir: Path) -> None:
    overlay_src = ROOT / "firmware/overlays/mu_wide_platforms"
    for src in sorted(overlay_src.rglob("*")):
        if src.is_dir():
            continue
        dst = mu_dir / src.relative_to(overlay_src)
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)

    for drv_name, pkg_name in (("EldenRamDiskDxe", "EldenPhase1Pkg"), ("EldenPayloadDxe", "EldenPhase2Pkg")):
        src_dir = ROOT / "firmware/drivers" / drv_name
        dst_dir = mu_dir / "Platforms" / pkg_name
        dst_dir.mkdir(parents=True, exist_ok=True)
        for src in sorted(src_dir.iterdir()):
            if src.is_file():
                shutil.copy2(src, dst_dir / src.name)

    for patch in sorted((ROOT / "firmware/patches/uefi").glob("*.patch")):
        apply_patch_idempotent(unixnu_dir, patch)

    db_dir = unixnu_dir / "drivers/DarwinBoot"
    if not (db_dir / "DarwinBootPkg/Driver/DarwinBoot.c").is_file():
        run(["git", "-C", str(unixnu_dir), "submodule", "update", "--init", "--depth", "1", "drivers/DarwinBoot"])
    for patch in sorted((ROOT / "firmware/patches/darwinboot").glob("*.patch")):
        apply_patch_idempotent(db_dir, patch)


def make_phase1_fat_payload(out_path: Path) -> None:
    """Create a 4 MiB FAT16 test image for EldenRamDiskDxe Phase-1 menu verification."""
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.truncate(4 * 1024 * 1024)
    # Do NOT pass -F (FAT32) on a 4 MiB volume: UEFI FatDxe requires FAT16 below 32 MiB.
    run(["mformat", "-i", str(out_path), "-v", "TB322FCP1", "::"])
    run(["mmd", "-i", str(out_path), "::/EFI"])
    run(["mmd", "-i", str(out_path), "::/EFI/UniXNU"])
    cfg = out_path.parent / "unixnu.toml"
    cfg.write_text(
        "version = 1\n"
        "[boot]\n"
        "timeout = -1\n"
        'default = "fastboot"\n'
        "[ui]\n"
        'title = "TB322FC UniXNU Phase 1 (macOS 27.3)"\n'
        "[kits]\n"
        "autoload = false\n\n"
        "[[entry]]\n"
        'id = "fastboot"\n'
        'title = "Reboot to Fastboot"\n'
        'type = "action"\n'
        'action = "fastboot"\n\n'
        "[[entry]]\n"
        'id = "reset"\n'
        'title = "Restart"\n'
        'type = "action"\n'
        'action = "reset"\n\n'
        "[[entry]]\n"
        'id = "shutdown"\n'
        'title = "Power off"\n'
        'type = "action"\n'
        'action = "shutdown"\n',
        encoding="utf-8",
    )
    run(["mcopy", "-i", str(out_path), str(cfg), "::/EFI/UniXNU/unixnu.toml"])
    cfg.unlink()


def relabel_v4(path: Path) -> None:
    data = bytearray(path.read_bytes())
    if data[:8] != b"ANDROID!":
        raise SystemExit("mkbootimg did not emit an ANDROID! boot image")
    struct.pack_into("<I", data, 20, 1584)
    struct.pack_into("<I", data, 40, 4)
    struct.pack_into("<I", data, 1580, 0)
    path.write_bytes(data)


def pack_android_boot(mu_dir: Path, shim: Path, fd: Path, out_img: Path, payload: Path | None = None) -> None:
    kernel_raw = shim.read_bytes() + fd.read_bytes()
    if payload is not None:
        kernel_raw += payload.read_bytes()
    work = out_img.parent
    kernel_gz = work / f"{out_img.stem}.Image.gz"
    kernel_gz.write_bytes(gzip.compress(kernel_raw, mtime=0))
    dummy_ramdisk = work / f"{out_img.stem}.ramdisk.empty"
    dummy_ramdisk.write_bytes(b"")
    mkbootimg = mu_dir / "Platforms/PakalaPkg/PythonLibs/mkbootimg.py"
    run([
        sys.executable,
        str(mkbootimg),
        "--kernel", str(kernel_gz),
        "--ramdisk", str(dummy_ramdisk),
        "--header_version", "3",
        "--pagesize", "4096",
        "-o", str(out_img),
    ])
    relabel_v4(out_img)
    kernel_gz.unlink(missing_ok=True)
    dummy_ramdisk.unlink(missing_ok=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phase", type=int, choices=(1, 2), required=True)
    parser.add_argument("--mu", type=Path, required=True)
    parser.add_argument("--unixnu", type=Path, required=True)
    parser.add_argument("--toolchain", type=Path, required=True,
                        help="Directory containing clang, lld-link, llvm-lib, llvm-rc")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--target", choices=("DEBUG", "RELEASE"), default="RELEASE")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    args = parser.parse_args()

    mu_dir = args.mu.resolve()
    unixnu_dir = args.unixnu.resolve()
    toolchain = args.toolchain.resolve()
    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    for exe in ("clang", "lld-link", "llvm-lib", "llvm-rc"):
        if not os.access(toolchain / exe, os.X_OK):
            raise SystemExit(f"Missing toolchain executable: {toolchain / exe}")

    apply_overlays_and_patches(mu_dir, unixnu_dir)
    crypto_dir = ensure_crypto_bin(ROOT / ".cache/uefi")
    crypto_rel = os.path.relpath(crypto_dir, mu_dir)

    if args.phase == 1:
        make_phase1_fat_payload(mu_dir / "Platforms/EldenPhase1Pkg/Payload/payload.img")

    base = mu_dir / "MU_BASECORE"
    base_tools = base / "BaseTools"
    if not (base_tools / "Source/C/bin/GenFw").is_file():
        run(["make", "-C", str(base_tools / "Source/C"), f"-j{args.jobs}"])

    conf = mu_dir / "Build/Conf"
    conf.mkdir(parents=True, exist_ok=True)
    for name in ("target", "tools_def", "build_rule"):
        shutil.copy2(base_tools / "Conf" / f"{name}.template", conf / f"{name}.txt")

    packages = [
        mu_dir,
        mu_dir / "Platforms",
        unixnu_dir / "package",
        unixnu_dir / "drivers/DarwinBoot",
        base,
        mu_dir / "Common/MU",
        mu_dir / "Common/MU_TIANO",
        mu_dir / "Common/MU_OEM_SAMPLE",
        mu_dir / "Silicon/Arm/MU_TIANO",
        mu_dir / "Features/DFCI",
        mu_dir / "Features/CONFIG",
        mu_dir / "Binaries",
        mu_dir / "Silicon/QC/Sm8750",
        mu_dir / "Platforms/CranePkg",
        mu_dir / "Platforms/SurfaceDuoACPI",
    ]
    env = dict(os.environ)
    env["WORKSPACE"] = str(mu_dir)
    env["PACKAGES_PATH"] = os.pathsep.join(str(p) for p in packages)
    env["EDK_TOOLS_PATH"] = str(base_tools)
    env["CONF_PATH"] = str(conf)
    env["PYTHON_COMMAND"] = sys.executable
    env["CLANG_BIN"] = str(toolchain) + os.sep
    env["PATH"] = os.pathsep.join([
        str(toolchain),
        str(base_tools / "BinWrappers/PosixLike"),
        str(base_tools / "Source/C/bin"),
        env.get("PATH", ""),
    ])

    cmd = [
        str(base_tools / "BinWrappers/PosixLike/build"),
        "-p", "PakalaPkg/PakalaNoSb.dsc",
        "-a", "AARCH64",
        "-b", args.target,
        "-t", "CLANGPDB",
        "-n", str(args.jobs),
        "-D", "TARGET_DEVICE=lenovo-y700g4",
        "-D", "FDT=y700g4.dtb",
        "-D", f"SHARED_CRYPTO_PATH={crypto_rel}",
    ]
    if args.phase == 2:
        cmd += ["-D", "ELDEN_PHASE2=1"]
    run(cmd, cwd=mu_dir, env=env)

    fd_src = mu_dir / f"Build/PakalaPkg/{args.target}_CLANGPDB/FV/SM8750_EFI.fd"
    if not fd_src.is_file() or fd_src.stat().st_size != UEFI_SIZE:
        raise SystemExit(f"Expected {UEFI_SIZE:#x} byte FD at {fd_src}")

    fv_report = inspect_fv(fd_src.read_bytes())
    guids = {g.lower() for g in fv_report["file_guids"]}
    if UFSDXE_GUID in guids:
        raise SystemExit(f"Refusing firmware containing vendor UFSDxe ({UFSDXE_GUID})")
    required = dict(REQUIRED_COMMON_GUIDS)
    phase_name, phase_guid = PHASE_DRIVER_GUIDS[args.phase]
    required[phase_name] = phase_guid
    missing = [f"{name} ({guid})" for name, guid in required.items() if guid not in guids]
    if missing:
        raise SystemExit(f"Built FV missing required modules: {', '.join(missing)}")
    print(f"FV verified: {len(fv_report['volumes'])} volumes, {len(guids)} FFS files, UFSDxe absent, all required modules present")

    fd_out = out_dir / f"SILICIUM_UEFI-phase{args.phase}.fd"
    shutil.copy2(fd_src, fd_out)

    manifest = {
        "phase": args.phase,
        "target": args.target,
        "fd_sha256": sha256_file(fd_out),
        "fd_bytes": fd_out.stat().st_size,
        "fv_volumes": len(fv_report["volumes"]),
        "ffs_count": len(guids),
        "ufsdxe_absent": True,
    }

    if args.phase == 1:
        shim_out = out_dir / "BootShim-phase1.bin"
        build_shim(shim_out, clang=str(toolchain / "clang"), payload_bytes=0)
        img_out = out_dir / "tb322fc-uefi-phase1.img"
        pack_android_boot(mu_dir, shim_out, fd_out, img_out)
        manifest["phase1_image"] = img_out.name
        manifest["phase1_image_bytes"] = img_out.stat().st_size
        manifest["phase1_image_sha256"] = sha256_file(img_out)
        print(f"Phase 1 RAM-boot image ready: {img_out} ({img_out.stat().st_size} bytes)")

    (out_dir / f"uefi-phase{args.phase}.json").write_text(json.dumps(manifest, indent=2) + "\n")


if __name__ == "__main__":
    main()
