#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P hardware keys + runtime-adopted IOHIDDevice archive (libTb322fcInput.a)."""
from __future__ import annotations

import concurrent.futures
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from tb322fc_archive_util import (
    build_compile_cmd,
    coalesce_weak_for_fixup_chains,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)
from tb322fc_hid_abi import emit_hid_slots


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_input = piano_repo / "package/PianoInput"
    if not piano_input.is_dir():
        raise SystemExit(f"Missing PianoInput checkout at {piano_input} (commit {lock['piano_a830']['commit']})")

    output = tree / "build/tb322fc-input"
    gen_dir = output / "gen"
    gen_dir.mkdir(parents=True, exist_ok=True)
    emit_hid_slots(framework, device, lock, gen_dir / "Tb322fcHidSlots.h")

    board_dir = device / "package/Tb322fcInput"
    includes = [
        gen_dir,
        board_dir,
        piano_input,
        piano_repo / "package/common",
        piano_repo / "package/include",
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]
    cxx_flags = [
        '-DPIANO_KEXT_NAME="INPT"',
        "-Dconstinit=",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]

    jobs = [
        (cxx_record, board_dir / "Tb322fcHidDevice.cpp", output / "Tb322fcHidDevice.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcInput.cpp", output / "Tb322fcInput.o", cxx_flags, False),
    ]

    def compile_one(item):
        record, src, obj, extra, c_only = item
        cmd = build_compile_cmd(record, src, obj, includes, extra, c_only=c_only)
        res = subprocess.run(cmd, cwd=record["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{src.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{src.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), src.name)
        return obj

    max_workers = int(os.environ.get("JOBS", "4"))
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, max_workers)) as pool:
        objects = list(pool.map(compile_one, jobs))

    coalesce_weak_for_fixup_chains(tree, output, objects, "tb322fc-input")
    pack_archive_and_invalidate(tree, output / "libTb322fcInput.a", objects, "input")


if __name__ == "__main__":
    main()
