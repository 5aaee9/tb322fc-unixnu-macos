#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate canonical TB322FC macOS 27.3 boot-args from board.toml."""
from __future__ import annotations

import argparse
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD_TOML = ROOT / "board.toml"
MAX_COMMAND_LINE_BYTES = 1000  # DarwinBoot CommandLine hard cap is 1023 bytes

REQUIRED_FLAGS = (
    "use_contiguous_hint=0",
    "smp=1",
    "armcpu-spi-ipi=1",
    "armcpu-self-ipi=1",
    "timebase-hz=24000000",
    "kern.maxvnodes=65536",
    "native-source-storage=1",
    "native-ufs-root=1",
    "apfs-boot-shim=1",
    "disable-watchdogd=1",
    "aks=1",
    "no-lc=1",
    "tb322fc-gop=1",
)


def load_bootargs() -> list[str]:
    data = tomllib.loads(BOARD_TOML.read_text(encoding="utf-8"))
    args = data.get("payload", {}).get("kernel_args", [])
    if not isinstance(args, list) or not all(isinstance(x, str) for x in args):
        raise SystemExit("board.toml [payload].kernel_args must be a list of strings")
    return args


def check_bootargs(args: list[str], *, require_storage: bool = True) -> str:
    joined = " ".join(args)
    raw_len = len(joined.encode("ascii"))
    if raw_len > MAX_COMMAND_LINE_BYTES:
        raise SystemExit(f"boot-args too long: {raw_len} > {MAX_COMMAND_LINE_BYTES} bytes")
    if len(set(args)) != len(args):
        raise SystemExit("duplicate entries detected in [payload].kernel_args")
    for req in REQUIRED_FLAGS:
        if not require_storage and req == "native-source-storage=1":
            continue
        if req not in args:
            raise SystemExit(f"missing required boot-arg: {req}")
    return joined


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--print", dest="do_print", action="store_true")
    ns = parser.parse_args()
    joined = check_bootargs(load_bootargs())
    if ns.do_print:
        print(joined)
    else:
        print(f"boot-args OK ({len(joined)} bytes, <= {MAX_COMMAND_LINE_BYTES} byte budget)")


if __name__ == "__main__":
    main()
