#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P Secondary MI2S + dual AW88461 audio archive (libTb322fcAudio.a)."""
from __future__ import annotations

import concurrent.futures
import hashlib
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

EXPECTED_ACF_REL = "awinic/y700-gen4-speakers.bin"
EXPECTED_ACF_LEN = 1792
EXPECTED_ACF_SHA256 = "9f2a14b4148c7dc4bc54f3a38d859a4939101e0e32387a626d62237b88074bb4"


def emit_acf_c(fw_dir: Path, out_c: Path) -> None:
    acf_path = fw_dir / EXPECTED_ACF_REL
    if not acf_path.is_file():
        raise SystemExit(
            f"Missing TB322FC speaker tuning file {acf_path}. "
            "Set TB322FC_GPU_FW_DIR to the decrypted private firmware directory."
        )
    data = acf_path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if len(data) != EXPECTED_ACF_LEN or digest != EXPECTED_ACF_SHA256:
        raise SystemExit(
            f"Speaker ACF mismatch for {acf_path}: len={len(data)} (want {EXPECTED_ACF_LEN}), "
            f"sha256={digest} (want {EXPECTED_ACF_SHA256})"
        )
    lines = [
        "/* Generated at build time from private TB322FC speaker ACF; never commit. */",
        "#include <stdint.h>",
        f"const uint32_t tb322fc_aw88461_acf_len = {len(data)}u;",
        '__attribute__((section("__DATA,__const"))) const uint8_t tb322fc_aw88461_acf[] = {',
    ]
    for off in range(0, len(data), 16):
        chunk = data[off : off + 16]
        lines.append("  " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")
    out_c.write_text("\n".join(lines) + "\n")


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_record = load_compile_record(tree, "bsd/DEVELOPMENT/bsd_init.o.json")

    fw_env = os.environ.get("TB322FC_GPU_FW_DIR", "").strip()
    if not fw_env:
        raise SystemExit("TB322FC_GPU_FW_DIR must be set to build libTb322fcAudio.a")
    fw_dir = Path(fw_env)

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_audio = piano_repo / "package/PianoAudio"
    if not (piano_audio / "PianoAudioDevice.cpp").is_file():
        raise SystemExit(f"Missing PianoAudio checkout under {piano_audio} (commit {lock['piano_a830']['commit']})")

    output = tree / "build/tb322fc-audio"
    gen_dir = output / "gen"
    gen_dir.mkdir(parents=True, exist_ok=True)

    acf_c = gen_dir / "Tb322fcAudioFw.c"
    emit_acf_c(fw_dir, acf_c)

    # Replace float/double math in AudioControl.h::piano_audio_input_percent with pure integer
    # IEEE-754 decoding so arm64e kernel builds emit zero _fma/_fmaf/soft-fp imports.
    audio_ctrl = (piano_audio / "AudioControl.h").read_text()
    old_fn = (
        "static inline int piano_audio_input_percent(uint64_t raw)\n"
        "{\n"
        "    if (raw <= 100) return (int)raw;\n"
        "    if (raw >> 32) {\n"
        "        union { uint64_t u; double d; } d = {raw};\n"
        "        return d.d >= 0.0 && d.d <= 1.0 ? (int)(d.d * 100.0 + 0.5) : -1;\n"
        "    }\n"
        "    union { uint32_t u; float f; } f = {(uint32_t)raw};\n"
        "    /* Integer garbage must not become a subnormal Float32 zero. */\n"
        "    return (f.u & 0x7f800000U) && f.f >= 0.0f && f.f <= 1.0f ? (int)(f.f * 100.0f + 0.5f) : -1;\n"
        "}\n"
    )
    new_fn = (
        "static inline int piano_audio_input_percent(uint64_t raw)\n"
        "{\n"
        "    if (raw <= 100) return (int)raw;\n"
        "    if (raw >> 32) {\n"
        "        if (raw >> 63) return -1;\n"
        "        int exp = (int)((raw >> 52) & 0x7ffU) - 1023;\n"
        "        uint64_t frac = raw & ((1ULL << 52) - 1ULL);\n"
        "        if (exp == -1023) return frac == 0 ? 0 : -1;\n"
        "        if (exp > 0 || (exp == 0 && frac != 0)) return -1;\n"
        "        if (exp == 0) return 100;\n"
        "        if (exp < -10) return 0;\n"
        "        uint64_t mant = (1ULL << 52) | frac;\n"
        "        uint64_t shift = (uint64_t)(52 - exp);\n"
        "        return (int)((mant * 100ULL + (1ULL << (shift - 1))) >> shift);\n"
        "    }\n"
        "    uint32_t u = (uint32_t)raw;\n"
        "    if ((u >> 31) || !(u & 0x7f800000U)) return -1;\n"
        "    int exp = (int)((u >> 23) & 0xffU) - 127;\n"
        "    uint32_t frac = u & ((1U << 23) - 1U);\n"
        "    if (exp > 0 || (exp == 0 && frac != 0)) return -1;\n"
        "    if (exp == 0) return 100;\n"
        "    if (exp < -10) return 0;\n"
        "    uint64_t mant = (1ULL << 23) | frac;\n"
        "    uint64_t shift = (uint64_t)(23 - exp);\n"
        "    return (int)((mant * 100ULL + (1ULL << (shift - 1))) >> shift);\n"
        "}\n"
    )
    if old_fn not in audio_ctrl:
        raise SystemExit("AudioControl.h piano_audio_input_percent anchor missing")
    (gen_dir / "AudioControl.h").write_text(audio_ctrl.replace(old_fn, new_fn, 1))
    # Also copy PianoAudioDevice.cpp into gen_dir so #include "AudioControl.h" resolves to gen_dir first.
    dev_cpp = gen_dir / "PianoAudioDevice.cpp"
    dev_cpp.write_text((piano_audio / "PianoAudioDevice.cpp").read_text())

    board_dir = device / "package/Tb322fcAudio"
    includes = [
        gen_dir,
        board_dir,
        piano_audio,
        piano_repo / "package/include",
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]
    c_flags = [
        "-Os",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-unused-function",
    ]
    cxx_flags = [
        "-Os",
        "-Dconstinit=",
        "-ffp-contract=off",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]

    jobs = [
        (c_record, piano_audio / "PianoGpr.c", output / "PianoGpr.o", c_flags, True),
        (c_record, piano_audio / "PianoAudioReach.c", output / "PianoAudioReach.o", c_flags, True),
        (c_record, piano_audio / "AudioDspLink.c", output / "AudioDspLink.o", c_flags, True),
        (c_record, board_dir / "Tb322fcAudioReach.c", output / "Tb322fcAudioReach.o", c_flags, True),
        (c_record, acf_c, output / "Tb322fcAudioFw.o", c_flags, True),
        (cxx_record, dev_cpp, output / "PianoAudioDevice.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcAw88461.cpp", output / "Tb322fcAw88461.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcAudio.cpp", output / "Tb322fcAudio.o", cxx_flags, False),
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
        compiled = list(pool.map(compile_one, jobs))

    # Defer PianoAudioDevice.cpp OSMetaClass constructor so it runs inside preModLoad/postModLoad.
    objects = []
    for obj in compiled:
        if obj.name == "PianoAudioDevice.o":
            late = obj.with_suffix(".late.o")
            defer_constructor(obj, late, "__GLOBAL__sub_I_PianoAudioDevice.cpp")
            target.check_object(late.read_bytes(), "PianoAudioDevice.cpp deferred")
            objects.append(late)
        else:
            objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "tb322fc-audio")
    pack_archive_and_invalidate(tree, output / "libTb322fcAudio.a", objects, "audio")


if __name__ == "__main__":
    main()
