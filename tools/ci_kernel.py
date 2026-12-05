#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cloud build orchestrator for TB322FC macOS 27.3 (26C5035r) arm64e kernel."""
from __future__ import annotations

import argparse
import hashlib
import json
import lzma
import os
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK = json.loads((ROOT / "upstream.lock.json").read_text())
WORK_UX = ROOT / ".work/UniXNU"


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, check=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_lock() -> None:
    if not (WORK_UX / "unixnu").is_file():
        raise SystemExit(f"Missing UniXNU checkout at {WORK_UX}")
    head = subprocess.check_output(["git", "-C", str(WORK_UX), "rev-parse", "HEAD"], text=True).strip()
    if head != LOCK["unixnu"]["commit"]:
        raise SystemExit(f"UniXNU HEAD {head} != pinned {LOCK['unixnu']['commit']}")


def sync_device_scripts() -> None:
    """Refresh device archive scripts into any cached build tree before invoking unixnu."""
    for tree in WORK_UX.glob("out/tb322fc/*/tb322fc_macos/tree"):
        dst = tree / "scripts"
        if not dst.is_dir():
            continue
        for src in (ROOT / "scripts").iterdir():
            if src.is_file():
                shutil.copy2(src, dst / src.name)


def configure() -> None:
    verify_lock()
    os_profile = LOCK["os_profile"]
    run(
        ["./unixnu", "defconfig", "tb322fc_macos_defconfig", "-D", str(ROOT), "--os", os_profile],
        cwd=WORK_UX,
    )
    sync_device_scripts()


def build_native() -> Path:
    configure()
    os_profile = LOCK["os_profile"]
    env = dict(os.environ, UNIXNU_DEVICE=str(ROOT))
    run(["./unixnu", "fetch", "-D", str(ROOT), "--os", os_profile], cwd=WORK_UX, env=env)
    run(
        ["./unixnu", "build", "kernel", "-D", str(ROOT), "--os", os_profile, "--skip-prelink"],
        cwd=WORK_UX,
        env=env,
    )
    kernel = (
        WORK_UX
        / f"out/tb322fc/{os_profile}/tb322fc_macos/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf"
    )
    if not kernel.is_file():
        raise SystemExit(f"Native kernel missing: {kernel}")
    print(f"Native kernel built: {kernel} ({kernel.stat().st_size} bytes, sha256={sha256_file(kernel)[:16]}...)")
    return kernel


def build_prelink() -> tuple[Path, Path]:
    build_native()
    os_profile = LOCK["os_profile"]
    env = dict(os.environ, UNIXNU_DEVICE=str(ROOT))
    run(["./unixnu", "build", "prelink", "-D", str(ROOT), "--os", os_profile], cwd=WORK_UX, env=env)
    out_dir = WORK_UX / f"out/tb322fc/{os_profile}/tb322fc_macos"
    matches = list(out_dir.rglob("kernel.macho"))
    if not matches:
        raise SystemExit(f"Prelinked kernel.macho not found under {out_dir}")
    kernel_macho = matches[0]
    lzma_path = kernel_macho.with_suffix(".macho.lzma")
    raw = kernel_macho.read_bytes()
    compressed = bytearray(lzma.compress(raw, format=lzma.FORMAT_ALONE, preset=6))
    # EDK2 LzmaUefiDecompressGetInfo rejects unknown size (0xFFFFFFFFFFFFFFFF);
    # write the exact 8-byte little-endian uncompressed size into LZMA header [5:13].
    compressed[5:13] = len(raw).to_bytes(8, "little")
    lzma_path.write_bytes(bytes(compressed))
    print(
        f"Prelinked kernel: {kernel_macho} ({len(raw)} B) -> LZMA ({len(compressed)} B, "
        f"sha256={sha256_file(lzma_path)[:16]}...)"
    )
    return kernel_macho, lzma_path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("configure", "native", "prelink"))
    ns = parser.parse_args()
    if ns.stage == "configure":
        configure()
    elif ns.stage == "native":
        build_native()
    elif ns.stage == "prelink":
        build_prelink()


if __name__ == "__main__":
    main()
