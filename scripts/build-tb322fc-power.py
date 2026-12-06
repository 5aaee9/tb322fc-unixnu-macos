#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P ADSP + Battery + UCSI Relay archive (libTb322fcPower.a)."""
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
    defer_constructor,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)

# Note: Sm8750Scm.c is intentionally omitted here because libTb322fcA830.a already
# compiles the byte-identical SM8750 SCM implementation.
PIANO_POWER_C = [
    "QcomRpmh.c",
    "QcomQmp.c",
    "QcomSmem.c",
    "QcomSmp2p.c",
    "QcomGlink.c",
    "QcomMdt.c",
    "QcomQrtr.c",
    "QrtrPorts.c",
    "PianoQrtr.c",
    "FatVolume.c",
    "PianoAdspFirmware.c",
    "UsbcRelay.c",
    "PortEvents.c",
]

PIANO_POWER_CXX = [
    "PianoUsbcRelay.cpp",
]


def patch_piano_adsp(src: Path, dst: Path) -> None:
    text = src.read_text()
    old_carveout = "constexpr uint64_t kAdspBase = 0xb8200000, kAdspSize = 0x5780000, kDtbBase = 0x9ed80000, kDtbSize = 0x80000;"
    new_carveout = "constexpr uint64_t kAdspBase = 0x9ee00000, kAdspSize = 0x3a80000, kDtbBase = 0x9ed80000, kDtbSize = 0x80000;"
    if old_carveout not in text:
        raise SystemExit("PianoAdsp.cpp carveout anchor missing; check upstream pin")
    text = text.replace(old_carveout, new_carveout, 1)

    # Default ADSP boot delay to 5 s (instead of 30 s) so Battery + USB-C UCSI come up quickly.
    old_knobs = "Knobs gKnobs = {30, 0, 1, 1, 1, 0, 0};"
    new_knobs = "Knobs gKnobs = {5, 0, 1, 1, 1, 0, 0};"
    if old_knobs not in text:
        raise SystemExit("PianoAdsp.cpp gKnobs anchor missing; check upstream pin")
    text = text.replace(old_knobs, new_knobs, 1)

    # Reduce console spam during steady state while keeping bring-up stages visible.
    dst.write_text(text)


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_record = load_compile_record(tree, "bsd/DEVELOPMENT/bsd_init.o.json")

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_power = piano_repo / "package/PianoPower"
    if not piano_power.is_dir():
        raise SystemExit(f"Missing PianoPower checkout at {piano_power} (commit {lock['piano_a830']['commit']})")

    output = tree / "build/tb322fc-power"
    gen_dir = output / "gen"
    gen_dir.mkdir(parents=True, exist_ok=True)

    patched_adsp = gen_dir / "PianoAdsp.cpp"
    patch_piano_adsp(piano_power / "PianoAdsp.cpp", patched_adsp)

    board_dir = device / "package/Tb322fcPower"
    includes = [
        gen_dir,
        board_dir,
        piano_power,
        piano_repo / "package/include",
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]

    common_flags = [
        "-DPIANO_KEXT_NAME=\"POWE\"",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]
    cxx_flags = common_flags + ["-Dconstinit="]

    jobs: list[tuple[dict, Path, Path, list[str], bool]] = []
    for name in PIANO_POWER_C:
        src = piano_power / name
        jobs.append((c_record, src, output / (src.stem + ".o"), common_flags, True))

    for name in PIANO_POWER_CXX:
        src = piano_power / name
        jobs.append((cxx_record, src, output / (src.stem + ".o"), cxx_flags, False))

    jobs.append((cxx_record, patched_adsp, output / "PianoAdsp.o", cxx_flags, False))
    jobs.append((c_record, board_dir / "Tb322fcBattmgr.c", output / "Tb322fcBattmgr.o", common_flags, True))
    jobs.append((cxx_record, board_dir / "Tb322fcBattery.cpp", output / "Tb322fcBattery.o", cxx_flags, False))

    def compile_one(item: tuple[dict, Path, Path, list[str], bool]) -> tuple[Path, Path]:
        record, src, obj, extra, c_only = item
        cmd = build_compile_cmd(record, src, obj, includes, extra, c_only=c_only)
        res = subprocess.run(cmd, cwd=record["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{src.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{src.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), src.name)
        return src, obj

    max_workers = int(os.environ.get("JOBS", "4"))
    objects: list[Path] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, max_workers)) as pool:
        for src, obj in pool.map(compile_one, jobs):
            if src.name == "Tb322fcBattery.cpp":
                late = obj.with_suffix(".late.o")
                defer_constructor(obj, late, "__GLOBAL__sub_I_Tb322fcBattery.cpp")
                target.check_object(late.read_bytes(), src.name + " deferred")
                obj = late
            objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "tb322fc-power")
    pack_archive_and_invalidate(tree, output / "libTb322fcPower.a", objects, "power")


if __name__ == "__main__":
    main()
