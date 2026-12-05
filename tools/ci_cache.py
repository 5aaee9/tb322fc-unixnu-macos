#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Content-addressed XNU object cache helper for GitHub Actions macos-26 runs.

Hashes only inputs that affect XNU object files (upstream lock, board.toml,
defconfig, kernel patch series, and Xcode/SDK identity), deliberately excluding
package/ and scripts/ so driver iterations reuse compiled XNU objects and only
relink the kernel.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK_UX = ROOT / ".work/UniXNU"
EPOCH_SRC = 978307200  # 2001-01-01T00:00:00Z
EPOCH_OBJ = EPOCH_SRC + 60


def hash_paths(paths: list[Path], extra: dict[str, str] | None = None) -> str:
    h = hashlib.sha256()
    for p in sorted(paths):
        if p.is_file():
            h.update(str(p.relative_to(ROOT)).encode() + b"\0")
            h.update(p.read_bytes() + b"\0")
    if extra:
        h.update(json.dumps(extra, sort_keys=True).encode())
    return h.hexdigest()[:20]


def compute_keys() -> dict[str, str]:
    lock_files = [ROOT / "upstream.lock.json", ROOT / "feeds.toml", ROOT / "board.toml"]
    patch_files = list((ROOT / "patches/pre-os").rglob("*")) + list((ROOT / "patches/xnu").rglob("*"))
    cfg_files = [ROOT / "configs/tb322fc_macos_defconfig", ROOT / "soc/sm8750/configs/sm8750.config"]
    env_meta = {
        k: os.environ.get(k, "")
        for k in ("CI_XCODE_VERSION", "CI_MACOS_SDK", "CI_IPHONEOS_SDK", "CI_HOST", "DEVELOPER_DIR")
    }
    return {
        "feeds-key": "tb322fc-feeds-" + hash_paths(lock_files),
        "xnu-key": "tb322fc-xnu-" + hash_paths(lock_files + cfg_files + patch_files, env_meta),
        "ipsw-key": "tb322fc-ipsw-" + hash_paths([ROOT / "upstream.lock.json"]),
    }


def pin_tree_mtimes(tree: Path, ts: int) -> None:
    if not tree.exists():
        return
    for p in tree.rglob("*"):
        if p.is_symlink():
            continue
        try:
            os.utime(p, (ts, ts))
        except OSError:
            pass


def cmd_key(github_output: Path | None) -> None:
    keys = compute_keys()
    for k, v in keys.items():
        print(f"{k}={v}")
    if github_output:
        with github_output.open("a", encoding="utf-8") as f:
            for k, v in keys.items():
                f.write(f"{k}={v}\n")


def cmd_adopt(key: str, github_output: Path | None) -> None:
    hit = "false"
    for build_dir in WORK_UX.glob("out/tb322fc/*/tb322fc_macos"):
        stamp = build_dir / ".ci-cache/xnu-state.json"
        if not stamp.is_file():
            continue
        state = json.loads(stamp.read_text())
        if state.get("key") != key:
            continue
        tree = build_dir / "tree"
        pin_tree_mtimes(tree / ".cache/xnu-work", EPOCH_SRC)
        pin_tree_mtimes(tree / ".cache/fakeroot", EPOCH_SRC)
        pin_tree_mtimes(tree / "build/xnu/ios-obj", EPOCH_OBJ)
        # Always force a fresh kernel link with current package archives.
        obj_dir = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
        for name in (
            "mach.development.bcm2837",
            "mach.development.bcm2837.unstripped",
            "mach.development.bcm2837.unstripped.noctf",
        ):
            (obj_dir / name).unlink(missing_ok=True)
        hit = "true"
        print(f"Adopted cached XNU objects for {key} in {build_dir}")
        break
    if github_output:
        with github_output.open("a", encoding="utf-8") as f:
            f.write(f"adopted={hit}\n")


def cmd_record(key: str) -> None:
    for build_dir in WORK_UX.glob("out/tb322fc/*/tb322fc_macos"):
        cache_dir = build_dir / ".ci-cache"
        cache_dir.mkdir(parents=True, exist_ok=True)
        (cache_dir / "xnu-state.json").write_text(json.dumps({"key": key}, indent=2) + "\n")
        print(f"Recorded XNU cache state for {key}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    p_key = sub.add_parser("key")
    p_key.add_argument("--github-output", type=Path)
    p_adopt = sub.add_parser("adopt")
    p_adopt.add_argument("--key", required=True)
    p_adopt.add_argument("--github-output", type=Path)
    p_rec = sub.add_parser("record")
    p_rec.add_argument("--key", required=True)
    ns = parser.parse_args()
    if ns.cmd == "key":
        cmd_key(ns.github_output)
    elif ns.cmd == "adopt":
        cmd_adopt(ns.key, ns.github_output)
    elif ns.cmd == "record":
        cmd_record(ns.key)


if __name__ == "__main__":
    main()
