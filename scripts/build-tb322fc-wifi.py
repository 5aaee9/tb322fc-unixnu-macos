#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P WCN7861 "Peach" Wi-Fi archive (libTb322fcWifi.a)."""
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


def emit_wifi_slots(device: Path, gen_dir: Path) -> None:
    abi = json.loads((device / "scripts/net-ether-26C5035r.json").read_text())
    b = abi["bindings"]
    ctrl_divs = ", ".join(f"{int(d, 16):#06x}" for _, d in abi["slots"])
    iface_divs = ", ".join(f"{int(d, 16):#06x}" for _, d in abi["interface_slots"])
    (gen_dir / "Tb322fcWifiSlots.h").write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        f'#define TB322FC_WIFI_METACLASS_VA {int(b["__ZN20IOEthernetController10gMetaClassE"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_VTABLE_VA {int(abi["vtable"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_C2_VA {int(b["__ZN20IOEthernetControllerC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_INSTANCE_SIZE {int(abi["instance_size"], 16):#x}U\n'
        f'#define TB322FC_WIFI_SLOT_COUNT {len(abi["slots"])}U\n'
        f'#define TB322FC_WIFI_IFACE_METACLASS_VA {int(b["__ZN19IOEthernetInterface10gMetaClassE"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_IFACE_VTABLE_VA {int(abi["interface_vtable"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_IFACE_C2_VA {int(b["__ZN19IOEthernetInterfaceC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_IFACE_INSTANCE_SIZE {int(abi["interface_instance_size"], 16):#x}U\n'
        f'#define TB322FC_WIFI_IFACE_SLOT_COUNT {len(abi["interface_slots"])}U\n'
        f'#define TB322FC_WIFI_SET_SUBTYPE_VA {int(b["__ZN18IONetworkInterface19setInterfaceSubTypeEj"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_MED_CREATE_VA {int(b["__ZN15IONetworkMedium6mediumEjyjjPKc"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_MED_ADD_VA {int(b["__ZN15IONetworkMedium9addMediumEP12OSDictionaryPKS_"], 16):#x}ULL\n'
        f'#define TB322FC_WIFI_PUB_MED_VA {int(b["__ZN19IONetworkController23publishMediumDictionaryEPK12OSDictionary"], 16):#x}ULL\n'
        f'static const uint16_t tb322fc_wifi_slot_diversity[{len(abi["slots"])}] = {{ {ctrl_divs} }};\n'
        f'static const uint16_t tb322fc_wifi_iface_slot_diversity[{len(abi["interface_slots"])}] = {{ {iface_divs} }};\n'
    )


def patch_piano_wifi(src: Path, dst: Path) -> None:
    text = src.read_text()
    decl_anchor = 'extern "C" {\nextern volatile uint32_t sm8750_gcc_vote_owner;'
    decl_repl = (
        'extern "C" {\n'
        'extern void tb322fc_wifi_send_wlan_pdc_qmp(void);\n'
        'extern void tb322fc_wifi_set_host_sol_low(void);\n'
        'extern volatile uint32_t sm8750_gcc_vote_owner;'
    )
    if decl_anchor not in text:
        raise SystemExit("PianoWifi.cpp extern anchor missing; check upstream pin")
    text = text.replace(decl_anchor, decl_repl, 1)

    power_anchor = (
        "  int rc = piano_wcn_pmu_lock(&gWcn.rails, 1);\n"
        "  if (!rc) {\n"
        "    rc = piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_WLAN);\n"
        "    if (rc) {\n"
        "      power.step = gWcn.rails.step ? gWcn.rails.step : -kStepRailsRead;\n"
        "      power.error = rc == PianoWcnBusy ? kErrRailVote : rc;\n"
        "    } else {\n"
        "      rc = powerUp(power, gHw, opt);\n"
        "      if (rc) wcnPut();\n"
    )
    power_repl = (
        "  int rc = piano_wcn_pmu_lock(&gWcn.rails, 1);\n"
        "  if (!rc) {\n"
        "    tb322fc_wifi_send_wlan_pdc_qmp();\n"
        "    rc = piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_WLAN);\n"
        "    if (rc) {\n"
        "      power.step = gWcn.rails.step ? gWcn.rails.step : -kStepRailsRead;\n"
        "      power.error = rc == PianoWcnBusy ? kErrRailVote : rc;\n"
        "    } else {\n"
        "      rc = powerUp(power, gHw, opt);\n"
        "      if (!rc) tb322fc_wifi_set_host_sol_low();\n"
        "      if (rc) wcnPut();\n"
    )
    if power_anchor not in text:
        raise SystemExit("PianoWifi.cpp powerUp anchor missing; check upstream pin")
    text = text.replace(power_anchor, power_repl, 1)

    dst.write_text(text)


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_record = load_compile_record(tree, "bsd/DEVELOPMENT/bsd_init.o.json")

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_wifi = piano_repo / "package/PianoWifi"
    a830_sm8750 = piano_repo / "package/PianoA830/adreno830/platform/sm8750"
    if not piano_wifi.is_dir():
        raise SystemExit(f"Missing PianoWifi checkout at {piano_wifi} (commit {lock['piano_a830']['commit']})")

    output = tree / "build/tb322fc-wifi"
    gen_dir = output / "gen"
    gen_dir.mkdir(parents=True, exist_ok=True)
    emit_wifi_slots(device, gen_dir)

    patched_wifi = gen_dir / "PianoWifi.cpp"
    patch_piano_wifi(piano_wifi / "PianoWifi.cpp", patched_wifi)

    board_dir = device / "package/Tb322fcWifi"
    includes = [
        gen_dir,
        board_dir,
        piano_wifi,
        a830_sm8750,
        piano_repo / "package/include",
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]

    common_flags = [
        '-DPIANO_KEXT_NAME="WIFI"',
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]
    cxx_flags = common_flags + ["-Dconstinit="]

    # Note: FatVolume.c is already provided by libTb322fcPower.a (byte-identical);
    # WifiFirmware.c is replaced by TB322FC's SHA-256-matched Tb322fcWifiFirmware.cpp.
    jobs: list[tuple[dict, Path, Path, list[str], bool]] = [
        (c_record, piano_wifi / "WifiQrtr.c", output / "WifiQrtr.o", common_flags, True),
        (c_record, piano_wifi / "WifiProfileFile.c", output / "WifiProfileFile.o", common_flags, True),
        (cxx_record, patched_wifi, output / "PianoWifi.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcWifiFirmware.cpp", output / "Tb322fcWifiFirmware.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcWifiBoard.cpp", output / "Tb322fcWifiBoard.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcWifiNet.cpp", output / "Tb322fcWifiNet.o", cxx_flags, False),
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

    deferred = {
        "PianoWifi.cpp": "__GLOBAL__sub_I_PianoWifi.cpp",
        "Tb322fcWifiNet.cpp": "__GLOBAL__sub_I_Tb322fcWifiNet.cpp",
    }

    max_workers = int(os.environ.get("JOBS", "4"))
    objects: list[Path] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, max_workers)) as pool:
        for src, obj in pool.map(compile_one, jobs):
            if src.name in deferred:
                late = obj.with_suffix(".late.o")
                defer_constructor(obj, late, deferred[src.name])
                target.check_object(late.read_bytes(), src.name + " deferred")
                obj = late
            objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "tb322fc-wifi")
    pack_archive_and_invalidate(tree, output / "libTb322fcWifi.a", objects, "wifi")


if __name__ == "__main__":
    main()
