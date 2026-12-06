// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) dual Awinic AW88461 speaker amplifier driver over bit-banged i2c9 (GPIO 4/5).
#pragma once
#include <stdint.h>

extern "C" {
int tb322fc_aw88461_init(void);
int tb322fc_aw88461_start(void);
void tb322fc_aw88461_stop(void);
void tb322fc_aw88461_set_volume(int percent, int mute);
}
