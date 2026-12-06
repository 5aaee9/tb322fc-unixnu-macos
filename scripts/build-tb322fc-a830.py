#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P Adreno 830 kernel driver archive (libTb322fcA830.a).

Compiles the pinned upstream Adreno 830 core + SM8750 platform layer + AdrenoPM4 +
ArmSmmu4K (from .work/UniXNU-xiaomipad8pro/package/PianoA830) together with TB322FC
board inputs, SHA-256-pinned firmware (when TB322FC_GPU_FW_DIR is provided), and
deferred AGXAccelerator (bound dynamically to IOGraphicsFamily IOAccelerator).
"""
from __future__ import annotations

import concurrent.futures
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from tb322fc_archive_util import (
    build_compile_cmd,
    defer_constructor,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)

INHERITED = [
    "NativeAdrenoPublish.cpp",
    "NativeAdrenoUserClient.cpp",
    "NativeAdrenoSubmit.cpp",
    "NativeAdrenoRing.cpp",
    "NativeAdrenoVm.cpp",
    "NativeAdrenoMemory.cpp",
    "NativeAdrenoCpu.cpp",
    "NativeAdrenoSmmuMemory.cpp",
    "NativeAdrenoSmmuContext.cpp",
    "NativeAdrenoGmuContext.cpp",
    "NativeAdrenoGpuContext.cpp",
    "NativeAdrenoGmuMemory.cpp",
    "NativeAdrenoTimer.cpp",
    "NativeAdrenoPwrup.cpp",
    "NativeAdrenoFirmware.cpp",
    "NativeAdrenoFirmwareDefaults.cpp",
    "NativeAdrenoSha256.cpp",
    "NativeAdrenoKernelTime.cpp",
]

GEN8 = [
    "Adreno830Status.cpp",
    "Adreno830Start.cpp",
    "A830Smmu.cpp",
    "A830GmuFirmware.cpp",
    "A830Gmu.cpp",
    "A830Votes.cpp",
    "A830Hfi.cpp",
    "A830Cp.cpp",
    "A830Zap.cpp",
    "A830Irq.cpp",
    "A830Fence.cpp",
    "A830SelfTest.cpp",
    "A830PowerState.cpp",
    "A830Recovery.cpp",
    "A830Dcvs.cpp",
]

PLATFORM = [
    "platform/sm8750/Sm8750GpuPower.c",
    "platform/sm8750/Sm8750Rpmh.c",
    "platform/sm8750/Sm8750Scm.c",
    "platform/sm8750/Sm8750SocInfo.c",
    "platform/sm8750/Sm8750AossQmp.c",
    "platform/sm8750/Sm8750Llcc.c",
    "platform/sm8750/Sm8750Tsens.c",
]


def scan_external_strong_symbols(tree: Path, self_dir: Path) -> set[str]:
    """Collect strong external symbols already defined by sibling archives (e.g. libArmCpu.a)."""
    archives = [
        p for p in sorted((tree / "build").glob("*/*.a"))
        if p.parent.resolve() != self_dir.resolve()
    ]
    if not archives:
        return set()
    out = subprocess.check_output(["xcrun", "nm", "-m", *[str(a) for a in archives]], text=True)
    strong: set[str] = set()
    for line in out.splitlines():
        if " weak external " in line or "(undefined)" in line:
            continue
        if " external " in line:
            sym = line.rsplit(" ", 1)[-1].strip()
            if sym:
                strong.add(sym)
    return strong


def coalesce_weak_for_fixup_chains(tree: Path, self_dir: Path, objects: list[Path]) -> None:
    """Clear N_WEAK_DEF on one copy of each unoverridden extern "C" weak default so arm64e
    ld64 -fixup_chains binds it statically (0 chained fixup imports) without mutating LC_DYSYMTAB."""
    N_STAB, N_PEXT, N_TYPE, N_EXT, N_SECT, N_WEAK_DEF = 0xE0, 0x10, 0x0E, 0x01, 0x0E, 0x0080

    external_strong = scan_external_strong_symbols(tree, self_dir)
    datas = [bytearray(p.read_bytes()) for p in objects]
    defs: dict[str, list[tuple[int, int, int, bool, bool]]] = {}

    for idx, data in enumerate(datas):
        magic, _, _, kind, ncmds = struct.unpack_from("<5I", data, 0)
        if magic != 0xFEEDFACF or kind != 1:
            continue
        off = 32
        symtab = None
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", data, off)
            if cmd == 2:
                symtab = struct.unpack_from("<4I", data, off + 8)
                break
            off += size
        if not symtab:
            continue
        symoff, nsyms, stroff, strsize = symtab
        strings = bytes(data[stroff : stroff + strsize])
        for s in range(nsyms):
            at = symoff + 16 * s
            strx, n_type, _, n_desc, _ = struct.unpack_from("<IBBHQ", data, at)
            if (n_type & N_STAB) or not (n_type & N_EXT) or (n_type & N_TYPE) != N_SECT:
                continue
            name = strings[strx : strings.index(b"\0", strx)].decode("utf-8", errors="ignore")
            defs.setdefault(name, []).append((idx, at, n_desc, bool(n_desc & N_WEAK_DEF), bool(n_type & N_PEXT)))

    modified: set[int] = set()
    strengthened: list[str] = []
    deferred_external: list[str] = []

    for name, entries in sorted(defs.items()):
        if name.startswith("__Z"):
            continue
        strong = [e for e in entries if not e[3]]
        if len(strong) > 1:
            names = ", ".join(objects[e[0]].name for e in strong)
            raise SystemExit(f"tb322fc-a830: duplicate strong symbol {name} in {names}")
        if strong:
            continue
        if name in external_strong:
            deferred_external.append(name)
            continue
        # All copies are weak and no sibling archive provides a strong definition:
        # strengthen the first copy (in-place N_WEAK_DEF clear, keeping LC_DYSYMTAB valid).
        k_idx, k_at, k_desc, k_weak, k_pext = entries[0]
        if k_weak and not k_pext:
            struct.pack_into("<H", datas[k_idx], k_at + 6, k_desc & ~N_WEAK_DEF)
            modified.add(k_idx)
            strengthened.append(name)

    for idx in modified:
        objects[idx].write_bytes(bytes(datas[idx]))
    print(
        f"tb322fc-a830: strengthened {len(strengthened)} weak C defaults; "
        f"left {len(deferred_external)} to sibling archives ({', '.join(deferred_external[:8])})"
    )


def stage_firmware(device: Path, output: Path) -> Path | None:
    pins_path = device / "package/Tb322fcA830/tb322fc-gpu-firmware.json"
    pins = json.loads(pins_path.read_text())["firmware"]["files"]

    gen_dir = output / "gen"
    gen_dir.mkdir(parents=True, exist_ok=True)
    header_lines = [
        "// Generated by scripts/build-tb322fc-a830.py from tb322fc-gpu-firmware.json.",
        "#pragma once",
        "#include <stdint.h>",
    ]
    for name, pin in pins.items():
        digest = bytes.fromhex(pin["sha256"])
        arr = ",".join(f"{b:#04x}" for b in digest)
        header_lines.append(
            f'inline constexpr uint8_t TB322FC_GPU_FW_{pin["header"]}_SHA256[32]={{{arr}}}; // {name}, {pin["bytes"]} B'
        )
    (gen_dir / "Tb322fcGpuFirmwarePins.h").write_text("\n".join(header_lines) + "\n")

    fw_env = os.environ.get("TB322FC_GPU_FW_DIR", "").strip()
    require_fw = os.environ.get("TB322FC_REQUIRE_GPU_FW", "0") == "1"
    fw_c = gen_dir / "Tb322fcA830Firmware.c"
    if not fw_env:
        if require_fw:
            raise SystemExit("TB322FC_REQUIRE_GPU_FW=1 but TB322FC_GPU_FW_DIR is not set")
        fw_c.unlink(missing_ok=True)
        print("tb322fc-a830: no TB322FC_GPU_FW_DIR set; building with weak empty firmware defaults")
        return None

    fw_src_root = Path(fw_env).resolve()
    fw_stage_dir = output / "firmware"
    fw_stage_dir.mkdir(parents=True, exist_ok=True)

    asm_lines = [
        "// Generated by scripts/build-tb322fc-a830.py: pinned TB322FC Adreno 830 firmware images.",
        '__asm__(".section __DATA,__const\\n"',
    ]
    for name, pin in pins.items():
        src = fw_src_root / pin["source"]
        if not src.is_file():
            raise SystemExit(f"Missing TB322FC GPU firmware file: {src}")
        data = src.read_bytes()
        got = hashlib.sha256(data).hexdigest()
        if len(data) != pin["bytes"] or got != pin["sha256"]:
            raise SystemExit(
                f"GPU firmware pin mismatch for {name}: got {len(data)} B sha256={got}, "
                f"expected {pin['bytes']} B sha256={pin['sha256']}"
            )
        dst = fw_stage_dir / name
        if not dst.is_file() or dst.read_bytes() != data:
            shutil.copyfile(src, dst)
        label = "_" + pin["symbol"]
        asm_lines.append(f'    ".p2align 12\\n.globl {label}\\n{label}:\\n.incbin \\"{dst.resolve()}\\"\\n"')
        asm_lines.append(f'    ".p2align 3\\n.globl {label}_size\\n{label}_size:\\n.quad {pin["bytes"]}\\n"')
    asm_lines.append("    );")
    fw_c.write_text("\n".join(asm_lines) + "\n")
    print(f"tb322fc-a830: verified and staged 4 pinned TB322FC Adreno 830 firmware images into {fw_stage_dir}")
    return fw_c


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_record = load_compile_record(tree, "bsd/DEVELOPMENT/bsd_init.o.json")

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_pkg = piano_repo / "package/PianoA830"
    a830_dir = piano_pkg / "adreno830"
    kits_dir = piano_pkg / "kits"
    if not a830_dir.is_dir():
        raise SystemExit(
            f"Missing pinned UniXNU-xiaomipad8pro checkout at {piano_repo} "
            f"(expected commit {lock['piano_a830']['commit']})"
        )

    output = tree / "build/tb322fc-a830"
    output.mkdir(parents=True, exist_ok=True)
    fw_c = stage_firmware(device, output)

    board_dir = device / "package/Tb322fcA830"
    includes = [
        output / "gen",
        board_dir,
        a830_dir,
        a830_dir / "platform/sm8750",
        piano_pkg / "board",
        piano_repo / "package/include",
        kits_dir / "AdrenoPM4",
        kits_dir / "ArmSmmu4K",
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]

    common_flags = [
        "-DADRENO830_MACOS=1",
        "-Dconstinit=",
        "-DPIANO_KEXT_NAME=\"A830\"",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]

    jobs: list[tuple[dict, Path, Path, list[str], bool]] = []
    inherited_list = [s for s in INHERITED if not (fw_c is not None and s == "NativeAdrenoFirmwareDefaults.cpp")]
    for name in inherited_list + GEN8:
        src = a830_dir / name
        jobs.append((cxx_record, src, output / (src.stem + ".o"), common_flags, False))

    for rel in PLATFORM:
        src = a830_dir / rel
        jobs.append((c_record, src, output / (src.stem + ".o"), common_flags, True))

    for src in [kits_dir / "AdrenoPM4/AdrenoPM4.c", *sorted((kits_dir / "ArmSmmu4K").glob("ArmSmmu4K*.c"))]:
        jobs.append((c_record, src, output / (src.stem + ".o"), common_flags, True))

    for name in ("Tb322fcA830Board.cpp", "Tb322fcA830Accel.cpp", "Tb322fcA830Start.cpp"):
        src = board_dir / name
        jobs.append((cxx_record, src, output / (src.stem + ".o"), common_flags, False))

    if fw_c is not None:
        jobs.append((c_record, fw_c, output / "Tb322fcA830Firmware.o", common_flags, True))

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
            if src.name == "Tb322fcA830Accel.cpp":
                late = obj.with_suffix(".late.o")
                defer_constructor(obj, late, "__GLOBAL__sub_I_Tb322fcA830Accel.cpp")
                target.check_object(late.read_bytes(), src.name + " deferred")
                obj = late
            objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects)
    pack_archive_and_invalidate(tree, output / "libTb322fcA830.a", objects, "a830")


if __name__ == "__main__":
    main()
