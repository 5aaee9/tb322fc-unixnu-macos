/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC (SM8750P) Qualcomm PMIC GLINK battery manager codec (channel "PMIC_RTR_ADSP_APPS",
 * owner 0x800a = 32778). Uses mainline Linux SM8550/SM8750 qcom_battmgr property IDs,
 * applies elden's qcom,battery-current-inverted sign convention, and omits SM8750's bogus
 * BATT_POWER_NOW (property 22, which returns GetMaxLoad rather than instantaneous power). */
#ifndef TB322FC_BATTMGR_H
#define TB322FC_BATTMGR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TB322FC_BATTMGR_OWNER 32778u            /* 0x800a */
#define TB322FC_BATTMGR_OWNER_USBC 32779u       /* 0x800b (UCSI) */
#define TB322FC_BATTMGR_OWNER_PAN 32780u        /* 0x800c (USB-C altmode/port notify) */
#define TB322FC_BATTMGR_TYPE_REQUEST 1u
#define TB322FC_BATTMGR_TYPE_NOTIFY 2u

#define TB322FC_BATTMGR_OP_REQUEST_NOTIFICATION 0x04u
#define TB322FC_BATTMGR_OP_NOTIFICATION 0x07u
#define TB322FC_BATTMGR_OP_BATTERY_GET 0x30u
#define TB322FC_BATTMGR_OP_USB_GET 0x32u
#define TB322FC_BATTMGR_OP_PAN_WRITE 0x15u
#define TB322FC_BATTMGR_OP_PAN_NOTIFY 0x16u
#define TB322FC_BATTMGR_PAN_CMD_ENABLE 0x10u
#define TB322FC_BATTMGR_PAN_CMD_ACK 0x11u

#define TB322FC_BATTMGR_REQUEST_BYTES 24u
#define TB322FC_BATTMGR_ENABLE_BYTES 28u

enum {
    TbBmStatus = 0,
    TbBmHealth,
    TbBmPresent,
    TbBmChargeType,
    TbBmCapacity,
    TbBmVoltage,
    TbBmCurrent,
    TbBmCtrlLimit,
    TbBmTemperature,
    TbBmChargeCounter,
    TbBmCycles,
    TbBmDesign,
    TbBmFull,
    TbBmTimeToFull,
    TbBmTimeToEmpty,
    TbBmUsbOnline,
    TbBmUsbVoltage,
    TbBmUsbCurrent,
    TbBmUsbCurrentMax,
    TbBmUsbInputLimit,
    TbBmUsbType,
    TbBmUsbAdapter,
    TbBmFields
};

typedef struct {
    int32_t value[TbBmFields];
    uint32_t valid;
    uint32_t sticky_known;
    uint8_t cursor, in_flight, enabled, slow_due;
    uint32_t cycles_done, responses, notifications, errors, timeouts, ignored;
    uint32_t refresh_wanted;
    int last_timeout;
} Tb322fcBattmgr;

typedef struct {
    int present, external, charging, fully_charged;
    int percent;                  /* 0..100 */
    int charge_known;
    int external_known, status_known;
    int voltage_mv;               /* mV */
    int current_ma;               /* mA, positive while charging */
    int temperature;              /* hundredths of deg C */
    int temperature_valid;
    int raw_mah, full_mah, design_mah, cycles;
    int time_to_empty_min, time_to_full_min;  /* -1 unknown */
    int adapter_type;
    int adapter_mv, adapter_ma, adapter_watts;
    int ctrl_limit_ua;
} Tb322fcBatterySnapshot;

enum {
    TbBmIgnored = 0,
    TbBmAnswer = 1,
    TbBmCycleDone = 2,
    TbBmNotified = 3,
    TbBmEnabled = 4
};

void tb322fc_battmgr_init(Tb322fcBattmgr *b);
uint32_t tb322fc_battmgr_enable_request(uint8_t out[TB322FC_BATTMGR_ENABLE_BYTES]);
uint32_t tb322fc_battmgr_pan_request(uint8_t out[TB322FC_BATTMGR_REQUEST_BYTES], uint32_t cmd, uint32_t port);
void tb322fc_battmgr_refresh(Tb322fcBattmgr *b, int slow);
uint32_t tb322fc_battmgr_next(Tb322fcBattmgr *b, uint8_t out[TB322FC_BATTMGR_REQUEST_BYTES]);
void tb322fc_battmgr_timeout(Tb322fcBattmgr *b);
int tb322fc_battmgr_receive(Tb322fcBattmgr *b, const uint8_t *data, uint32_t length);
void tb322fc_battmgr_snapshot(const Tb322fcBattmgr *b, Tb322fcBatterySnapshot *s);

#ifdef __cplusplus
}
#endif

#endif
