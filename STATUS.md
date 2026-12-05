# TB322FC macOS 27.3 Bring-Up Status

| Stage | Scope | Status | Evidence |
| --- | --- | --- | --- |
| **Stage 0** | Read-only live tablet probe | ✅ Verified | `TB322FC_PRC`, `SM8750P`, 16 GB RAM / 512 GB UFS, `ZUXOS_1.5.10.229`, slot `_a`, unlocked; LUN 0 has `userdata` (`sda16`), `linux-esp` (`sda17`), `rootfs` (`sda18`) |
| **Stage 1A** | Repo scaffold, DTS, 11 SM8750P/macOS 27.3 XNU patches, DarwinBoot LZMA patch, clean-room audit | ✅ Verified (offline) | `dtc` compiles `tb322fc.dts`; all 11 XNU patches pass zero-fuzz `git apply --check` on `xnu-12377.121.6` + `UniXNU@f383c9fa`; DarwinBoot LZMA & UEFI menu patches pass `git apply --check`; `tools/ci_audit.py` passes |
| **Stage 1B** | GitHub Actions `uefi.yml` Phase 1 build & `fastboot boot tb322fc-uefi-phase1.img` | ⏳ Ready to run | Push to GitHub and dispatch `uefi.yml` (`phase=both`) |
| **Stage 1C** | GitHub Actions `macos-kernel.yml` (`stage=prelink`) & RAM XNU early console test | ⏳ Pending Stage 1B | Needs `uefi.yml` + `macos-kernel.yml` CI pass |
| **Stage 2** | `macos-release.yml` APFS root/Data + GOP + `NativeSoftMetal` macOS 27.3 Desktop | ⏳ Pending Stage 1C | Needs `fastboot getvar cpuid` + GitHub Secrets/age key |
| **Stage 3** | Peripherals: NT36536 touch, AW99706 backlight, Adreno 830 Metal, WCN7861 Wi-Fi/BT, audio, battery | 📋 Planned | Tracked after Stage 2 desktop milestone |
