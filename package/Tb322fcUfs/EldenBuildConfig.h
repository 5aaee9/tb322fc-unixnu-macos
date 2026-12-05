// SPDX-License-Identifier: BSD-2-Clause-Patent
// Elden (TB322FC, SM8750) build selection for the arm64e source-storage path.
// build-sheng-source-storage.py passes only the source-API defines, so the board
// switches that the iPadOS 17 archive got on the command line live here.
#ifndef ELDEN_BUILD_CONFIG_H
#define ELDEN_BUILD_CONFIG_H
#ifndef NATIVE_UFS_SM8750
#define NATIVE_UFS_SM8750 1          // SM8750 GCC branches, LUN discovery, link wake
#endif
#ifndef NATIVE_UFS_READ_ONLY
#define NATIVE_UFS_READ_ONLY 1       // before the verified Elden Data window opens, only read-side commands are admitted
#endif
#define ELDEN_UFS_DATA_TAIL 1
#ifndef NATIVE_UFS_PROBE_ONLY
#define NATIVE_UFS_PROBE_ONLY 0
#endif
#ifndef ELDEN_INHERITED_UFS_DMA
#define ELDEN_INHERITED_UFS_DMA 1    // keep firmware's SID 0x60 identity route; no SMMU writes
#endif
#ifndef UFS_ROOT_PARTITION
#ifdef TB322FC_ROOT_PARTITION
#define UFS_ROOT_PARTITION TB322FC_ROOT_PARTITION
#else
#define UFS_ROOT_PARTITION "unixnu"
#endif
#endif
#endif
