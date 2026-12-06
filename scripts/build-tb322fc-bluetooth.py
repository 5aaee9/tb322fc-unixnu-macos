#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB322FC SM8750P WCN7861 Bluetooth archive (libTb322fcBluetooth.a)."""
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

BT_FW_SPECS = [
    ("qca/brhbtfw20.tlv", "tb322fc_bt_fw", 219296,
     "837aea39d33e95a4ba272ef2a2306e5ecf9848853332d2f7b8002901d6af771d"),
    ("qca/brhbtnv20.bin", "tb322fc_bt_nvm", 13319,
     "f91354b0872f1f7680142df6852b2c8e67e3151ee2ad406b3d183a2fb539702e"),
]


def must_replace(text: str, old: str, new: str, label: str) -> str:
    if old not in text:
        raise SystemExit(f"TB322FC Bluetooth patch failed ({label}): target snippet not found")
    return text.replace(old, new, 1)


def emit_bt_fw_c(fw_dir: Path, out_c: Path) -> None:
    lines = [
        "/* Generated at build time from private TB322FC WCN7861 Bluetooth firmware; never commit. */",
        "#include <stdint.h>",
    ]
    for rel, sym, exp_len, exp_sha in BT_FW_SPECS:
        path = fw_dir / rel
        if not path.is_file():
            raise SystemExit(
                f"Missing TB322FC BT firmware {path}. "
                "Set TB322FC_GPU_FW_DIR to the decrypted private firmware directory."
            )
        data = path.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        if len(data) != exp_len or digest != exp_sha:
            raise SystemExit(
                f"BT firmware mismatch for {path}: len={len(data)} (want {exp_len}), "
                f"sha256={digest} (want {exp_sha})"
            )
        lines.append(f"const uint32_t {sym}_len = {len(data)}u;")
        lines.append(f'__attribute__((section("__DATA,__const"))) const uint8_t {sym}[] = {{')
        for off in range(0, len(data), 16):
            chunk = data[off : off + 16]
            lines.append("  " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
        lines.append("};")
    out_c.write_text("\n".join(lines) + "\n")


def patch_qca_codec(src: Path, dst: Path) -> None:
    text = src.read_text()

    # 1. Add skipBaudCmd flag to SetupOptions for WCN7861 Peach (baud set by peripheral handshake).
    text = must_replace(
        text,
        "  bool peri = true;                     // the WCN7860 peripheral baud frame\n",
        "  bool peri = true;                     // the WCN7860 peripheral baud frame\n"
        "  bool skipBaudCmd = false;             // TB322FC WCN7861: peripheral protocol already switched baud\n",
        "QcaCodec skipBaudCmd option",
    )

    # 2. Support WCN7861 Peach ("brhbtfw20.tlv" / "brhbtnv20.bin") alongside WCN7860 ("gngbtfw...").
    text = must_replace(
        text,
        "inline bool rampatchName(char *out, size_t cap, uint8_t rom)\n",
        "inline bool isWcn7861Peach(const QcaVersion &v) {\n"
        "  return (v.soc == 0x40210200u || v.soc == 0x40210100u);\n"
        "}\n"
        "inline bool rampatchName(char *out, size_t cap, uint8_t rom)\n",
        "QcaCodec isWcn7861Peach helper",
    )

    # 3. WCN7861 NVM patching: do not set legacy tag 17 bit 7; clear/set WCN7861 tag 27 byte[1] bit 0.
    text = must_replace(
        text,
        "inline NvmInfo patchNvm(uint8_t *f, size_t n, uint8_t baud, int ibs, int deepSleep)\n",
        "inline NvmInfo patchNvm(uint8_t *f, size_t n, uint8_t baud, int ibs, int deepSleep, bool peach = false)\n",
        "QcaCodec patchNvm peach parameter",
    )
    text = must_replace(
        text,
        "      if (ibs == 1) d[0] = uint8_t(d[0] | 0x80u);\n"
        "      else if (ibs == 0) d[0] = uint8_t(d[0] & ~0x80u);\n",
        "      if (!peach) {\n"
        "        if (ibs == 1) d[0] = uint8_t(d[0] | 0x80u);\n"
        "        else if (ibs == 0) d[0] = uint8_t(d[0] & ~0x80u);\n"
        "      }\n",
        "QcaCodec tag17 peach guard",
    )
    text = must_replace(
        text,
        "      if (deepSleep == 1) d[0] = uint8_t(d[0] | 0x01u);\n"
        "      else if (deepSleep == 0) d[0] = uint8_t(d[0] & ~0x01u);\n",
        "      if (deepSleep == 1) d[0] = uint8_t(d[0] | 0x01u);\n"
        "      else if (deepSleep == 0) d[0] = uint8_t(d[0] & ~0x01u);\n"
        "      if (peach && tagLen >= 2u) {\n"
        "        if (ibs == 1) d[1] = uint8_t(d[1] | 0x01u);\n"
        "        else if (ibs == 0) d[1] = uint8_t(d[1] & ~0x01u);\n"
        "      }\n",
        "QcaCodec tag27 peach IBS bit",
    )

    # 4. Skip 0xfc48 when WCN7861 peripheral handshake already set operating baud (or Peach tuple).
    text = must_replace(
        text,
        "  if (target != 115200u) {\n",
        "  const bool peach = isWcn7861Peach(r.version);\n"
        "  if (o.skipBaudCmd || peach) {\n"
        "    r.baud = target;\n"
        "    r.versionAtSpeed = r.version;\n"
        "  } else if (target != 115200u) {\n",
        "QcaCodec skip 0xfc48 on Peach",
    )

    # 5. Use brhbtfw20.tlv & brhbtnv20.bin on WCN7861 Peach.
    text = must_replace(
        text,
        "  if (!rampatchName(r.rampatch, sizeof r.rampatch, r.version.romCode)) return s.fail(kStepRampatch, kSetupArgument);\n",
        "  if (peach) {\n"
        "    size_t at = 0; r.rampatch[0] = 0;\n"
        "    if (!detail::put(r.rampatch, sizeof r.rampatch, at, \"brhbtfw20.tlv\")) return s.fail(kStepRampatch, kSetupArgument);\n"
        "  } else if (!rampatchName(r.rampatch, sizeof r.rampatch, r.version.romCode)) return s.fail(kStepRampatch, kSetupArgument);\n",
        "QcaCodec Peach rampatch filename",
    )
    text = must_replace(
        text,
        "  if (!nvmName(r.nvm, sizeof r.nvm, r.version.romCode, r.boardId)) return s.fail(kStepNvm, kSetupArgument);\n"
        "  if (io.fwSize(io.ctx, r.nvm, &bytes)) {\n"
        "    if (!nvmName(r.nvm, sizeof r.nvm, r.version.romCode, 0)) return s.fail(kStepNvm, kSetupArgument);\n"
        "    r.nvmFallback = true;\n"
        "    if (io.fwSize(io.ctx, r.nvm, &bytes)) return s.fail(kStepNvm, kSetupNoFile);\n"
        "  }\n",
        "  if (peach) {\n"
        "    size_t at = 0; r.nvm[0] = 0;\n"
        "    if (!detail::put(r.nvm, sizeof r.nvm, at, \"brhbtnv20.bin\")) return s.fail(kStepNvm, kSetupArgument);\n"
        "    if (io.fwSize(io.ctx, r.nvm, &bytes)) return s.fail(kStepNvm, kSetupNoFile);\n"
        "  } else {\n"
        "    if (!nvmName(r.nvm, sizeof r.nvm, r.version.romCode, r.boardId)) return s.fail(kStepNvm, kSetupArgument);\n"
        "    if (io.fwSize(io.ctx, r.nvm, &bytes)) {\n"
        "      if (!nvmName(r.nvm, sizeof r.nvm, r.version.romCode, 0)) return s.fail(kStepNvm, kSetupArgument);\n"
        "      r.nvmFallback = true;\n"
        "      if (io.fwSize(io.ctx, r.nvm, &bytes)) return s.fail(kStepNvm, kSetupNoFile);\n"
        "    }\n"
        "  }\n",
        "QcaCodec Peach NVM filename",
    )
    text = must_replace(
        text,
        "  r.nvmInfo = patchNvm(nvmBuffer, bytes, uint8_t(code), o.ibs, o.deepSleep);\n",
        "  r.nvmInfo = patchNvm(nvmBuffer, bytes, uint8_t(code), o.ibs, o.deepSleep, peach);\n",
        "QcaCodec patchNvm peach flag",
    )

    dst.write_text(text)


def patch_bt_bringup(src: Path, dst: Path) -> None:
    text = src.read_text()
    text = must_replace(
        text,
        "inline int controllerUp(Bringup &b, const Hw &hw, const Options &o, const FwIo &fw, uint8_t *nvm, size_t nvmCap)\n",
        "}  // namespace pianobt\n"
        '#include "Tb322fcWcn7861Peri.h"\n'
        "namespace pianobt {\n\n"
        "inline int controllerUp(Bringup &b, const Hw &hw, const Options &o, const FwIo &fw, uint8_t *nvm, size_t nvmCap)\n",
        "BtBringup include Tb322fcWcn7861Peri.h before controllerUp",
    )
    text = must_replace(
        text,
        "  const SetupIo io = portSetupIo(ps);\n"
        "  const int rc = qcaSetup(io, o.setup, b.setup, nvm, nvmCap);\n",
        "  bool periBaudSet = false;\n"
        "  const int periRc = tb322fcWcn7861PeriSetup(b.port, fw, o.setup.operBaud, periBaudSet);\n"
        "  if (periRc < 0) {\n"
        "    b.setup.step = -401;\n"
        "    b.setup.error = kSetupTransport;\n"
        "    safeOff(b, hw, o);\n"
        "    return kBtSetup;\n"
        "  }\n"
        "  SetupOptions setupOpt = o.setup;\n"
        "  if (periBaudSet) setupOpt.skipBaudCmd = true;\n"
        "  const SetupIo io = portSetupIo(ps);\n"
        "  const int rc = qcaSetup(io, setupOpt, b.setup, nvm, nvmCap);\n",
        "BtBringup WCN7861 peripheral setup hook",
    )
    dst.write_text(text)


def patch_piano_bluetooth(src: Path, dst: Path) -> None:
    text = src.read_text()

    # 1. Declare TB322FC hooks (AOSS QMP wlan_pdc + embedded BT firmware lookup).
    text = must_replace(
        text,
        'extern "C" {\n// Post-mortem breadcrumb',
        'extern "C" {\n'
        'extern void tb322fc_wifi_send_wlan_pdc_qmp(void);\n'
        'extern int tb322fc_bt_embedded_stat(const char *name, uint32_t *bytes);\n'
        'extern int tb322fc_bt_embedded_read(const char *name, uint32_t offset, uint8_t *to, uint32_t n);\n'
        '// Post-mortem breadcrumb',
        "PianoBluetooth extern hooks",
    )

    # 2. Default to level 5 (overridable by tb322fc-bt / piano-bt) and 25s delay when piano-wifi runs.
    text = must_replace(
        text,
        '  gArgs.level = bootArg("piano-bt", 0);\n',
        '  gArgs.level = bootArg("piano-bt", bootArg("tb322fc-bt", 5));\n',
        "PianoBluetooth default level 5",
    )
    text = must_replace(
        text,
        '  gArgs.delay = gArgs.delayDefaulted ? (gArgs.level >= 2 && bootArg("piano-wifi", 0) >= 1 ? 30 : 0) : v;\n',
        '  gArgs.delay = gArgs.delayDefaulted ? (gArgs.level >= 2 && bootArg("piano-wifi", 0) >= 1 ? 25 : 0) : v;\n',
        "PianoBluetooth default delay 25s",
    )

    # 3. Send TB322FC AOSS QMP wlan_pdc messages inside PMU lock right before piano_wcn_rails_get.
    text = must_replace(
        text,
        "  return piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_BT);\n",
        "  tb322fc_wifi_send_wlan_pdc_qmp();\n"
        "  return piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_BT);\n",
        "PianoBluetooth wlan_pdc QMP hook",
    )

    # 4. Check embedded TB322FC brhbtfw20.tlv / brhbtnv20.bin first in fwSize & fwRead.
    text = must_replace(
        text,
        "int fwSize(void *, const char *name, uint32_t *bytes)\n"
        "{\n"
        "  const int rc = piano_bt_firmware_stat(name, bytes);\n"
        '  note("firmware: %s %s", name, rc ? "not on the partition" : "found");\n'
        "  return rc;\n"
        "}\n",
        "int fwSize(void *, const char *name, uint32_t *bytes)\n"
        "{\n"
        "  if (tb322fc_bt_embedded_stat(name, bytes) == 0) {\n"
        '    note("firmware: %s found (embedded %u bytes)", name, bytes ? *bytes : 0u);\n'
        "    return 0;\n"
        "  }\n"
        "  const int rc = piano_bt_firmware_stat(name, bytes);\n"
        '  note("firmware: %s %s", name, rc ? "not on the partition" : "found");\n'
        "  return rc;\n"
        "}\n",
        "PianoBluetooth fwSize embedded lookup",
    )
    text = must_replace(
        text,
        "int fwRead(void *, const char *name, uint32_t offset, uint8_t *to, uint32_t n)\n"
        "{\n"
        "  if (strncmp(gFw.name, name, sizeof gFw.name)) {\n",
        "int fwRead(void *, const char *name, uint32_t offset, uint8_t *to, uint32_t n)\n"
        "{\n"
        "  if (tb322fc_bt_embedded_read(name, offset, to, n) == 0) return 0;\n"
        "  if (strncmp(gFw.name, name, sizeof gFw.name)) {\n",
        "PianoBluetooth fwRead embedded lookup",
    )

    # 5. Allow level 5 to proceed with embedded firmware even if bluetooth_a FAT32 partition is absent.
    text = must_replace(
        text,
        "    if (rc) {\n"
        '      note("level 4 not run: no firmware partition (%d: %s); %s", rc, piano_bt_firmware_error(rc),\n'
        '           fTransport ? "level 5 refused before power/UART" : "continuing only to level 3");\n'
        "      if (fTransport) {\n"
        '        stage(-500, "bt-path3: firmware unavailable; no power/UART/controller attempted");\n'
        "        transportResult();\n"
        "        return;\n"
        "      }\n"
        "      level = 3;\n"
        "    }\n",
        "    if (rc) {\n"
        '      note("bluetooth_a partition unavailable (%d: %s); using embedded TB322FC WCN7861 firmware", rc, piano_bt_firmware_error(rc));\n'
        "    }\n",
        "PianoBluetooth allow embedded firmware without bluetooth_a",
    )

    # 6. Provide deterministic locally-administered MAC fallback when ADT lacks unique-chip-id.
    text = must_replace(
        text,
        "  const bool ok = d && deriveAddress(static_cast<const uint8_t *>(d->getBytesNoCopy()), d->getLength(), gAddress);\n"
        "  if (e) e->release();\n"
        "  return ok;\n",
        "  bool ok = d && deriveAddress(static_cast<const uint8_t *>(d->getBytesNoCopy()), d->getLength(), gAddress);\n"
        "  if (e) e->release();\n"
        "  if (!ok) {\n"
        "    const uint8_t kFallbackSeed[8] = {'T', 'B', '3', '2', '2', 'F', 'C', 'B'};\n"
        "    ok = deriveAddress(kFallbackSeed, sizeof(kFallbackSeed), gAddress);\n"
        "  }\n"
        "  return ok;\n",
        "PianoBluetooth MAC address fallback",
    )

    # 7. Make /arm-io/bluetooth optional in publishRadio() so TB322FC ADT works cleanly.
    text = must_replace(
        text,
        '  bool ok = node && chosen && node->setProperty("local-mac-address", gAddress, 6) &&\n'
        '            chosen->setProperty("mac-address-bluetooth0", gAddress, 6);\n'
        "  if (node) {\n"
        '    ok = ok && node->setProperty("transport-encoding", &encoding, sizeof encoding) &&\n'
        '               node->setProperty("transport-speed", &baud, sizeof baud);\n'
        "    node->release();\n"
        "  }\n"
        "  if (chosen) chosen->release();\n"
        "  if (!ok) return false;\n",
        "  if (node) {\n"
        '    node->setProperty("local-mac-address", gAddress, 6);\n'
        '    node->setProperty("transport-encoding", &encoding, sizeof encoding);\n'
        '    node->setProperty("transport-speed", &baud, sizeof baud);\n'
        "    node->release();\n"
        "  }\n"
        "  if (chosen) {\n"
        '    chosen->setProperty("mac-address-bluetooth0", gAddress, 6);\n'
        "    chosen->release();\n"
        "  }\n"
        "  bool ok = true;\n",
        "PianoBluetooth optional /arm-io/bluetooth DT node",
    )

    dst.write_text(text)


def main() -> None:
    device, tree, framework, lock = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_record = load_compile_record(tree, "bsd/DEVELOPMENT/bsd_init.o.json")

    fw_env = os.environ.get("TB322FC_GPU_FW_DIR", "").strip()
    if not fw_env:
        raise SystemExit("TB322FC_GPU_FW_DIR must be set to build libTb322fcBluetooth.a")
    fw_dir = Path(fw_env)

    piano_repo = device / ".work/UniXNU-xiaomipad8pro"
    piano_bt = piano_repo / "package/PianoBluetooth"
    if not (piano_bt / "PianoBluetooth.cpp").is_file():
        raise SystemExit(f"Missing PianoBluetooth checkout under {piano_bt} (commit {lock['piano_a830']['commit']})")

    output = tree / "build/tb322fc-bluetooth"
    gen_dir = output / "gen"
    gen_dir.mkdir(parents=True, exist_ok=True)

    fw_c = gen_dir / "Tb322fcBtFw.c"
    emit_bt_fw_c(fw_dir, fw_c)
    patch_qca_codec(piano_bt / "QcaCodec.h", gen_dir / "QcaCodec.h")
    patch_bt_bringup(piano_bt / "BtBringup.h", gen_dir / "BtBringup.h")
    patched_bt_cpp = gen_dir / "PianoBluetooth.cpp"
    patch_piano_bluetooth(piano_bt / "PianoBluetooth.cpp", patched_bt_cpp)

    board_dir = device / "package/Tb322fcBluetooth"
    includes = [
        gen_dir,
        board_dir,
        piano_bt,
        piano_repo / "package/PianoPower",
        piano_repo / "package/PianoKeyboard",
        piano_repo / "package/include",
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]
    c_flags = [
        "-Os",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-unused-function",
        "-Wno-missing-field-initializers",
    ]
    cxx_flags = [
        "-Os",
        '-DPIANO_KEXT_NAME="BTH1"',
        "-Dconstinit=",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
    ]

    jobs = [
        (c_record, piano_bt / "QbtTty.c", output / "QbtTty.o", c_flags, True),
        (c_record, piano_bt / "BtFirmware.c", output / "BtFirmware.o", c_flags, True),
        (c_record, fw_c, output / "Tb322fcBtFw.o", c_flags, True),
        (cxx_record, patched_bt_cpp, output / "PianoBluetooth.o", cxx_flags, False),
        (cxx_record, board_dir / "Tb322fcBtBoard.cpp", output / "Tb322fcBtBoard.o", cxx_flags, False),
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

    objects = []
    for obj in compiled:
        if obj.name == "PianoBluetooth.o":
            late = obj.with_suffix(".late.o")
            defer_constructor(obj, late, "__GLOBAL__sub_I_PianoBluetooth.cpp")
            target.check_object(late.read_bytes(), "PianoBluetooth.cpp deferred")
            objects.append(late)
        else:
            objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "tb322fc-bluetooth")
    pack_archive_and_invalidate(tree, output / "libTb322fcBluetooth.a", objects, "bluetooth")


if __name__ == "__main__":
    main()
