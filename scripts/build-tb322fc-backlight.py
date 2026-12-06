#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P Awinic AW99706 backlight archive (libTb322fcBacklight.a)."""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from tb322fc_archive_util import (
    build_compile_cmd,
    coalesce_weak_for_fixup_chains,
    defer_constructor,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_bl = piano_repo / "package/PianoBacklight"
    if not (piano_bl / "BitI2c.h").is_file():
        raise SystemExit(f"Missing BitI2c.h under {piano_bl} (commit {lock['piano_a830']['commit']})")

    output = tree / "build/tb322fc-backlight"
    output.mkdir(parents=True, exist_ok=True)

    board_dir = device / "package/Tb322fcBacklight"
    includes = [
        board_dir,
        piano_bl,
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]
    cxx_flags = [
        "-Dconstinit=",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]

    src = board_dir / "Tb322fcBacklight.cpp"
    obj = output / "Tb322fcBacklight.o"
    cmd = build_compile_cmd(cxx_record, src, obj, includes, cxx_flags, c_only=False)
    res = subprocess.run(cmd, cwd=cxx_record["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    (output / "Tb322fcBacklight.log").write_text(res.stdout)
    if res.returncode:
        raise SystemExit(f"{src.name} compile failed:\n{res.stdout[-6000:]}")
    target.check_object(obj.read_bytes(), src.name)

    late = obj.with_suffix(".late.o")
    defer_constructor(obj, late, "__GLOBAL__sub_I_Tb322fcBacklight.cpp")
    target.check_object(late.read_bytes(), src.name + " deferred")

    objects = [late]
    coalesce_weak_for_fixup_chains(tree, output, objects, "tb322fc-backlight")
    pack_archive_and_invalidate(tree, output / "libTb322fcBacklight.a", objects, "backlight")


if __name__ == "__main__":
    main()
