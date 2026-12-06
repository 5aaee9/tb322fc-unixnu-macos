// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC Secondary MI2S RX (MODULE_ID_I2S_SINK 0x0700100A, PARAM_ID_I2S_INTF_CFG 0x08001019)
// AudioReach GPR packet builders extending PianoAudio/PianoAudioReach.h.
#ifndef TB322FC_AUDIO_REACH_H
#define TB322FC_AUDIO_REACH_H
#include <stdint.h>
#include "PianoAudioReach.h"
#ifdef __cplusplus
extern "C" {
#endif

#define TB322FC_AR_MOD_I2S_SINK 0x0700100Au
#define TB322FC_AR_PARAM_I2S_INTF_CFG 0x08001019u
#define TB322FC_AR_MI2S_BIT_CLOCK 1536000u  /* 48000 * 2 * 16 */

uint32_t tb322fc_ar_open_i2s_speaker(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t tb322fc_ar_config_i2s_speaker(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                                       const ArFormat *f);

#ifdef __cplusplus
}
#endif
#endif
