// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// SM8750P USB resources for Lenovo Legion Tab Y700 Gen 4 (TB322FC / elden).
// Cross-checked against TB322FC Linux DTS/GCC and dwc3-qcom.
#define TB322FC_USB_GCC_PHYS       0x00139000ULL
#define TB322FC_USB_GCC_BYTES      0x1000U
#define TB322FC_USB_GDSCR          0x04U
#define TB322FC_USB_MASTER_CLK     0x18U
#define TB322FC_USB_CFG_CLK        0x8cU
#define TB322FC_USB_AGGRE_CLK      0x90U
#define TB322FC_USB_DWC_PHYS       0x0a600000ULL
#define TB322FC_USB_DWC_BYTES      0xe000U
#define TB322FC_USB_SMMU_PHYS      0x15000000ULL
#define TB322FC_USB_SMMU_BYTES     0x100000U
#define TB322FC_USB_SID            0x40U
#define TB322FC_USB_QSCRATCH_PHYS  0x0a6f8800ULL
#define TB322FC_USB_QSCRATCH_BYTES 0x100U
