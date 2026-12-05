// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOTypes.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

IOReturn tb322fc_a830_board_start(unsigned level);
void native_tb322fc_a830_start(void);

#ifdef __cplusplus
}
#endif
