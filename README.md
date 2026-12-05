# UniXNU-tb322fc · Native macOS 27.3 (`26C5035r`) on Lenovo Legion Tab Y700 Gen 4

Clean-room, source-only [UniXNU](https://github.com/UniXNU/UniXNU) device port for bringing native **macOS 27.3 (`26C5035r`, arm64e, 4 KiB XNU)** to the **Lenovo Legion Tab Y700 Gen 4 (`TB322FC` / `elden`, Qualcomm Snapdragon 8 Elite `SM8750P`, 16 GB RAM / 512 GB UFS)** with GitHub Actions `macos-26` cloud builds and `age`-encrypted Draft Releases.

> **Strict Source-Only Policy:** Zero Apple binaries, IPSW files, vendor firmware blobs, device CPUIDs, or signing keys are stored in this repository.

## Hardware Target (`TB322FC` / `SM8750P`)

| Component | Specification |
| --- | --- |
| **SoC** | Qualcomm Snapdragon 8 Elite (`SM8750P`, 6× E-role + 2× P-role Oryon cores, MPIDR `0x0..0x500` + `0x10000..0x10100`) |
| **RAM** | 16 GB LPDDR5X (`0x8c0000000..0xc00000000` 13 GiB contiguous high window) |
| **Display** | CSOT 8.8" `1904 × 3040` Dual-DSI LCD, GOP splash framebuffer `0xfc800000` (`0x2b00000`, stride `7616`, `a8r8g8b8`, Write-Combine mapped) |
| **UEFI** | `sunflower2333/mu_wide_platforms@3e1d0520` (`PakalaPkg/PakalaNoSb.dsc`, `lenovo-y700g4`, `0xFF300000` / 4 MiB, `UFSDxe` omitted) + `UniXNU` + `DarwinBoot` (LZMA kernel support) + `EldenPayloadDxe` |
| **Storage** | UFS 4.0 (`0x1d84000`, SPI 265, GCC `0x177000` AHB `0x77028` / Aggre `0x770f0`, inherited APPS SMMU SID `0x60`) |
| **Early Debug** | GOP text console (`tb322fc-gop-console=1`) + polled DWC3 USB CDC-ACM (`0x0a600000`, QSCRATCH `0x0a6f8800`, SID `0x40`, Gunyah watchdog keepalive, panic-to-fastboot via PSCI `SYSTEM_RESET2`) |
| **OS Profile** | `macos-27.3-26C5035r` (`UniXNU/UniXNU@f383c9fa`, `xnu-12377.121.6@ac9718fb`) |

## Cloud Build Workflows (GitHub Actions `macos-26`)

1. **`checks.yml`** (`ubuntu-24.04`): Runs `python3 tools/ci_audit.py` (clean-room binary/secret scan, TOML/JSON schema, boot-args budget, patch series, Python syntax, `dtc` compilation).
2. **`uefi.yml`** (`macos-26`, **no secrets needed**): Builds `SILICIUM_UEFI-phase1.fd` + `tb322fc-uefi-phase1.img` (for immediate non-destructive `fastboot boot` UEFI menu verification) and `SILICIUM_UEFI-phase2.fd` (`EldenPayloadDxe` + LZMA `DarwinBoot`).
3. **`macos-kernel.yml`** (`macos-26`): Content-addressed XNU object cache (`tools/ci_cache.py`) + native & prelinked `macos-27.3-26C5035r` kernel (`kernel.macho.lzma`) + Stage 2 `NativeSoftMetal.bundle`.
4. **`macos-release.yml`** (`macos-26`): Full encrypted release pipeline modeled on `sheng-macos-dualboot-public` (`zstd | age -r "$UNIXNU_ARTIFACT_RECIPIENT" | split -b 1024m` → Draft Release).

### Required GitHub Secrets & Variables (Only for `macos-release.yml`)

- **Repository Secrets**:
  - `UNIXNU_UNIQUE_CHIP_ID`: 16-hex-digit CPUID from `fastboot getvar cpuid` (strip `0x`).
  - `UNIXNU_LAB_PASSWORD`: Initial macOS user password.
- **Repository Variable**:
  - `UNIXNU_ARTIFACT_RECIPIENT`: `age1...` public key generated locally with `age-keygen -o age.key` (keep `age.key` private on your machine).

## Safe Hardware Bring-Up Order

Always test via non-destructive RAM boot (`fastboot boot`) before writing any partition:

```sh
# Stage 1: Verify UEFI + UniXNU menu + volume keys + Reboot to Fastboot (writes nothing)
fastboot boot tb322fc-uefi-phase1.img
```

See [STATUS.md](STATUS.md) for current verification evidence and milestone tracking.
