/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Tb322fcBattmgr.h"

/* Standard mainline Linux drivers/power/supply/qcom_battmgr.c SM8550/SM8750 property IDs.
 * BATT_POWER_NOW (22) is intentionally omitted: SM8750 firmware returns GetMaxLoad there. */
static const struct {
    uint8_t opcode;
    uint8_t property;
    uint8_t slow;
} kFields[TbBmFields] = {
    [TbBmStatus]        = {TB322FC_BATTMGR_OP_BATTERY_GET, 0,  0},
    [TbBmHealth]        = {TB322FC_BATTMGR_OP_BATTERY_GET, 1,  1},
    [TbBmPresent]       = {TB322FC_BATTMGR_OP_BATTERY_GET, 2,  0},
    [TbBmChargeType]    = {TB322FC_BATTMGR_OP_BATTERY_GET, 3,  0},
    [TbBmCapacity]      = {TB322FC_BATTMGR_OP_BATTERY_GET, 4,  0},
    [TbBmVoltage]       = {TB322FC_BATTMGR_OP_BATTERY_GET, 7,  0},
    [TbBmCurrent]       = {TB322FC_BATTMGR_OP_BATTERY_GET, 9,  0},
    [TbBmCtrlLimit]     = {TB322FC_BATTMGR_OP_BATTERY_GET, 10, 0},
    [TbBmTemperature]   = {TB322FC_BATTMGR_OP_BATTERY_GET, 12, 0},
    [TbBmChargeCounter] = {TB322FC_BATTMGR_OP_BATTERY_GET, 14, 0},
    [TbBmCycles]        = {TB322FC_BATTMGR_OP_BATTERY_GET, 15, 1},
    [TbBmDesign]        = {TB322FC_BATTMGR_OP_BATTERY_GET, 16, 1},
    [TbBmFull]          = {TB322FC_BATTMGR_OP_BATTERY_GET, 17, 1},
    [TbBmTimeToFull]    = {TB322FC_BATTMGR_OP_BATTERY_GET, 19, 0},
    [TbBmTimeToEmpty]   = {TB322FC_BATTMGR_OP_BATTERY_GET, 20, 0},
    [TbBmUsbOnline]     = {TB322FC_BATTMGR_OP_USB_GET,     0,  0},
    [TbBmUsbVoltage]    = {TB322FC_BATTMGR_OP_USB_GET,     1,  0},
    [TbBmUsbCurrent]    = {TB322FC_BATTMGR_OP_USB_GET,     3,  0},
    [TbBmUsbCurrentMax] = {TB322FC_BATTMGR_OP_USB_GET,     4,  0},
    [TbBmUsbInputLimit] = {TB322FC_BATTMGR_OP_USB_GET,     5,  0},
    [TbBmUsbType]       = {TB322FC_BATTMGR_OP_USB_GET,     6,  0},
    [TbBmUsbAdapter]    = {TB322FC_BATTMGR_OP_USB_GET,     7,  0},
};

#define NO_CYCLE 0xffu

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_header(uint8_t *out, uint32_t owner, uint32_t opcode)
{
    put32(out + 0, owner);
    put32(out + 4, TB322FC_BATTMGR_TYPE_REQUEST);
    put32(out + 8, opcode);
}

void tb322fc_battmgr_init(Tb322fcBattmgr *b)
{
    for (unsigned i = 0; i < sizeof(*b); ++i) {
        ((uint8_t *)b)[i] = 0;
    }
    b->cursor = NO_CYCLE;
    b->last_timeout = -1;
}

uint32_t tb322fc_battmgr_enable_request(uint8_t out[TB322FC_BATTMGR_ENABLE_BYTES])
{
    put_header(out, TB322FC_BATTMGR_OWNER, TB322FC_BATTMGR_OP_REQUEST_NOTIFICATION);
    put32(out + 12, 0);    /* battery 0 */
    put32(out + 16, 0);    /* power state */
    put32(out + 20, 1);    /* low capacity threshold (%) */
    put32(out + 24, 100);  /* high capacity threshold (%) */
    return TB322FC_BATTMGR_ENABLE_BYTES;
}

uint32_t tb322fc_battmgr_pan_request(uint8_t out[TB322FC_BATTMGR_REQUEST_BYTES], uint32_t cmd, uint32_t port)
{
    for (unsigned i = 0; i < TB322FC_BATTMGR_REQUEST_BYTES; ++i) {
        out[i] = 0;
    }
    put_header(out, TB322FC_BATTMGR_OWNER_PAN, TB322FC_BATTMGR_OP_PAN_WRITE);
    put32(out + 12, cmd);
    put32(out + 16, port);
    return TB322FC_BATTMGR_REQUEST_BYTES;
}

static void skip_to_wanted(Tb322fcBattmgr *b)
{
    while (b->cursor < TbBmFields && kFields[b->cursor].slow && !b->slow_due) {
        b->cursor++;
    }
}

static void advance(Tb322fcBattmgr *b)
{
    b->in_flight = 0;
    b->cursor++;
    skip_to_wanted(b);
}

void tb322fc_battmgr_refresh(Tb322fcBattmgr *b, int slow)
{
    if (b->cursor != NO_CYCLE) {
        b->refresh_wanted = slow ? 2u : (b->refresh_wanted ? b->refresh_wanted : 1u);
        return;
    }
    b->slow_due = (uint8_t)(slow || !(b->valid & (1u << TbBmFull)));
    b->cursor = 0;
    b->in_flight = 0;
    skip_to_wanted(b);
}

uint32_t tb322fc_battmgr_next(Tb322fcBattmgr *b, uint8_t out[TB322FC_BATTMGR_REQUEST_BYTES])
{
    if (b->in_flight || b->cursor == NO_CYCLE || b->cursor >= TbBmFields) {
        return 0;
    }
    put_header(out, TB322FC_BATTMGR_OWNER, kFields[b->cursor].opcode);
    put32(out + 12, 0);
    put32(out + 16, kFields[b->cursor].property);
    put32(out + 20, 0);
    b->in_flight = 1;
    return TB322FC_BATTMGR_REQUEST_BYTES;
}

static int finish(Tb322fcBattmgr *b)
{
    if (b->cursor == NO_CYCLE || b->cursor < TbBmFields) {
        return 0;
    }
    b->cursor = NO_CYCLE;
    b->cycles_done++;
    if (b->refresh_wanted) {
        const int slow = b->refresh_wanted == 2u;
        b->refresh_wanted = 0;
        tb322fc_battmgr_refresh(b, slow);
    }
    return 1;
}

void tb322fc_battmgr_timeout(Tb322fcBattmgr *b)
{
    if (b->cursor == NO_CYCLE || !b->in_flight) {
        return;
    }
    b->timeouts++;
    b->last_timeout = b->cursor;
    b->valid &= ~(1u << b->cursor);
    advance(b);
    finish(b);
}

int tb322fc_battmgr_receive(Tb322fcBattmgr *b, const uint8_t *data, uint32_t length)
{
    if (length < 12 || le32(data) != TB322FC_BATTMGR_OWNER) {
        b->ignored++;
        return TbBmIgnored;
    }
    const uint32_t type = le32(data + 4);
    const uint32_t opcode = le32(data + 8);
    if (opcode == TB322FC_BATTMGR_OP_NOTIFICATION) {
        b->notifications++;
        const uint32_t what = length >= 16 ? (le32(data + 12) & 0xffu) : 0u;
        tb322fc_battmgr_refresh(b, what == 0x81u);
        return TbBmNotified;
    }
    if (type != TB322FC_BATTMGR_TYPE_REQUEST) {
        b->ignored++;
        return TbBmIgnored;
    }
    if (opcode == TB322FC_BATTMGR_OP_REQUEST_NOTIFICATION) {
        b->enabled = 1;
        return TbBmEnabled;
    }
    if (b->cursor == NO_CYCLE || b->cursor >= TbBmFields || !b->in_flight || length < 24) {
        b->ignored++;
        return TbBmIgnored;
    }
    const uint32_t property = le32(data + 12);
    const uint32_t value = le32(data + 16);
    const uint32_t result = le32(data + 20);
    if (opcode != kFields[b->cursor].opcode || property != kFields[b->cursor].property) {
        b->ignored++;
        return TbBmIgnored;
    }
    b->responses++;
    if (result) {
        b->errors++;
        b->valid &= ~(1u << b->cursor);
    } else {
        b->value[b->cursor] = (int32_t)value;
        b->valid |= (1u << b->cursor);
        b->sticky_known |= (1u << b->cursor) & ((1u << TbBmStatus) | (1u << TbBmUsbOnline));
    }
    advance(b);
    return finish(b) ? TbBmCycleDone : TbBmAnswer;
}

void tb322fc_battmgr_snapshot(const Tb322fcBattmgr *b, Tb322fcBatterySnapshot *s)
{
#define HAS(f) (((b->valid | b->sticky_known) >> (f)) & 1u)
#define V(f) (b->value[(f)])
    const int status = HAS(TbBmStatus) ? V(TbBmStatus) : 0; /* 1=charging, 2=discharging, 3=not-charging, 4=full */
    s->present = HAS(TbBmPresent) ? (V(TbBmPresent) != 0) : HAS(TbBmCapacity);
    s->external_known = HAS(TbBmUsbOnline);
    s->status_known = HAS(TbBmStatus);
    s->external = HAS(TbBmUsbOnline) && V(TbBmUsbOnline) != 0;

    int percent = HAS(TbBmCapacity) ? ((V(TbBmCapacity) + 50) / 100) : 0;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s->percent = percent;
    s->charge_known = HAS(TbBmCapacity);

    s->charging = s->external && status == 1;
    s->fully_charged = s->external && (status == 4 || s->percent == 100);
    s->voltage_mv = HAS(TbBmVoltage) ? (V(TbBmVoltage) / 1000) : 0;

    /* TB322FC (elden.dts:608) sets qcom,battery-current-inverted:
     * firmware reports discharge positive / charge negative -> invert so macOS sees
     * positive Amperage while charging and negative while discharging. */
    s->current_ma = HAS(TbBmCurrent) ? (-V(TbBmCurrent) / 1000) : 0;

    /* Sanity bounds: -40.00 C to +90.00 C (hundredths of deg C). */
    s->temperature_valid = HAS(TbBmTemperature) && V(TbBmTemperature) >= -4000 && V(TbBmTemperature) <= 9000;
    s->temperature = s->temperature_valid ? V(TbBmTemperature) : 0;

    s->raw_mah = HAS(TbBmChargeCounter) ? (V(TbBmChargeCounter) / 1000) : 0;
    s->full_mah = HAS(TbBmFull) ? (V(TbBmFull) / 1000) : 0;
    s->design_mah = HAS(TbBmDesign) ? (V(TbBmDesign) / 1000) : 0;
    s->cycles = HAS(TbBmCycles) ? V(TbBmCycles) : 0;
    s->ctrl_limit_ua = HAS(TbBmCtrlLimit) ? V(TbBmCtrlLimit) : 0;

    s->time_to_empty_min = (HAS(TbBmTimeToEmpty) && V(TbBmTimeToEmpty) > 0 && V(TbBmTimeToEmpty) < 100 * 3600)
                               ? (V(TbBmTimeToEmpty) / 60)
                               : -1;
    s->time_to_full_min = (HAS(TbBmTimeToFull) && V(TbBmTimeToFull) > 0 && V(TbBmTimeToFull) < 100 * 3600)
                              ? (V(TbBmTimeToFull) / 60)
                              : -1;

    if (s->external) {
        s->adapter_type = HAS(TbBmUsbAdapter) && V(TbBmUsbAdapter) > 0
                              ? V(TbBmUsbAdapter)
                              : (HAS(TbBmUsbType) ? V(TbBmUsbType) : 0);
        s->adapter_mv = HAS(TbBmUsbVoltage) ? (V(TbBmUsbVoltage) / 1000) : 0;
        int ma = HAS(TbBmUsbCurrent) ? (V(TbBmUsbCurrent) / 1000) : 0;
        if (ma == 0 && HAS(TbBmUsbCurrentMax)) {
            ma = V(TbBmUsbCurrentMax) / 1000;
        }
        if (s->adapter_mv < 0) s->adapter_mv = 0;
        if (ma < 0) ma = -ma;
        s->adapter_ma = ma;
        s->adapter_watts = (int)(((int64_t)s->adapter_mv * s->adapter_ma + 500000) / 1000000);
    } else {
        s->adapter_type = 0;
        s->adapter_mv = 0;
        s->adapter_ma = 0;
        s->adapter_watts = 0;
    }
#undef HAS
#undef V
}
