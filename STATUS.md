# TB322FC macOS 27.3 Bring-Up Status

| Stage | Scope | Status | Evidence |
| --- | --- | --- | --- |
| **Stage 0** | Read-only live tablet probe | ✅ Verified | `TB322FC_PRC`, `SM8750P`, 16 GB RAM / 512 GB UFS, `ZUXOS_1.5.10.229`, slot `_a`, unlocked; LUN 0 has `userdata` (`sda16`), `linux-esp` (`sda17`), `rootfs` (`sda18`), `unixnu` (`sda19`, 128 GiB) |
| **Stage 1A** | Repo scaffold, DTS, SM8750P/macOS 27.3 XNU patches, DarwinBoot LZMA patch, clean-room audit | ✅ Verified | `dtc` compiles `tb322fc.dts`; all XNU & DarwinBoot patches apply cleanly; `tools/ci_audit.py` passes |
| **Stage 1B** | GitHub Actions `uefi.yml` Phase 1/2 UEFI + DarwinBoot boot menu | ✅ Verified | Phase 2 RELEASE UEFI FD boots cleanly on physical TB322FC via `fastboot boot` |
| **Stage 1C** | Native arm64e 4 KiB XNU `12377.121.6` prelink + 8-core Oryon SMP + 47-bit TTBR0 (`T0SZ=17`) | ✅ Verified | 8-core Oryon SMP online, 8.00 GiB owned memory window, early GOP console live |
| **Stage 2** | UFS 4.0 DMA takeover, RSA-3072 `SHNGROOT` v2 verified root, 90 GiB persistent APFS `Data`, `GopDisplay` (`1904x3040`) | ✅ Verified | Verified root & Cryptex1 auth pass; persistent APFS `Data` mounts read-write; `GopDisplay` scanout live |
| **Stage 3A** | **SM8750P Adreno 830 KMD (`Tb322fcA830`) + Mesa Turnip A830 + `metal2vulkan` + `NativeAdrenoMetal.bundle` live macOS 27.3 Desktop** | ✅ Verified (Hardware) | S0–S10 GPU bring-up passes (`GPU RUN 160M b0 g1/b2 s43+ f0 h0 r23 p1 51C`, Lenovo-signed `gen80000_zap.mbn`, SMMU CB0+CB2, GMU/HFI/CP, TSENS2); `WindowServer`, `MenuBarAgent`, `loginwindow` render on Adreno 830 Metal; `acm_fastsim=1` completes login into live macOS 27.3 Desktop |
| **Stage 3B** | Peripherals: NT36536 touch, AW99706 backlight, WCN7861 Wi-Fi/BT, audio, battery/PMIC | 📋 Next | Planned now that hardware-accelerated macOS 27.3 Desktop is live |
