/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB322FC Secondary MI2S RX AudioReach packet builders:
 *   - Speaker device subgraph 0x4005: [LOG 0x6050] -> [MFC 0x6051] -> [I2S_SINK 0x6052 (0x0700100A)]
 *   - PARAM_ID_I2S_INTF_CFG (0x08001019): lpaif_type=0 (LPAIF), intf_idx=1 (SECONDARY),
 *     sd_line_idx=2 (DATA_LINE_SD1 -> gpio124 i2s1_data1), ws_src=1 (INTERNAL)
 *   - Verified directly against TB322FC's Lenovo-Y700-Gen4-tplg.bin and elden.dts. */
#include "Tb322fcAudioReach.h"
#include "PianoGpr.h"

#define PARAM_HEADER 16u
#define CMD_HEADER 16u
#define PARAM_CONTAINER_CONFIG 0x08001000u
#define PARAM_SG_CONFIG 0x08001001u
#define PARAM_MODULE_LIST 0x08001002u
#define PARAM_MODULE_PROP 0x08001003u
#define PARAM_MODULE_CONN 0x08001004u
#define PROP_SG_PERF 0x0800100Eu
#define PROP_SG_DIRECTION 0x0800100Fu
#define PROP_SG_SCENARIO 0x08001010u
#define PROP_CONT_CAPS 0x08001011u
#define PROP_CONT_POS 0x08001012u
#define PROP_CONT_STACK 0x08001013u
#define PROP_CONT_DOMAIN 0x08001014u
#define PROP_PORT_INFO 0x08001015u
#define PARAM_HW_EP_MF 0x08001017u
#define PARAM_FRAME_SIZE_FACTOR 0x08001018u
#define CONTAINER_GC 0x0B001001u
#define FIXED_POINT 1u
#define PERF_LOW_LATENCY 2u
#define DIR_TX 1u
#define SCENARIO_PLAYBACK 1u
#define POS_GLOBAL_DEV 4u
#define DOMAIN_ADSP 2u
#define STACK_BYTES 8192u
#define OUT_PORT 1u
#define IN_PORT 2u

typedef struct {
    uint8_t *p;
    uint32_t n;
    uint32_t cap;
    int bad;
} W;

static void put8(W *w, uint32_t v)
{
    if (w->n + 1u > w->cap) {
        w->bad = 1;
        return;
    }
    w->p[w->n++] = (uint8_t)v;
}
static void put16(W *w, uint32_t v) { put8(w, v); put8(w, v >> 8); }
static void put32(W *w, uint32_t v) { put16(w, v); put16(w, v >> 16); }
static void pad_to(W *w, uint32_t end) { while (!w->bad && w->n < end) put8(w, 0); }
static uint32_t align8(uint32_t v) { return (v + 7u) & ~7u; }
static void set32(W *w, uint32_t at, uint32_t v)
{
    if (at + 4u <= w->n) {
        w->p[at] = (uint8_t)v;
        w->p[at + 1u] = (uint8_t)(v >> 8);
        w->p[at + 2u] = (uint8_t)(v >> 16);
        w->p[at + 3u] = (uint8_t)(v >> 24);
    }
}

static void begin(W *w, uint8_t *out, uint32_t capacity, uint32_t port, uint32_t dst, uint32_t token, uint32_t opcode)
{
    w->p = out;
    w->n = 0;
    w->cap = capacity < GPR_MAX_PACKET ? capacity : GPR_MAX_PACKET;
    w->bad = 0;
    put32(w, 0);
    put32(w, GPR_DOMAIN_ADSP | (GPR_DOMAIN_APPS << 8));
    put32(w, port);
    put32(w, dst);
    put32(w, token);
    put32(w, opcode);
}

static uint32_t finish(W *w)
{
    if (w->bad) return 0;
    set32(w, 0, (GPR_VERSION & 0xfu) | ((GPR_HEADER_BYTES / 4u) << 4) | (w->n << 8));
    return w->n;
}

static uint32_t cmd_start(W *w)
{
    uint32_t at = w->n;
    put32(w, 0); put32(w, 0); put32(w, 0); put32(w, 0);
    return at;
}
static void cmd_end(W *w, uint32_t at) { set32(w, at + 12u, w->n - at - CMD_HEADER); }

static uint32_t param_start(W *w, uint32_t iid, uint32_t id)
{
    uint32_t at = w->n;
    put32(w, iid); put32(w, id); put32(w, 0); put32(w, 0);
    return at;
}
static void param_end(W *w, uint32_t at)
{
    pad_to(w, at + align8(w->n - at));
    set32(w, at + 8u, w->n - at - PARAM_HEADER);
}

uint32_t tb322fc_ar_open_i2s_speaker(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token)
{
    W w;
    begin(&w, out, capacity, port, AR_APM_IID, token, AR_OP_GRAPH_OPEN);
    const uint32_t cmd = cmd_start(&w);

    uint32_t at = param_start(&w, AR_APM_IID, PARAM_SG_CONFIG);
    put32(&w, 1);
    put32(&w, AR_SG_SPEAKER); put32(&w, 3);
    put32(&w, PROP_SG_PERF); put32(&w, 4); put32(&w, PERF_LOW_LATENCY);
    put32(&w, PROP_SG_DIRECTION); put32(&w, 4); put32(&w, DIR_TX);
    put32(&w, PROP_SG_SCENARIO); put32(&w, 4); put32(&w, SCENARIO_PLAYBACK);
    param_end(&w, at);

    at = param_start(&w, AR_APM_IID, PARAM_CONTAINER_CONFIG);
    put32(&w, 1);
    put32(&w, AR_SG_SPEAKER); put32(&w, 4);
    put32(&w, PROP_CONT_CAPS); put32(&w, 8); put32(&w, 1); put32(&w, CONTAINER_GC);
    put32(&w, PROP_CONT_POS); put32(&w, 4); put32(&w, POS_GLOBAL_DEV);
    put32(&w, PROP_CONT_STACK); put32(&w, 4); put32(&w, STACK_BYTES);
    put32(&w, PROP_CONT_DOMAIN); put32(&w, 4); put32(&w, DOMAIN_ADSP);
    param_end(&w, at);

    at = param_start(&w, AR_APM_IID, PARAM_MODULE_LIST);
    put32(&w, 1);
    put32(&w, AR_SG_SPEAKER); put32(&w, AR_SG_SPEAKER); put32(&w, 3);
    put32(&w, AR_MOD_LOG); put32(&w, AR_IID_SPK_LOG);
    put32(&w, AR_MOD_MFC); put32(&w, AR_IID_SPK_MFC);
    put32(&w, TB322FC_AR_MOD_I2S_SINK); put32(&w, AR_IID_SPK_TDM);
    param_end(&w, at);

    at = param_start(&w, AR_APM_IID, PARAM_MODULE_PROP);
    put32(&w, 3);
    put32(&w, AR_IID_SPK_LOG); put32(&w, 1); put32(&w, PROP_PORT_INFO); put32(&w, 8); put32(&w, 1); put32(&w, 1);
    put32(&w, AR_IID_SPK_MFC); put32(&w, 1); put32(&w, PROP_PORT_INFO); put32(&w, 8); put32(&w, 1); put32(&w, 1);
    put32(&w, AR_IID_SPK_TDM); put32(&w, 1); put32(&w, PROP_PORT_INFO); put32(&w, 8); put32(&w, 1); put32(&w, 0);
    param_end(&w, at);

    at = param_start(&w, AR_APM_IID, PARAM_MODULE_CONN);
    put32(&w, 2);
    put32(&w, AR_IID_SPK_LOG); put32(&w, OUT_PORT); put32(&w, AR_IID_SPK_MFC); put32(&w, IN_PORT);
    put32(&w, AR_IID_SPK_MFC); put32(&w, OUT_PORT); put32(&w, AR_IID_SPK_TDM); put32(&w, IN_PORT);
    param_end(&w, at);

    cmd_end(&w, cmd);
    return finish(&w);
}

uint32_t tb322fc_ar_config_i2s_speaker(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                                       const ArFormat *f)
{
    if (!f || !f->rate || !f->bits || !f->channels) {
        return 0;
    }
    W w;
    begin(&w, out, capacity, port, AR_APM_IID, token, AR_OP_SET_CFG);
    const uint32_t cmd = cmd_start(&w);

    /* PARAM_ID_I2S_INTF_CFG: {u32 lpaif_type=0, u32 intf_idx=1 (SECONDARY), u16 sd_line_idx=2 (SD1), u16 ws_src=1 (INTERNAL)} */
    uint32_t at = param_start(&w, AR_IID_SPK_TDM, TB322FC_AR_PARAM_I2S_INTF_CFG);
    put32(&w, 0u);  /* LPAIF */
    put32(&w, 1u);  /* SECONDARY MI2S */
    put16(&w, 2u);  /* DATA_LINE_SD1 -> gpio124 i2s1_data1 */
    put16(&w, 1u);  /* INTERNAL WS/BCLK */
    param_end(&w, at);

    /* PARAM_ID_HW_EP_MF_CFG */
    at = param_start(&w, AR_IID_SPK_TDM, PARAM_HW_EP_MF);
    put32(&w, f->rate);
    put16(&w, f->bits);
    put16(&w, f->channels);
    put32(&w, FIXED_POINT);
    param_end(&w, at);

    /* PARAM_ID_HW_EP_FRAME_SIZE_FACTOR */
    at = param_start(&w, AR_IID_SPK_TDM, PARAM_FRAME_SIZE_FACTOR);
    put32(&w, 1u);
    param_end(&w, at);

    cmd_end(&w, cmd);
    return finish(&w);
}
