#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build real NativeAdrenoMetal.bundle (Metal -> metal2vulkan -> Mesa Turnip A830) for macOS 27.3.

Orchestrates the upstream UniXNU Turnip + metal2vulkan + AdrenoMetal macOS 27.3 pipeline
with the SM8750P Adreno 830 Turnip patch (chip_id 0x44050001 -> gpu_id 830 and AArch64
`dsb sy` write-combined BO command-stream barriers).
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK_UX = ROOT / ".work/UniXNU"
A830_PATCH_REL = "patches/mesa/tb322fc-turnip-a830.patch"


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, check=True)


def ensure_mesa_venv(ux: Path) -> None:
    venv = ux / ".cache/mesa-venv"
    meson_bin = venv / "bin/meson"
    if meson_bin.is_file():
        return
    run([sys.executable, "-m", "venv", str(venv)])
    req = ux / "scripts/requirements-adreno-compiler.txt"
    run([str(venv / "bin/pip"), "install", "--quiet", "--upgrade", "pip"])
    run([str(venv / "bin/pip"), "install", "--quiet", "-r", str(req)])


def apply_a830_turnip_hunks(mesa: Path) -> None:
    """Apply SM8750P Adreno 830 gpu_id decode + WC `dsb sy` barriers to patched Mesa."""
    knl = mesa / "src/freedreno/vulkan/tu_knl_darwin.cc"
    knl_text = knl.read_text()

    chip_anchor = "   if (info->chip_id == 0x43050a01)\n      device->dev_id.gpu_id = 740;\n"
    chip_add = (
        chip_anchor
        + "   if (info->chip_id == 0x44050001)\n"
        + "      device->dev_id.gpu_id = 830;\n"
    )
    if chip_anchor not in knl_text:
        raise SystemExit("tu_knl_darwin.cc: missing chip_id 0x43050a01 anchor")
    if "0x44050001" not in knl_text:
        knl_text = knl_text.replace(chip_anchor, chip_add, 1)

    coh_anchor = (
        "   device->has_cached_coherent_memory = !!(dw.params.flags & NativeAdrenoParamsOwnedCoherent);\n"
    )
    coh_replace = (
        "   device->has_cached_coherent_memory =\n"
        "      !!(dw.params.flags & NativeAdrenoParamsOwnedCoherent) || info->chip_id == 0x44050001;\n"
    )
    if coh_anchor not in knl_text and coh_replace not in knl_text:
        raise SystemExit("tu_knl_darwin.cc: missing has_cached_coherent_memory anchor")
    if coh_anchor in knl_text:
        knl_text = knl_text.replace(coh_anchor, coh_replace, 1)

    submit_anchor = (
        "      const uint64_t began = tu_trace_clock_ns();\n"
        "      kern_return_t kr = use_manifest\n"
    )
    submit_add = (
        "      const uint64_t began = tu_trace_clock_ns();\n"
        "#if defined(__aarch64__)\n"
        '      __asm__ volatile("dsb sy" ::: "memory");\n'
        "#endif\n"
        "      kern_return_t kr = use_manifest\n"
    )
    if submit_anchor not in knl_text:
        raise SystemExit("tu_knl_darwin.cc: missing darwin_submit_chunk anchor")
    if '__asm__ volatile("dsb sy"' not in knl_text:
        knl_text = knl_text.replace(submit_anchor, submit_add, 1)
    knl.write_text(knl_text)

    cmd_buf = mesa / "src/freedreno/vulkan/tu_cmd_buffer.cc"
    cmd_text = cmd_buf.read_text()
    end_anchor = (
        "   tu_cs_end(&cmd_buffer->cs);\n"
        "   tu_cs_end(&cmd_buffer->draw_cs);\n"
        "   tu_cs_end(&cmd_buffer->draw_epilogue_cs);\n\n"
        "   return vk_command_buffer_end(&cmd_buffer->vk);\n"
    )
    end_add = (
        "   tu_cs_end(&cmd_buffer->cs);\n"
        "   tu_cs_end(&cmd_buffer->draw_cs);\n"
        "   tu_cs_end(&cmd_buffer->draw_epilogue_cs);\n\n"
        "#if defined(__aarch64__)\n"
        '   __asm__ volatile("dsb sy" ::: "memory");\n'
        "#endif\n"
        "   return vk_command_buffer_end(&cmd_buffer->vk);\n"
    )
    if end_anchor not in cmd_text:
        raise SystemExit("tu_cmd_buffer.cc: missing tu_EndCommandBuffer anchor")
    if '__asm__ volatile("dsb sy"' not in cmd_text:
        cmd_text = cmd_text.replace(end_anchor, end_add, 1)
    cmd_buf.write_text(cmd_text)


def ensure_mesa_source(ux: Path) -> None:
    pins_path = ux / "scripts/data/adreno-compiler-inputs.json"
    pins = json.loads(pins_path.read_text())
    mesa_cfg = pins["mesa"]
    commit = mesa_cfg["commit"]
    mesa_dir = ux / ".cache/mesa-work"
    a830_patch = ux / A830_PATCH_REL

    # If restored from cache at the exact commit with the current A830 patch intact, keep mtimes for ninja!
    if (mesa_dir / ".git").exists() and a830_patch.is_file() and "has_cached_coherent_memory" in a830_patch.read_text():
        head = subprocess.check_output(["git", "-C", str(mesa_dir), "rev-parse", "HEAD"], text=True).strip()
        if head == commit:
            if A830_PATCH_REL not in pins["patches"]:
                pins["patches"] = [*[p for p in pins["patches"] if p != A830_PATCH_REL], A830_PATCH_REL]
                pins_path.write_text(json.dumps(pins, indent=2) + "\n")
            sys.path.insert(0, str(ux / "scripts"))
            from mesa_patch_identity import validate_recorded_patches  # type: ignore

            try:
                validate_recorded_patches(ux, mesa_dir, pins)
                print(f"Mesa Turnip A830 source cache valid at {mesa_dir} ({len(pins['patches'])} recorded patches)")
                return
            except SystemExit:
                pass

    # Check if already checked out at exact commit; otherwise clone sparse
    if (mesa_dir / ".git").exists():
        head = subprocess.check_output(["git", "-C", str(mesa_dir), "rev-parse", "HEAD"], text=True).strip()
        if head != commit:
            shutil.rmtree(mesa_dir)

    if not (mesa_dir / ".git").exists():
        mesa_dir.parent.mkdir(parents=True, exist_ok=True)
        url = mesa_cfg.get("mirror") or mesa_cfg["repository"]
        try:
            run(["git", "clone", "--filter=blob:none", "--no-checkout", url, str(mesa_dir)])
            run(["git", "-C", str(mesa_dir), "fetch", "--depth", "1", "origin", commit])
        except subprocess.CalledProcessError:
            shutil.rmtree(mesa_dir, ignore_errors=True)
            run(["git", "clone", "--filter=blob:none", "--no-checkout", mesa_cfg["repository"], str(mesa_dir)])
            run(["git", "-C", str(mesa_dir), "fetch", "--depth", "1", "origin", commit])
        run(["git", "-C", str(mesa_dir), "sparse-checkout", "set", "--cone", *mesa_cfg["sparse_directories"]])
        run(["git", "-C", str(mesa_dir), "checkout", "--detach", commit])

    # Reset working tree to clean HEAD before applying upstream + A830 patches deterministically
    run(["git", "-C", str(mesa_dir), "checkout", "--force", "HEAD"])
    run(["git", "-C", str(mesa_dir), "clean", "-fd"])

    upstream_patches = [p for p in pins["patches"] if p != A830_PATCH_REL]
    for patch in upstream_patches:
        run(["git", "-C", str(mesa_dir), "apply", str(ux / patch)])

    # Snapshot pre-A830 files, apply A830 hunks, and record exact reverse-applicable diff
    pre_knl = (mesa_dir / "src/freedreno/vulkan/tu_knl_darwin.cc").read_bytes()
    pre_cmd = (mesa_dir / "src/freedreno/vulkan/tu_cmd_buffer.cc").read_bytes()
    apply_a830_turnip_hunks(mesa_dir)

    # Generate exact unified diff between post-upstream and post-A830 states so validate_recorded_patches passes!
    import tempfile

    with tempfile.TemporaryDirectory(prefix="tb322fc-mesa-diff-", dir=ux / ".cache") as tmp_s:
        tmp = Path(tmp_s)
        run(["git", "init", "-q", str(tmp)])
        for rel, old_bytes in (
            ("src/freedreno/vulkan/tu_knl_darwin.cc", pre_knl),
            ("src/freedreno/vulkan/tu_cmd_buffer.cc", pre_cmd),
        ):
            p = tmp / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(old_bytes)
        run(["git", "-C", str(tmp), "add", "-A"])
        run([
            "git", "-C", str(tmp),
            "-c", "user.name=tb322fc", "-c", "user.email=tb322fc@localhost",
            "commit", "-q", "-m", "base",
        ])
        for rel in (
            "src/freedreno/vulkan/tu_knl_darwin.cc",
            "src/freedreno/vulkan/tu_cmd_buffer.cc",
        ):
            (tmp / rel).write_bytes((mesa_dir / rel).read_bytes())
        diff_text = subprocess.check_output(["git", "-C", str(tmp), "diff", "HEAD"], text=True)
        if not diff_text.strip():
            raise SystemExit("Generated A830 Turnip diff was unexpectedly empty")
        a830_patch.write_text(diff_text)

    if A830_PATCH_REL not in pins["patches"]:
        pins["patches"] = [*upstream_patches, A830_PATCH_REL]
        pins_path.write_text(json.dumps(pins, indent=2) + "\n")
    print(f"Mesa Turnip A830 source prepared at {mesa_dir} ({len(pins['patches'])} recorded patches)")


def ensure_metal2vulkan_source(ux: Path) -> Path:
    pin_info = json.loads((ux / "scripts/data/gpu-metal-vulkan-inputs.json").read_text())["translator"]
    commit = pin_info["commit"]
    repo = pin_info["repository"]
    dst = ux / ".cache/gpu-reference/metal2vulkan"
    if (dst / ".git").exists():
        head = subprocess.check_output(["git", "-C", str(dst), "rev-parse", "HEAD"], text=True).strip()
        if head == commit:
            return dst
        shutil.rmtree(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    run(["git", "clone", "--filter=blob:none", "--no-checkout", repo, str(dst)])
    run(["git", "-C", str(dst), "fetch", "--depth", "1", "origin", commit])
    run(["git", "-C", str(dst), "checkout", "--detach", commit])
    return dst


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="Output directory for NativeAdrenoMetal.bundle")
    args = parser.parse_args()

    if not (WORK_UX / "scripts/build-turnip-darwin.py").is_file():
        raise SystemExit(f"Missing UniXNU checkout at {WORK_UX}")

    ensure_mesa_venv(WORK_UX)
    ensure_mesa_source(WORK_UX)
    ensure_metal2vulkan_source(WORK_UX)

    # 1. Build Mesa Turnip Vulkan ICD for macOS 27.3 arm64e (with A830 gpu_id + WC dsb sy barriers)
    run([sys.executable, str(WORK_UX / "scripts/build-turnip-darwin.py"), "--target", "macos27"], cwd=WORK_UX)

    # 2. Build Rust metal2vulkan bridge + Objective-C++ NativeAdrenoMetal.bundle (4 KiB ad-hoc signed).
    # Disable LLVM's AArch64 machine outliner on arm64e-apple-darwin so tail-call `br Xn` stays
    # inside its enclosing function epilogue instead of being split into tiny `_OUTLINED_FUNCTION_*`
    # stubs that rust-pac-rewrite.py rejects fail-closed.
    plugin_env = dict(os.environ)
    existing_rf = plugin_env.get("RUSTFLAGS", "").strip()
    outliner_flag = "-C llvm-args=-enable-machine-outliner=never"
    plugin_env["RUSTFLAGS"] = f"{existing_rf} {outliner_flag}".strip() if existing_rf else outliner_flag
    run([
        sys.executable,
        str(WORK_UX / "scripts/build-adreno-metal-plugin.py"),
        "--target", "macos27",
        "--no-replay",
        "--reuse-bridge",
    ], cwd=WORK_UX, env=plugin_env)

    src_bundle = WORK_UX / "build/adreno-metal-plugin-macos27/NativeAdrenoMetal.bundle"
    if not (src_bundle / "Contents/MacOS/NativeAdrenoMetal").is_file():
        raise SystemExit(f"Missing built NativeAdrenoMetal executable under {src_bundle}")
    if not (src_bundle / "Contents/MacOS/libvulkan_freedreno.dylib").is_file():
        raise SystemExit(f"Missing built libvulkan_freedreno.dylib under {src_bundle}")

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    dst_bundle = out_dir / "NativeAdrenoMetal.bundle"
    if dst_bundle.exists():
        shutil.rmtree(dst_bundle)
    shutil.copytree(src_bundle, dst_bundle)
    trust_src = WORK_UX / "build/adreno-metal-plugin-macos27/trust.json"
    if trust_src.is_file():
        shutil.copy2(trust_src, out_dir / "trust.json")
    print(f"NativeAdrenoMetal.bundle ready: {dst_bundle}")


if __name__ == "__main__":
    main()
