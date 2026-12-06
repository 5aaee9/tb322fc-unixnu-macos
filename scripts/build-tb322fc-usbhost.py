#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P USB Host + AppleUSBXHCI adoption archive (libTb322fcUsbHost.a)."""
from __future__ import annotations

import concurrent.futures
import json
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


def emit_xhci_slots(piano_repo: Path, gen_dir: Path) -> None:
    abi_path = piano_repo / "data/usb-xhci/abi-26C5035r-mac17j.json"
    if not abi_path.is_file():
        raise SystemExit(f"Missing AppleUSBXHCI ABI fixture: {abi_path}")
    abi = json.loads(abi_path.read_text())
    b = abi["bindings"]
    divs = ", ".join(f"{int(slot[1], 16):#06x}" for slot in abi["slots"])
    (gen_dir / "Tb322fcXhciSlots.h").write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        f'#define TB322FC_XHCI_METACLASS_VA {int(b["__ZN12AppleUSBXHCI10gMetaClassE"], 16):#x}ULL\n'
        f'#define TB322FC_XHCI_VTABLE_VA {int(abi["vtable"], 16):#x}ULL\n'
        f'#define TB322FC_XHCI_C2_VA {int(b["__ZN12AppleUSBXHCIC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define TB322FC_XHCI_INSTANCE_SIZE {int(abi["instance_size"], 16):#x}U\n'
        f'#define TB322FC_XHCI_SLOT_COUNT {len(abi["slots"])}U\n'
        f'static const uint16_t tb322fc_xhci_slot_diversity[{len(abi["slots"])}] = {{ {divs} }};\n'
    )


def patch_piano_usbhost(src: Path, dst: Path) -> None:
    text = src.read_text()

    decl_anchor = 'extern "C" {\n// Post-mortem breadcrumb'
    decl_repl = (
        'extern "C" {\n'
        'extern bool tb322fc_xhcihost_register(void);\n'
        'extern uint32_t tb322fc_usb_default_port(void);\n'
        'extern void tb322fc_usb_select_port(uint32_t port);\n'
        '// Post-mortem breadcrumb'
    )
    if decl_anchor not in text:
        raise SystemExit("PianoUsbHost.cpp extern anchor missing; check upstream pin")
    text = text.replace(decl_anchor, decl_repl, 1)

    # TB322FC desktop defaults (still overridable by explicit boot-args):
    #   delay=8s (let ADSP/UFS settle), watch=30s, back=0 (keep host permanently),
    #   attach=2 (direct allocation of runtime-adopted PianoXhciHost), a2=1 (our DWC3 hi-lo quirk subclass).
    for old_line, new_line in (
        ('  gArgs.delay = bootArg("piano-usbhost-delay", 0);', '  gArgs.delay = bootArg("piano-usbhost-delay", 8);'),
        ('  gArgs.spmi = bootArg("piano-usbhost-spmi", bootArg("piano-power", 0) ? 0 : 1);',
         '  gArgs.spmi = bootArg("piano-usbhost-spmi", bootArg("tb322fc-power", 0) ? 0 : 1);'),
        ('  gArgs.watch = bootArg("piano-usbhost-watch", 300);', '  gArgs.watch = bootArg("piano-usbhost-watch", 30);'),
        ('  gArgs.attach = bootArg("piano-usbhost-attach", 1);', '  gArgs.attach = bootArg("piano-usbhost-attach", 2);'),
        ('  gArgs.a2 = bootArg("piano-usbhost-a2", 0) != 0;', '  gArgs.a2 = bootArg("piano-usbhost-a2", 1) != 0;'),
    ):
        if old_line not in text:
            raise SystemExit(f"PianoUsbHost.cpp default anchor missing: {old_line}")
        text = text.replace(old_line, new_line, 1)

    # Ensure runtime-adopted PianoXhciHost is registered when controllerClassPresent() runs.
    ctrl_anchor = (
        "bool controllerClassPresent()\n"
        "{\n"
        "  const OSReturn loaded = OSKextLoadKextWithIdentifier(controllerKext());\n"
    )
    ctrl_repl = (
        "bool controllerClassPresent()\n"
        "{\n"
        "  if (gArgs.a2) (void)tb322fc_xhcihost_register();\n"
        "  const OSReturn loaded = gArgs.a2 ? kOSReturnSuccess : OSKextLoadKextWithIdentifier(controllerKext());\n"
    )
    if ctrl_anchor not in text:
        raise SystemExit("PianoUsbHost.cpp controllerClassPresent anchor missing; check upstream pin")
    text = text.replace(ctrl_anchor, ctrl_repl, 1)

    # Select TB322FC dual USB-C port mux (TLMM GPIO 29) and allow permanent host sessions
    # (gHostDeadline == 0 when piano-usbhost-back=0 on desktop builds without PianoDwc3).
    sw_anchor = (
        "bool hostSwitchLogged(SwitchResult &sw)\n"
        "{\n"
        "  if (!gHostDeadline || nowMs() >= gHostDeadline) {"
    )
    sw_repl = (
        "bool hostSwitchLogged(SwitchResult &sw)\n"
        "{\n"
        "  tb322fc_usb_select_port(tb322fc_usb_default_port());\n"
        "  if (gHostDeadline && nowMs() >= gHostDeadline) {"
    )
    if sw_anchor not in text:
        raise SystemExit("PianoUsbHost.cpp hostSwitchLogged anchor missing; check upstream pin")
    text = text.replace(sw_anchor, sw_repl, 1)

    dst.write_text(text)


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_usbhost = piano_repo / "package/PianoUsbHost"
    if not piano_usbhost.is_dir():
        raise SystemExit(f"Missing PianoUsbHost checkout at {piano_usbhost} (commit {lock['piano_a830']['commit']})")

    output = tree / "build/tb322fc-usbhost"
    gen_dir = output / "gen"
    gen_dir.mkdir(parents=True, exist_ok=True)
    emit_xhci_slots(piano_repo, gen_dir)

    patched_usbhost = gen_dir / "PianoUsbHost.cpp"
    patch_piano_usbhost(piano_usbhost / "PianoUsbHost.cpp", patched_usbhost)

    board_dir = device / "package/Tb322fcUsbHost"
    includes = [
        gen_dir,
        board_dir,
        piano_usbhost,
        piano_repo / "package/PianoXhciHost",
        piano_repo / "package/PianoDwc3",
        piano_repo / "package/PianoPower",
        piano_repo / "package/common",
        piano_repo / "package/include",
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]

    cxx_flags = [
        '-DPIANO_KEXT_NAME="USBH"',
        "-Dconstinit=",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]

    jobs: list[tuple[dict, Path, Path, list[str], bool]] = [
        (cxx_record, patched_usbhost, output / "PianoUsbHost.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcXhciHost.cpp", output / "Tb322fcXhciHost.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcUsbHostBoard.cpp", output / "Tb322fcUsbHostBoard.o", cxx_flags, False),
    ]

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
            if src.name == "PianoUsbHost.cpp":
                late = obj.with_suffix(".late.o")
                defer_constructor(obj, late, "__GLOBAL__sub_I_PianoUsbHost.cpp")
                target.check_object(late.read_bytes(), src.name + " deferred")
                obj = late
            objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "tb322fc-usbhost")
    pack_archive_and_invalidate(tree, output / "libTb322fcUsbHost.a", objects, "usbhost")


if __name__ == "__main__":
    main()
