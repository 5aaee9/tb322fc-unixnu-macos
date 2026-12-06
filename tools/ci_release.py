#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end Stage 2 macOS 27.3 (26C5035r) release builder for TB322FC (SM8750P).

Builds on a macOS 26 host (Xcode 26.6 + LLVM 22):
  1. Phase 2 RELEASE UEFI (SILICIUM_UEFI-phase2.fd, UFSDxe absent)
  2. Extracts & verifies macOS 27.3 OS / SystemOS / App raw APFS images from IPSW
  3. Generates owner RSA-3072 root policies (make-root-policies.py) + {OS,SystemOS,App}.vroot
  4. Builds native arm64e kernel + prelink with verified_root_key + VROOTB01 root-policies.bin
  5. Builds NativeSoftMetal.bundle + apfs_boot_util -> NGPUADD2 kernel.macho.gpuaddon
  6. Builds DarwinBoot-validated TrustCache (owner CDHashes + Apple Static/System/App)
  7. Builds writable APFS data.dbr seed (admin auto-login + skip-setup + SoftMetal + reduceTransparency)
  8. Generates Mac17,11 Stage 2 ADT (PackedRAMDisk + TrustCache + GpuAddon + RootPolicies)
  9. Packs final boot.img (<= 96 MiB) and optionally builds ~16.4 GiB unixnu-root.img
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK = json.loads((ROOT / "upstream.lock.json").read_text())
WORK_UX = ROOT / ".work/UniXNU"
WORK_MU = ROOT / ".work/mu_wide_platforms"
DATA_VOLUME_UUID = "B322FC00-8750-4D27-9A01-26C5035F0001"
LC_CODE_SIGNATURE = 0x1D


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None, input_bytes: bytes | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, input=input_bytes, check=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def macho_cdhash(path: Path) -> bytes | None:
    """Compute 20-byte truncated SHA-256 CodeDirectory hash of a signed thin arm64e Mach-O."""
    data = path.read_bytes()
    if len(data) < 32 or data[:4] != b"\xcf\xfa\xed\xfe":
        return None
    (ncmds,) = struct.unpack_from("<I", data, 16)
    at = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, at)
        if cmd == LC_CODE_SIGNATURE:
            off, length = struct.unpack_from("<II", data, at + 8)
            blob = data[off : off + length]
            magic, _, count = struct.unpack_from(">III", blob, 0)
            if magic != 0xFADE0CC0:
                raise SystemExit(f"{path}: missing embedded code signature")
            for i in range(count):
                _, start = struct.unpack_from(">II", blob, 12 + 8 * i)
                cd_magic, cd_len = struct.unpack_from(">II", blob, start)
                if cd_magic == 0xFADE0C02 and blob[start + 37] == 2:
                    return hashlib.sha256(blob[start : start + cd_len]).digest()[:20]
            raise SystemExit(f"{path}: no SHA-256 CodeDirectory")
        at += size
    raise SystemExit(f"{path}: Mach-O is not signed")


def valid_trustcache_bundle(data: bytes) -> bool:
    """Exact mirror of DarwinBoot ValidTrustCaches() structural validation."""
    if len(data) < 8:
        return False
    (count,) = struct.unpack_from("<I", data, 0)
    if not 0 < count <= 128 or count > (len(data) - 4) // 4:
        return False
    for idx in range(count):
        start = struct.unpack_from("<I", data, 4 + 4 * idx)[0]
        end = struct.unpack_from("<I", data, 8 + 4 * idx)[0] if idx + 1 < count else len(data)
        if start < 4 + 4 * count or (start & 3) or end > len(data) or end - start < 24:
            return False
        if struct.unpack_from("<I", data, start)[0] != 2:
            return False
        entries = struct.unpack_from("<I", data, start + 20)[0]
        if end - start != 24 + entries * 24:
            return False
        for e in range(entries):
            at = start + 24 + e * 24
            if not 1 <= data[at + 20] <= 4:
                return False
            if e and data[at - 24 : at - 4] >= data[at : at + 20]:
                return False
    return True


def build_trustcache_bundle(owner_hashes: list[bytes], apple_modules: list[bytes], out_path: Path) -> None:
    unique_hashes = sorted(set(owner_hashes))
    if not unique_hashes:
        raise SystemExit("Refusing to build empty owner trustcache module")
    ident = uuid.uuid5(uuid.NAMESPACE_URL, "org.tb322fc.unixnu.macos27:" + "".join(h.hex() for h in unique_hashes))
    own_mod = struct.pack("<I16sI", 2, ident.bytes, len(unique_hashes)) + b"".join(
        h + bytes([2, 0, 0, 0]) for h in unique_hashes
    )
    modules = [own_mod, *apple_modules]
    offsets: list[int] = []
    cursor = 4 + 4 * len(modules)
    for mod in modules:
        if len(mod) < 24 or struct.unpack_from("<I", mod, 0)[0] != 2:
            raise SystemExit("Invalid version-2 trustcache module")
        offsets.append(cursor)
        cursor += len(mod)
    blob = struct.pack(f"<{len(modules) + 1}I", len(modules), *offsets) + b"".join(modules)
    if not valid_trustcache_bundle(blob):
        raise SystemExit("Generated trustcache bundle failed DarwinBoot ValidTrustCaches check")
    out_path.write_bytes(blob)
    print(f"TrustCache OK: {out_path} ({len(blob)} bytes, {len(modules)} modules, {len(unique_hashes)} owner CDHashes)")


def pad8(data: bytes) -> bytes:
    return data + bytes(-len(data) % 8)


def build_gpu_addon(metal_bundle: Path, apfs_shim: Path, out_path: Path) -> None:
    """Pack bootshim/apfs_boot_util + GPUBundles/NativeAdrenoMetal.bundle + private firmware into NGPUADD2."""
    entries: list[tuple[str, int, bytes]] = [
        ("bootshim/apfs_boot_util", 0o755, apfs_shim.read_bytes()),
    ]
    bundle_name = metal_bundle.name
    for path in sorted(p for p in metal_bundle.rglob("*") if p.is_file()):
        rel = path.relative_to(metal_bundle).as_posix()
        is_exec = path.parent.name == "MacOS" or path.suffix == ".dylib"
        mode = 0o755 if is_exec else 0o644
        entries.append((f"GPUBundles/{bundle_name}/{rel}", mode, path.read_bytes()))
    entries.append(("GPUBundles/NativeAdrenoMetal.publish", 0o644, b"1\n"))

    # Stage private Touch / Audio / Bluetooth firmware into NGPUADD2 (0 bytes in XNU kernelcache).
    fw_env = os.environ.get("TB322FC_GPU_FW_DIR", "").strip()
    if fw_env:
        fw_root = Path(fw_env)
        fw_pins = [
            ("novatek_ts_csot_3k_fw.bin", 253952, "413216d0e8738078414fa681262439ab6d1c181f02974215e0394f102fcc08dc"),
            ("awinic/y700-gen4-speakers.bin", 1792, "9f2a14b4148c7dc4bc54f3a38d859a4939101e0e32387a626d62237b88074bb4"),
            ("qca/brhbtfw20.tlv", 219296, "837aea39d33e95a4ba272ef2a2306e5ecf9848853332d2f7b8002901d6af771d"),
            ("qca/brhbtnv20.bin", 13319, "f91354b0872f1f7680142df6852b2c8e67e3151ee2ad406b3d183a2fb539702e"),
        ]
        for rel, exp_len, exp_sha in fw_pins:
            p = fw_root / rel
            if not p.is_file():
                raise SystemExit(f"Missing private TB322FC firmware for NGPUADD2: {p}")
            data = p.read_bytes()
            got_sha = hashlib.sha256(data).hexdigest()
            if len(data) != exp_len or got_sha != exp_sha:
                raise SystemExit(f"Firmware mismatch for {p}: len={len(data)} sha256={got_sha}")
            entries.append((f"firmware/{rel}", 0o644, data))

    body = bytearray()
    for name, mode, data in entries:
        encoded = name.encode("utf-8") + b"\x00"
        if len(encoded) > 160 or ".." in name.split("/") or name.startswith("/"):
            raise SystemExit(f"Invalid NGPUADD2 path: {name}")
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(encoded), mode, len(data), len(packed)) + pad8(encoded) + pad8(packed)
    blob = b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + bytes(body)
    out_path.write_bytes(blob)
    print(f"NGPUADD2 addon OK: {out_path} ({len(entries)} files, {len(blob)} bytes)")


def build_apfs_boot_shim(work_dir: Path) -> Path:
    work_dir.mkdir(parents=True, exist_ok=True)
    shim_src = WORK_UX / "scripts/macos-boot-shims/apfs_boot_util.c"
    if not shim_src.is_file():
        raise SystemExit(f"Missing upstream apfs_boot_util.c at {shim_src}")
    out_exe = work_dir / "apfs_boot_util"
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    run([
        "xcrun", "--sdk", "macosx", "clang",
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", sdk,
        "-O2", "-Wall", "-Werror",
        str(shim_src), "-o", str(out_exe),
    ])
    run([
        "codesign", "--force", "--sign", "-", "--pagesize", "4096",
        "--identifier", "org.unixnu.apfs_boot_util", str(out_exe),
    ])
    return out_exe


def find_data_volume_dev(whole_disk: str) -> str:
    listing = plistlib.loads(subprocess.check_output(["diskutil", "apfs", "list", "-plist"]))
    for container in listing.get("Containers", []):
        stores = [s.get("DeviceIdentifier") for s in container.get("PhysicalStores", [])]
        if whole_disk in stores or container.get("ContainerReference") == whole_disk:
            vols = container.get("Volumes", [])
            for vol in vols:
                if vol.get("Name") == "Data":
                    return vol["DeviceIdentifier"]
            if vols:
                return vols[0]["DeviceIdentifier"]
    raise SystemExit(f"No APFS volume found on {whole_disk}")


def build_wifi_supplicant(work_dir: Path) -> tuple[Path, Path]:
    """Compile and ad-hoc sign piano-wifi-supplicant (WPA2-PSK 802.1X daemon) for arm64e."""
    src_dir = ROOT / ".work/UniXNU-xiaomipad8pro/tooling/native/piano-wifi-supplicant"
    src_c = src_dir / "piano-wifi-supplicant.c"
    plist_src = src_dir / "com.unixnu.piano-wifi-supplicant.plist"
    if not src_c.is_file() or not plist_src.is_file():
        raise SystemExit(f"Missing piano-wifi-supplicant sources under {src_dir}")
    out_dir = work_dir / "wifi-supplicant"
    out_dir.mkdir(parents=True, exist_ok=True)
    out_bin = out_dir / "piano-wifi-supplicant"
    run([
        "xcrun", "clang", "-arch", "arm64e", "-O2",
        "-mmacosx-version-min=15.0",
        "-Wall", "-Wextra", "-Wno-unused-parameter",
        str(src_c), "-o", str(out_bin),
    ])
    run([
        "codesign", "-f", "-s", "-",
        "--identifier", "com.unixnu.piano-wifi-supplicant",
        str(out_bin),
    ])
    print(f"Built piano-wifi-supplicant: {out_bin} ({out_bin.stat().st_size} B)")
    return out_bin, plist_src


def stage_wifi_supplicant_into_seed(
    seed_in: Path,
    seed_out: Path,
    supplicant_bin: Path,
    supplicant_plist: Path,
) -> None:
    """Stage piano-wifi-supplicant + LaunchDaemon plist into DBRDISK1 data.dbr."""
    sys.path.insert(0, str(WORK_UX / "drivers/DarwinBoot/Test"))
    import packed_ramdisk  # type: ignore

    logical, extents = packed_ramdisk.regions(seed_in.read_bytes())
    with tempfile.TemporaryDirectory(prefix="tb322fc-seed-wifi-") as tmp_s:
        tmp = Path(tmp_s)
        raw = tmp / "seed.raw"
        with raw.open("wb") as f:
            f.truncate(logical)
            for offset, data in extents:
                f.seek(offset)
                f.write(data)
        attached = plistlib.loads(subprocess.check_output([
            "hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage",
            "-nomount", "-nobrowse", "-plist", str(raw),
        ]))
        disks = [e["dev-entry"] for e in attached["system-entities"]]
        whole = min(disks, key=len).removeprefix("/dev/")
        mnt = tmp / "mnt"
        mnt.mkdir()
        try:
            vol = find_data_volume_dev(whole)
            run(["sudo", "-n", "diskutil", "mount", "-mountPoint", str(mnt), vol])
            run(["sudo", "-n", "diskutil", "enableOwnership", vol])
            try:
                libexec = mnt / "usr/local/libexec"
                daemons = mnt / "Library/LaunchDaemons"
                run(["sudo", "-n", "mkdir", "-p", str(libexec), str(daemons)])
                dst_bin = libexec / "piano-wifi-supplicant"
                dst_plist = daemons / "com.unixnu.piano-wifi-supplicant.plist"
                run(["sudo", "-n", "cp", str(supplicant_bin), str(dst_bin)])
                run(["sudo", "-n", "cp", str(supplicant_plist), str(dst_plist)])
                run(["sudo", "-n", "xattr", "-c", str(dst_bin)])
                run(["sudo", "-n", "xattr", "-c", str(dst_plist)])
                run(["sudo", "-n", "chown", "0:0", str(dst_bin), str(dst_plist)])
                run(["sudo", "-n", "chmod", "755", str(dst_bin)])
                run(["sudo", "-n", "chmod", "644", str(dst_plist)])
            finally:
                run(["sudo", "-n", "diskutil", "unmount", str(mnt)])
        finally:
            run(["hdiutil", "detach", "/dev/" + whole])

        if seed_out.exists():
            seed_out.unlink()
        meta = packed_ramdisk.pack(raw, seed_out)
        print(f"Staged piano-wifi-supplicant into data.dbr OK ({meta['encoded_bytes']} B packed)")


def stage_softmetal_into_seed(
    seed_in: Path,
    seed_out: Path,
    soft_metal_bundle: Path,
) -> None:
    """Stage NativeSoftMetal.bundle + reduceTransparency managed prefs into DBRDISK1 data.dbr."""
    sys.path.insert(0, str(WORK_UX / "drivers/DarwinBoot/Test"))
    import packed_ramdisk  # type: ignore

    logical, extents = packed_ramdisk.regions(seed_in.read_bytes())
    with tempfile.TemporaryDirectory(prefix="tb322fc-seed-") as tmp_s:
        tmp = Path(tmp_s)
        raw = tmp / "seed.raw"
        with raw.open("wb") as f:
            f.truncate(logical)
            for offset, data in extents:
                f.seek(offset)
                f.write(data)
        attached = plistlib.loads(subprocess.check_output([
            "hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage",
            "-nomount", "-nobrowse", "-plist", str(raw),
        ]))
        disks = [e["dev-entry"] for e in attached["system-entities"]]
        whole = min(disks, key=len).removeprefix("/dev/")
        mnt = tmp / "mnt"
        mnt.mkdir()
        try:
            vol = find_data_volume_dev(whole)
            run(["sudo", "-n", "diskutil", "mount", "-mountPoint", str(mnt), vol])
            run(["sudo", "-n", "diskutil", "enableOwnership", vol])
            try:
                # 1. Stage NativeSoftMetal.bundle into /Library/GPUBundles
                gpu_bundles = mnt / "Library/GPUBundles"
                dst_bundle = gpu_bundles / "NativeSoftMetal.bundle"
                run(["sudo", "-n", "mkdir", "-p", str(gpu_bundles)])
                run(["sudo", "-n", "rm", "-rf", str(dst_bundle)])
                run(["sudo", "-n", "cp", "-R", str(soft_metal_bundle), str(dst_bundle)])
                run(["sudo", "-n", "xattr", "-cr", str(dst_bundle)])
                run(["sudo", "-n", "chown", "-R", "0:0", str(dst_bundle)])
                run(["sudo", "-n", "chmod", "-R", "go-w,a+rX", str(dst_bundle)])
                run(["sudo", "-n", "chmod", "755", str(dst_bundle / "Contents/MacOS/NativeSoftMetal")])

                # 2. Stage Reduce Transparency preferences (prevents Core Animation backdrop assert on software Metal)
                rt_plist = tmp / "com.apple.universalaccess.plist"
                rt_plist.write_bytes(plistlib.dumps({"reduceTransparency": True}, fmt=plistlib.FMT_XML))
                for rel_dir in (
                    "Library/Managed Preferences",
                    "Library/Managed Preferences/admin",
                    "Library/Preferences",
                ):
                    target_dir = mnt / rel_dir
                    run(["sudo", "-n", "mkdir", "-p", str(target_dir)])
                    dst_plist = target_dir / "com.apple.universalaccess.plist"
                    run(["sudo", "-n", "cp", str(rt_plist), str(dst_plist)])
                    run(["sudo", "-n", "xattr", "-c", str(dst_plist)])
                    run(["sudo", "-n", "chown", "0:0", str(dst_plist)])
                    run(["sudo", "-n", "chmod", "644", str(dst_plist)])
            finally:
                run(["sudo", "-n", "diskutil", "unmount", str(mnt)])
        finally:
            run(["hdiutil", "detach", "/dev/" + whole])

        if seed_out.exists():
            seed_out.unlink()
        meta = packed_ramdisk.pack(raw, seed_out)
        print(f"Staged data.dbr OK: {seed_out} ({meta['encoded_bytes']} B packed, logical {meta['bytes']} B)")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root-partition", default="unixnu")
    parser.add_argument("--data-gib", type=int, default=90)
    parser.add_argument("--build-root-image", action="store_true")
    parser.add_argument("--toolchain", type=Path, default=ROOT / ".cache/edk2-llvm22")
    parser.add_argument("--data-dbr-cache", type=Path, default=None, help="Reuse/populate a stable cached data.dbr seed")
    parser.add_argument("--out", type=Path, default=ROOT / "out/release")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()

    chip_id = os.environ.get("UNIXNU_UNIQUE_CHIP_ID", "").strip()
    lab_pw = os.environ.get("UNIXNU_LAB_PASSWORD", "")
    if len(chip_id) != 16 or not all(c in "0123456789abcdefABCDEF" for c in chip_id) or chip_id == "0" * 16:
        raise SystemExit("UNIXNU_UNIQUE_CHIP_ID must be a nonzero 16-hex-char string")
    if not lab_pw:
        raise SystemExit("UNIXNU_LAB_PASSWORD must be set in environment")

    os_profile = LOCK["os_profile"]
    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    uefi_dir = ROOT / "out/uefi"
    adreno_metal_dir = ROOT / "out/adreno-metal"

    # 1. Build Phase 2 RELEASE UEFI
    run([
        sys.executable, str(ROOT / "tools/ci_firmware.py"),
        "--phase", "2",
        "--mu", str(WORK_MU),
        "--unixnu", str(WORK_UX),
        "--toolchain", str(args.toolchain.resolve()),
        "--target", "RELEASE",
        "--out", str(uefi_dir),
        "--jobs", str(args.jobs),
    ])
    fd_path = uefi_dir / "SILICIUM_UEFI-phase2.fd"

    # 2. Configure & fetch macOS 27.3 IPSW components
    run(["./unixnu", "defconfig", "tb322fc_macos_defconfig", "-D", str(ROOT), "--os", os_profile], cwd=WORK_UX)
    run(["./unixnu", "fetch", "-D", str(ROOT), "--os", os_profile], cwd=WORK_UX)

    sys.path.insert(0, str(WORK_UX / "scripts"))
    from unixnu import devicetree as ux_dt  # type: ignore
    from unixnu.cli import parser as ux_parser  # type: ignore
    from unixnu.config import Context  # type: ignore
    from unixnu.ipsw import Ipsw, im4p_payload  # type: ignore
    from unixnu.userdata import disk_blocks, image_size  # type: ignore

    ctx_args = ux_parser().parse_args([
        "build", "userdata",
        "-D", str(ROOT),
        "--os", os_profile,
        "-j", str(args.jobs),
    ])
    ctx = Context(ctx_args)
    ctx.tree.mkdir(parents=True, exist_ok=True)
    source = Ipsw(ctx)
    root_meta = ctx.board["root"]
    windows = ctx.board["userdata"]["windows"]

    # Extract & convert OS, SystemOS, App DMGs to verified .raw.dmg files in source.cache
    raw_images: dict[str, Path] = {}
    for win in windows:
        wname = win["name"]
        comp = win["component"]
        raw_path = source.cache / f"{wname}.raw.dmg"
        expected_sha = root_meta[f"{wname.lower()}_image_sha256"]
        if not raw_path.is_file() or sha256_file(raw_path) != expected_sha:
            dmg = source.disk_image(comp)
            total = image_size(dmg)
            print(f"Extracting raw APFS window {wname} ({total >> 20} MiB) from {dmg.name}...", flush=True)
            tmp_raw = raw_path.with_suffix(".raw.part")
            h = hashlib.sha256()
            with tmp_raw.open("wb") as f:
                for chunk in disk_blocks(dmg, total):
                    f.write(chunk)
                    h.update(chunk)
            got = h.hexdigest()
            if got != expected_sha:
                tmp_raw.unlink(missing_ok=True)
                raise SystemExit(f"{wname}.raw.dmg sha256 {got} != expected {expected_sha}")
            tmp_raw.rename(raw_path)
            # Free intermediate decrypted/AEA files to stay well within GitHub runner disk budget
            if dmg != raw_path and dmg.is_file():
                dmg.unlink()
            aea_file = dmg.with_suffix(dmg.suffix + ".aea")
            if aea_file.is_file():
                aea_file.unlink()
        raw_images[wname] = raw_path
        print(f"Verified raw window {wname}: {raw_path} ({raw_path.stat().st_size} B)")

    # 3. Generate RSA-3072 owner root policies + {OS,SystemOS,App}.vroot hash tables
    policy_dir = out_dir / "policies/26C5035r"
    if policy_dir.exists():
        shutil.rmtree(policy_dir)
    policy_dir.mkdir(parents=True)
    run([
        sys.executable, str(WORK_UX / "scripts/make-root-policies.py"),
        "--tree", str(ctx.tree),
        "--output", str(policy_dir),
        "--window", f"OS={raw_images['OS']}:{root_meta['os_volume_uuid']}",
        "--window", f"SystemOS={raw_images['SystemOS']}:{root_meta['systemos_volume_uuid']}",
        "--window", f"App={raw_images['App']}:{root_meta['app_volume_uuid']}",
    ], cwd=WORK_UX)

    # 4. Build native arm64e kernel + prelink with real verified_root_key & VROOTB01 bundle
    k_env = dict(
        os.environ,
        UNIXNU_DEVICE=str(ROOT),
        TB322FC_POLICY_DIR=str(policy_dir),
        TB322FC_REQUIRE_VERIFIED_POLICY="1",
        TB322FC_ROOT_PARTITION=args.root_partition,
        JOBS=str(args.jobs),
    )
    run([sys.executable, str(ROOT / "tools/ci_kernel.py"), "prelink"], cwd=ROOT, env=k_env)
    matches = list(ctx.work.rglob("kernel.macho.lzma"))
    if not matches:
        raise SystemExit(f"kernel.macho.lzma not found under {ctx.work}")
    kernel_lzma = matches[0]
    vroot_bundle = ctx.tree / "build/tb322fc-source-storage/root-policies.bin"
    if not vroot_bundle.is_file():
        raise SystemExit(f"VROOTB01 root-policies.bin missing at {vroot_bundle}")

    # 5. Build real NativeAdrenoMetal.bundle (Metal -> metal2vulkan -> Mesa Turnip A830) + apfs_boot_util + wifi supplicant
    run([sys.executable, str(ROOT / "scripts/build-tb322fc-adreno-metal.py"), "--out", str(adreno_metal_dir)], cwd=ROOT)
    metal_bundle = adreno_metal_dir / "NativeAdrenoMetal.bundle"
    apfs_shim = build_apfs_boot_shim(out_dir / "work")
    cache_dbr = args.data_dbr_cache.resolve() if args.data_dbr_cache else None
    cached_supplicant = (cache_dbr.parent / "piano-wifi-supplicant") if cache_dbr else None
    if cache_dbr and cache_dbr.is_file() and cached_supplicant and cached_supplicant.is_file():
        wifi_supplicant_bin = cached_supplicant
        wifi_supplicant_plist = ROOT / ".work/UniXNU-xiaomipad8pro/tooling/native/piano-wifi-supplicant/com.unixnu.piano-wifi-supplicant.plist"
        print(f"Reused cached piano-wifi-supplicant: {wifi_supplicant_bin}")
    else:
        wifi_supplicant_bin, wifi_supplicant_plist = build_wifi_supplicant(out_dir / "work")
    gpu_addon = out_dir / "kernel.macho.gpuaddon"
    build_gpu_addon(metal_bundle, apfs_shim, gpu_addon)

    # 6. Build DarwinBoot-validated TrustCache bundle (owner CDHashes + Apple Static/System/App)
    apple_tc_modules: list[bytes] = []
    for comp in ("StaticTrustCache", "Cryptex1,SystemTrustCache", "Cryptex1,AppTrustCache"):
        raw_tc = source.read(comp)
        mod = im4p_payload(raw_tc) if raw_tc[:1] == b"\x30" else raw_tc
        apple_tc_modules.append(mod)
    owner_hashes: list[bytes] = []
    for exe in (
        metal_bundle / "Contents/MacOS/NativeAdrenoMetal",
        metal_bundle / "Contents/MacOS/libvulkan_freedreno.dylib",
        apfs_shim,
        wifi_supplicant_bin,
    ):
        h = macho_cdhash(exe)
        if h is None:
            raise SystemExit(f"Expected Mach-O at {exe}")
        owner_hashes.append(h)
    trustcache_path = out_dir / "kernel.macho.trustcache"
    build_trustcache_bundle(owner_hashes, apple_tc_modules, trustcache_path)

    # 7. Build or reuse stable writable APFS data.dbr seed (keeps seedHash identical across kernel/GPU rebuilds)
    data_dbr = out_dir / "data.dbr"
    if data_dbr.exists():
        data_dbr.unlink()
    if cache_dbr and cache_dbr.is_file() and cache_dbr.stat().st_size > 0:
        shutil.copy2(cache_dbr, data_dbr)
        print(f"Reused cached data.dbr seed: {cache_dbr} ({data_dbr.stat().st_size} B, sha256={sha256_file(data_dbr)[:16]}...)")
    else:
        raw_seed_dbr = out_dir / "work/data-raw.dbr"
        raw_seed_dbr.parent.mkdir(parents=True, exist_ok=True)
        account_json = json.dumps({"name": "admin", "real_name": "Admin", "password": lab_pw}).encode("utf-8")
        run([
            "sudo", "-n", sys.executable, str(WORK_UX / "scripts/make-macos-data-seed.py"),
            str(raw_images["OS"]), str(raw_seed_dbr),
            "--gib", str(args.data_gib),
            "--skip-setup",
            "--user-stdin",
            "--auto-login",
            "--volume-uuid", DATA_VOLUME_UUID,
        ], cwd=WORK_UX, input_bytes=account_json)
        stage_wifi_supplicant_into_seed(raw_seed_dbr, data_dbr, wifi_supplicant_bin, wifi_supplicant_plist)
        if cache_dbr:
            cache_dbr.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(data_dbr, cache_dbr)
            if cached_supplicant:
                shutil.copy2(wifi_supplicant_bin, cached_supplicant)
            print(f"Cached data.dbr seed to {cache_dbr} (sha256={sha256_file(data_dbr)[:16]}...)")

    # 8. Build Mac17,11 Stage 2 ADT (PackedRAMDisk + TrustCache + GpuAddon + RootPolicies)
    dtb_path = out_dir / "tb322fc.dtb"
    run([
        "dtc", "-I", "dts", "-O", "dtb",
        "-i", str(ROOT / "soc/sm8750/dts"),
        "-o", str(dtb_path),
        str(ROOT / "dts/tb322fc.dts"),
    ])
    adt_bytes = ux_dt.generate(
        dtb_path,
        ctx.board,
        unique_chip_id=chip_id,
        data=True,
        trust=True,
        addon=True,
        root_policies=True,
    )
    adt_path = out_dir / "kernel.macho.adt"
    adt_path.write_bytes(adt_bytes)
    print(f"Stage-2 ADT OK: {adt_path} ({len(adt_bytes)} bytes)")

    # 9. Pack final boot.img (<= 96 MiB)
    payload_bytes = sum(
        p.stat().st_size for p in (kernel_lzma, adt_path, trustcache_path, data_dbr, gpu_addon, vroot_bundle)
    )
    payload_mib = max(64, int(math.ceil(payload_bytes / (1024 * 1024))) + 8)
    print(f"Total payload inputs: {payload_bytes / (1024 * 1024):.1f} MiB -> FAT32 volume {payload_mib} MiB")
    boot_img = out_dir / "boot.img"
    run([
        sys.executable, str(ROOT / "tools/ci_package.py"),
        "--mu", str(WORK_MU),
        "--fd", str(fd_path),
        "--kernel", str(kernel_lzma),
        "--adt", str(adt_path),
        "--trustcache", str(trustcache_path),
        "--data-dbr", str(data_dbr),
        "--addon", str(gpu_addon),
        "--policies", str(vroot_bundle),
        "--payload-mib", str(payload_mib),
        "--root-partition", args.root_partition,
        "--clang", str(args.toolchain.resolve() / "clang"),
        "--out", str(boot_img),
    ], cwd=ROOT)

    # 10. Optionally build ~16.4 GiB unixnu-root.img (SHNGROOT v2 with {OS,SystemOS,App}.vroot)
    root_img_out: Path | None = None
    if args.build_root_image:
        obj_args: list[str] = []
        for wname in ("OS", "SystemOS", "App"):
            hashes = ctx.tree / f"build/verified-root-{wname}/hashes.bin"
            if not hashes.is_file():
                raise SystemExit(f"Missing verified-root hash table: {hashes}")
            obj_args += ["--object", f"{wname}.vroot={hashes}"]
        run([
            "./unixnu", "build", "userdata",
            "-D", str(ROOT),
            "--os", os_profile,
            *obj_args,
        ], cwd=WORK_UX)
        src_root_img = ctx.work / "userdata/userdata-root.img"
        if not src_root_img.is_file():
            raise SystemExit(f"Expected userdata-root.img at {src_root_img}")
        root_img_out = out_dir / "unixnu-root.img"
        shutil.move(str(src_root_img), str(root_img_out))
        # Reclaim ~16.4 GiB of raw DMGs before zstd+age encryption
        for rp in raw_images.values():
            rp.unlink(missing_ok=True)
        print(f"Root image OK: {root_img_out} ({root_img_out.stat().st_size} bytes)")

    manifest = {
        "os_profile": os_profile,
        "root_partition": args.root_partition,
        "data_gib": args.data_gib,
        "data_volume_uuid": DATA_VOLUME_UUID,
        "boot_img_bytes": boot_img.stat().st_size,
        "boot_img_sha256": sha256_file(boot_img),
        "data_dbr_bytes": data_dbr.stat().st_size,
        "data_dbr_sha256": sha256_file(data_dbr),
        "root_img_bytes": root_img_out.stat().st_size if root_img_out else None,
        "root_img_sha256": sha256_file(root_img_out) if root_img_out else None,
    }
    (out_dir / "release-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print("Stage-2 macOS 27.3 release build COMPLETE!")


if __name__ == "__main__":
    main()
