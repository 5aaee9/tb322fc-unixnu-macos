#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline hygiene, config, patch-series, Python, and DTS audit for UniXNU-tb322fc."""
from __future__ import annotations

import json
import py_compile
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

FORBIDDEN_EXTS = {
    ".efi", ".fd", ".img", ".dmg", ".ipsw", ".dbr", ".macho", ".age", ".bin", ".key", ".dtb",
}
SECRET_PATTERNS = [
    re.compile(r"AGE-SECRET-KEY-1[0-9A-Z]+"),
    re.compile(r"ghp_[A-Za-z0-9]{20,}"),
    re.compile(r"gho_[A-Za-z0-9]{20,}"),
    re.compile(r"-----BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY-----"),
]


def main() -> None:
    errors: list[str] = []

    # 1. No binary blobs or secrets tracked/present in repo tree (excluding .git/.work/out/.cache)
    skip_top = {".git", ".work", "out", ".cache", "third_party", "private", "local-inputs"}
    for p in sorted(ROOT.rglob("*")):
        rel = p.relative_to(ROOT)
        if rel.parts[0] in skip_top or p.is_dir():
            continue
        if p.suffix.lower() in FORBIDDEN_EXTS:
            errors.append(f"Forbidden binary file in source tree: {rel}")
            continue
        if p.stat().st_size <= 2 * 1024 * 1024:
            try:
                text = p.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for pat in SECRET_PATTERNS:
                if pat.search(text):
                    errors.append(f"Potential secret matched {pat.pattern} in {rel}")

    # 2. Validate JSON & TOML configs
    try:
        lock = json.loads((ROOT / "upstream.lock.json").read_text())
        assert lock["os_profile"] == "macos-27.3-26C5035r"
        assert len(lock["unixnu"]["commit"]) == 40
        assert len(lock["uefi"]["commit"]) == 40
    except Exception as exc:
        errors.append(f"upstream.lock.json invalid: {exc}")

    for toml_rel in ("board.toml", "feeds.toml", "hardware.toml", "soc/sm8750/soc.toml"):
        try:
            tomllib.loads((ROOT / toml_rel).read_text())
        except Exception as exc:
            errors.append(f"{toml_rel} invalid TOML: {exc}")

    # 3. Validate canonical boot-args
    r = subprocess.run([sys.executable, str(ROOT / "tools/tb322fc_bootargs.py"), "--check"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        errors.append(f"boot-args check failed: {r.stdout}{r.stderr}")
    else:
        print(r.stdout.strip())

    # 4. Verify patch series entries exist
    for series_path in (ROOT / "patches/pre-os/series", ROOT / "patches/xnu/core/series"):
        if not series_path.is_file():
            errors.append(f"Missing patch series: {series_path.relative_to(ROOT)}")
            continue
        for raw in series_path.read_text().splitlines():
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            target = series_path.parent / line
            if not target.is_file():
                errors.append(f"Missing patch listed in {series_path.relative_to(ROOT)}: {line}")

    # 5. Syntax-check all Python files
    for py in sorted(list((ROOT / "scripts").glob("*.py")) + list((ROOT / "tools").glob("*.py"))):
        try:
            py_compile.compile(str(py), doraise=True)
        except py_compile.PyCompileError as exc:
            errors.append(f"Python syntax error: {exc}")

    # 6. Verify DTS compiles cleanly when dtc is available
    dtc = shutil.which("dtc")
    if dtc:
        with tempfile.TemporaryDirectory(prefix="tb322fc-dtc-") as tmp:
            for dts in ("dts/tb322fc.dts", "dts/tb322fc-firmware-memory.dts"):
                out = Path(tmp) / (Path(dts).stem + ".dtb")
                res = subprocess.run(
                    [dtc, "-I", "dts", "-O", "dtb", "-i", str(ROOT / "soc/sm8750/dts"), "-o", str(out), str(ROOT / dts)],
                    capture_output=True, text=True,
                )
                if res.returncode != 0:
                    errors.append(f"dtc failed for {dts}: {res.stderr}")
                else:
                    print(f"dtc OK: {dts} ({out.stat().st_size} bytes)")
    else:
        print("dtc not installed; skipped DTS compile check")

    if errors:
        print("AUDIT FAILED:")
        for e in errors:
            print("  -", e)
        raise SystemExit(1)
    print("AUDIT PASSED: source-only clean-room invariants verified.")


if __name__ == "__main__":
    main()
