#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P ArmCpu archive (Gunyah SPI-IPI + stride 0x40000).

Replaces the generic build/armcpu/libArmCpu.a emitted by component:ArmCpu with
the SM8750P-verified implementation (SPI 1008..1015 IPIs, serialized GICD RMW,
single-register non-writeback MMIO, redistributor stride 0x40000).
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from tb322fc_archive_util import (
    build_compile_cmd,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)


def main() -> None:
    device, tree, framework, _ = resolve_context()
    record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")

    src_dir = device / "package/Tb322fcArmCpu"
    out_dir = tree / "build/armcpu"
    out_dir.mkdir(parents=True, exist_ok=True)
    obj = out_dir / "ArmCpu.o"

    cmd = build_compile_cmd(
        record,
        src_dir / "ArmCpu.cpp",
        obj,
        [src_dir],
        ["-DTARGET_OS_OSX=1", "-DUNIXNU_SM8750=1"],
    )
    subprocess.run(cmd, cwd=record["directory"], check=True)
    target.check_object(obj.read_bytes(), "ArmCpu.cpp")
    pack_archive_and_invalidate(tree, out_dir / "libArmCpu.a", [obj], "armcpu")


if __name__ == "__main__":
    main()
