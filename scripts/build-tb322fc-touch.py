#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P Novatek NT36536 touchscreen archive (libTb322fcTouch.a)."""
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
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)

EXPECTED_FW_NAME = "novatek_ts_csot_3k_fw.bin"
EXPECTED_FW_LEN = 253952
EXPECTED_FW_SHA256 = "413216d0e8738078414fa681262439ab6d1c181f02974215e0394f102fcc08dc"


def emit_fw_c(fw_dir: Path, out_c: Path) -> None:
    fw_path = fw_dir / EXPECTED_FW_NAME
    if not fw_path.is_file():
        raise SystemExit(
            f"Missing TB322FC touch firmware {fw_path}. "
            "Set TB322FC_GPU_FW_DIR to the decrypted private firmware directory."
        )
    data = fw_path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if len(data) != EXPECTED_FW_LEN or digest != EXPECTED_FW_SHA256:
        raise SystemExit(
            f"Touch firmware mismatch for {fw_path}: len={len(data)} (want {EXPECTED_FW_LEN}), "
            f"sha256={digest} (want {EXPECTED_FW_SHA256})"
        )
    lines = [
        "/* Generated at build time from private TB322FC firmware; never commit. */",
        "#include <stdint.h>",
        f"const uint32_t tb322fc_nt36536_fw_len = {len(data)}u;",
        '__attribute__((section("__DATA,__const"))) const uint8_t tb322fc_nt36536_fw[] = {',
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
        raise SystemExit("TB322FC_GPU_FW_DIR must be set to build libTb322fcTouch.a")
    fw_dir = Path(fw_env)

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_touch = piano_repo / "package/PianoTouch"
    if not (piano_touch / "GeniSpi.c").is_file():
        raise SystemExit(f"Missing PianoTouch checkout under {piano_touch} (commit {lock['piano_a830']['commit']})")

    output = tree / "build/tb322fc-touch"
    gen_dir = output / "gen"
    gen_dir.mkdir(parents=True, exist_ok=True)

    # Provide ../PianoAuto/TouchRotation.h relative to gen/PianoTouch? Easier: copy TouchHid.h
    # with local TouchRotation.h include in gen_dir so TouchHid.h resolves cleanly without PianoAuto.
    touch_hid_src = (piano_touch / "TouchHid.h").read_text()
    touch_hid_patched = touch_hid_src.replace('#include "../PianoAuto/TouchRotation.h"', '#include "TouchRotation.h"')
    (gen_dir / "TouchHid.h").write_text(touch_hid_patched)

    fw_c = gen_dir / "Tb322fcTouchFw.c"
    emit_fw_c(fw_dir, fw_c)

    board_dir = device / "package/Tb322fcTouch"
    includes = [
        gen_dir,
        board_dir,
        device / "package/Tb322fcInput",
        piano_touch,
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
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]

    jobs = [
        (c_record, piano_touch / "GeniSpi.c", output / "GeniSpi.o", c_flags, True),
        (c_record, fw_c, output / "Tb322fcTouchFw.o", c_flags, True),
        (cxx_record, board_dir / "Tb322fcTouch.cpp", output / "Tb322fcTouch.o", cxx_flags, False),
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

    coalesce_weak_for_fixup_chains(tree, output, objects, "tb322fc-touch")
    pack_archive_and_invalidate(tree, output / "libTb322fcTouch.a", objects, "touch")


if __name__ == "__main__":
    main()
