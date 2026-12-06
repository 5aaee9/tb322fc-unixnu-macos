// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (Lenovo Legion Tab Y700 Gen 4, SM8750P) native macOS 27.3 speaker audio driver.
//
// Architecture:
//   - CoreAudio HAL front-end: PianoAudioDevice.cpp (reparents under IOAudio2Device /
//     IOAudio2DeviceUserClient with zero IOAudio2Family link symbols, exposes built-in "Speaker").
//   - ADSP transport: adsp_apps GLINK channel over Tb322fcPower's PianoAdspContract, GPR downstream
//     client ports (APM=3, PRM=7, Data=0x10000000 per TB322FC patch 0067).
//   - AudioReach pipeline: Secondary MI2S RX (MODULE_ID_I2S_SINK 0x0700100A, SD1 -> gpio124),
//     48 kHz 16-bit stereo, 1.536 MHz BCLK (PRM clock 0x202), <4 GiB DMA slice at 0x9da00000
//     with SMMU streams 0x1001/0x1081/0x1041/0x1061 bypassed.
//   - Speaker amplifiers: dual Awinic AW88461 (0x34 Left, 0x37 Right) started AFTER MI2S BE graph
//     starts (patch 0068) so BCLK is live during PLL lock.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include <PianoAdspContract.h>
#include <PianoDspMemory.h>
#include "AudioDspLink.h"
#include "AudioPcm.h"
#include "AudioPower.h"
#include "PianoAudioReach.h"
#include "PianoGpr.h"
#include "SmmuStream.h"
#include "Tb322fcAudioReach.h"
#include "Tb322fcAw88461.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
extern unsigned long gPhysBase, gPhysSize;
void tb322fc_piano_audio_meta_init(void) __asm__("__GLOBAL__sub_I_PianoAudioDevice.cpp");
void piano_audio_producer_trace(uint32_t, uint32_t, uint64_t, uint64_t, uint64_t) {}
}

namespace {

constexpr uint64_t kTlmmBasePa = 0x0f100000ull;
constexpr uint64_t kSmmuBasePa = 0x15000000ull;
constexpr uint64_t kSmmuBytes = 0x100000ull;
constexpr uint16_t kSmmuStreams[4] = {0x1001u, 0x1081u, 0x1041u, 0x1061u};
constexpr uint32_t kMi2sPins[3] = {121u, 123u, 124u};  // i2s1_sck, i2s1_ws, i2s1_data1

constexpr uint32_t kDmaBytes = 128u * 1024u;
constexpr uint32_t kPeriodFrames = 480u;              // 10 ms at 48 kHz
constexpr uint32_t kPeriodBytes = kPeriodFrames * 4u; // stereo S16 = 1920 B
constexpr uint32_t kDmaSlots = 8u;
constexpr uint32_t kMaxInFlight = 4u;
constexpr uint32_t kFifoFrames = 16384u;              // ~341 ms ring buffer

struct MmioMap {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0;
};

struct Mi2sPin {
    MmioMap mmio;
    uint32_t origCtl = 0;
    uint32_t origIo = 0;
};

uint32_t gAudioStarted = 0;
IOLock *gFifoLock = nullptr;
int16_t *gFifo = nullptr;
uint32_t gFifoHead = 0;
uint32_t gFifoCount = 0;
volatile uint32_t gOutWanted = 0;
volatile int32_t gVolPending = -1;
volatile int32_t gMutePending = -1;

AudioInbox gInbox;
AudioLink gLink;
PianoAdspChannel *gChannel = nullptr;
volatile int gChannelUp = 0;
uint32_t gApmPort = 3u;
uint32_t gPrmPort = 7u;
uint32_t gDataPort = 0x10000000u;
uint32_t gToken = 1u;

MmioMap gSmmu;
MmioMap gDma;
Mi2sPin gMi2sPins[3];
bool gAmpsReady = false;
bool gSmmuReady = false;
bool gDmaReady = false;

inline uint32_t rd32(uintptr_t addr)
{
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

inline void wr32(uintptr_t addr, uint32_t v)
{
    __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(addr) : "memory");
}

inline void dsb()
{
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return uint32_t(ns / 1000000ull);
}

bool mapRegion(MmioMap &r, uint64_t pa, uint64_t bytes, IOOptionBits cache)
{
    if (r.va) {
        return true;
    }
    IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
    r.map = m ? m->map(kIOMapAnywhere | cache) : nullptr;
    OSSafeReleaseNULL(m);
    r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) : 0;
    return r.va != 0;
}

void onAdspState(void *, int up)
{
    __atomic_store_n(&gChannelUp, up ? 1 : 0, __ATOMIC_RELEASE);
}

void onAdspReceive(void *, const uint8_t *data, uint32_t length)
{
    audio_inbox_put(&gInbox, data, length);
}

const PianoAdspClient kAdspClient = {onAdspState, onAdspReceive};

// ---------------------------------------------------------------------------
// CoreAudio PianoPcmTransport callbacks
// ---------------------------------------------------------------------------
void pcmRunning(void *, int output, int)
{
    __atomic_store_n(&gOutWanted, output ? 1u : 0u, __ATOMIC_RELEASE);
    if (!output && gFifoLock) {
        IOLockLock(gFifoLock);
        gFifoHead = 0;
        gFifoCount = 0;
        IOLockUnlock(gFifoLock);
    }
}

uint32_t pcmPlay(void *, const int16_t *stereo, uint32_t frames)
{
    if (!gFifoLock || !gFifo || !stereo || !frames) {
        return frames;
    }
    IOLockLock(gFifoLock);
    uint32_t freeFrames = kFifoFrames - gFifoCount;
    if (frames > freeFrames) {
        // Drop oldest frames to stay low-latency rather than stalling CoreAudio.
        const uint32_t drop = frames - freeFrames;
        gFifoHead = (gFifoHead + drop) % kFifoFrames;
        gFifoCount -= drop;
    }
    uint32_t tail = (gFifoHead + gFifoCount) % kFifoFrames;
    uint32_t rem = frames;
    const int16_t *src = stereo;
    while (rem) {
        const uint32_t chunk = (kFifoFrames - tail < rem) ? (kFifoFrames - tail) : rem;
        memcpy(&gFifo[tail * 2u], src, chunk * 4u);
        src += chunk * 2u;
        tail = (tail + chunk) % kFifoFrames;
        gFifoCount += chunk;
        rem -= chunk;
    }
    IOLockUnlock(gFifoLock);
    return frames;
}

uint32_t pcmCapture(void *, int16_t *, uint32_t)
{
    return 0;
}

void pcmControl(void *, int volumePercent, int mute)
{
    if (volumePercent >= 0) {
        __atomic_store_n(&gVolPending, int32_t(volumePercent), __ATOMIC_RELEASE);
    }
    if (mute >= 0) {
        __atomic_store_n(&gMutePending, int32_t(mute), __ATOMIC_RELEASE);
    }
}

void applyPendingControls()
{
    const int32_t v = __atomic_exchange_n(&gVolPending, -1, __ATOMIC_ACQ_REL);
    const int32_t m = __atomic_exchange_n(&gMutePending, -1, __ATOMIC_ACQ_REL);
    if ((v >= 0 || m >= 0) && gAmpsReady) {
        tb322fc_aw88461_set_volume(v, m);
    }
}

uint32_t fifoPop(int16_t *dst, uint32_t frames)
{
    if (!gFifoLock || !gFifo) {
        return 0;
    }
    IOLockLock(gFifoLock);
    const uint32_t take = gFifoCount < frames ? gFifoCount : frames;
    uint32_t rem = take;
    int16_t *out = dst;
    while (rem) {
        const uint32_t chunk = (kFifoFrames - gFifoHead < rem) ? (kFifoFrames - gFifoHead) : rem;
        memcpy(out, &gFifo[gFifoHead * 2u], chunk * 4u);
        out += chunk * 2u;
        gFifoHead = (gFifoHead + chunk) % kFifoFrames;
        gFifoCount -= chunk;
        rem -= chunk;
    }
    IOLockUnlock(gFifoLock);
    return take;
}

const PianoPcmTransport kTransport = {
    "tb322fc-mi2s",
    nullptr,
    kPeriodFrames * 2u,
    0u,
    pcmRunning,
    pcmPlay,
    pcmCapture,
    pcmControl,
    nullptr,
};

// ---------------------------------------------------------------------------
// Hardware setup helpers (SMMU bypass, <4 GiB DMA slice, Secondary MI2S pins)
// ---------------------------------------------------------------------------
bool setupSmmuAndDma()
{
    if (!mapRegion(gSmmu, kSmmuBasePa, kSmmuBytes, kIOMapInhibitCache)) {
        IOLog("TB322FC Audio: apps SMMU map failed\n");
        return false;
    }
    auto smmuRd = [](uint32_t off) -> uint32_t { return rd32(gSmmu.va + off); };
    auto smmuWr = [](uint32_t off, uint32_t v) { wr32(gSmmu.va + off, v); dsb(); };

    bool stream0Ok = false;
    for (unsigned i = 0; i < 4u; ++i) {
        const pianoaudio::SmmuPlan p = pianoaudio::planSmmuStream(kSmmuStreams[i], kSmmuBytes, smmuRd);
        const uint32_t deadline = nowMs() + 100u;
        const char *err = pianoaudio::applySmmuStream(
            p, kSmmuStreams[i], smmuRd, smmuWr,
            [deadline]() { return int32_t(nowMs() - deadline) >= 0; });
        IOLog("TB322FC Audio: SMMU %#x -> %s\n", kSmmuStreams[i],
              err ? err : (p.keep ? "already bypass" : "bypass configured"));
        if (i == 0 && !err) {
            stream0Ok = true;
        }
    }
    gSmmuReady = stream0Ok;

    const uint64_t dmaPa = PIANO_DSP_MEMORY_AUDIO;
    if (dmaPa < uint64_t(gPhysBase) + gPhysSize && dmaPa + kDmaBytes > uint64_t(gPhysBase)) {
        IOLog("TB322FC Audio: DMA slice %#llx overlaps XNU RAM\n", (unsigned long long)dmaPa);
        return false;
    }
    if (!mapRegion(gDma, dmaPa, kDmaBytes, kIOMapWriteCombineCache)) {
        IOLog("TB322FC Audio: DMA slice %#llx map failed\n", (unsigned long long)dmaPa);
        return false;
    }
    bzero(reinterpret_cast<void *>(gDma.va), kDmaBytes);
    dsb();
    gDmaReady = true;
    return gSmmuReady && gDmaReady;
}

bool setMi2sPins(bool enable)
{
    for (unsigned i = 0; i < 3u; ++i) {
        if (!gMi2sPins[i].mmio.va) {
            if (!mapRegion(gMi2sPins[i].mmio, kTlmmBasePa + uint64_t(kMi2sPins[i]) * 0x1000ull,
                           0x1000u, kIOMapInhibitCache)) {
                return false;
            }
            gMi2sPins[i].origCtl = rd32(gMi2sPins[i].mmio.va);
            gMi2sPins[i].origIo = rd32(gMi2sPins[i].mmio.va + 4u);
        }
        if (enable) {
            // func=1 (i2s1), 8 mA (drive=3), no pull (0), OE=0
            uint32_t ctl = (gMi2sPins[i].origCtl & ~0x3ffu) | (1u << 2) | (3u << 6);
            wr32(gMi2sPins[i].mmio.va, ctl);
        } else {
            wr32(gMi2sPins[i].mmio.va + 4u, gMi2sPins[i].origIo & 2u);
            wr32(gMi2sPins[i].mmio.va, gMi2sPins[i].origCtl);
        }
    }
    dsb();
    return true;
}

// ---------------------------------------------------------------------------
// Synchronous GPR command exchange over adsp_apps GLINK channel
// ---------------------------------------------------------------------------
bool sendGprAndWait(const uint8_t *pkt, uint32_t len, uint32_t token,
                    int wantType, ArAnswer *outAns, uint32_t timeoutMs, const char *label)
{
    if (!pkt || !len || !gChannel) {
        return false;
    }
    if (piano_adsp_send(gChannel, pkt, len) != 0) {
        IOLog("TB322FC Audio: %s send failed\n", label);
        return false;
    }
    const uint32_t deadline = nowMs() + timeoutMs;
    uint8_t rx[AUDIO_INBOX_BYTES];
    while (int32_t(nowMs() - deadline) < 0) {
        uint32_t n = audio_inbox_get(&gInbox, rx, sizeof(rx));
        if (!n) {
            IOSleep(2);
            continue;
        }
        ArAnswer ans = {};
        const int kind = ar_parse(rx, n, &ans);
        if (kind == wantType && ans.token == token) {
            if (outAns) {
                *outAns = ans;
            }
            if ((kind == ArBasicResult || kind == ArPrmDone) && ans.status != 0) {
                IOLog("TB322FC Audio: %s refused status=%#x\n", label, ans.status);
                return false;
            }
            return true;
        }
    }
    IOLog("TB322FC Audio: %s timeout (tok=%u)\n", label, token);
    return false;
}

bool waitAdspReady()
{
    audio_inbox_init(&gInbox);
    // TB322FC SM8750 ADSP uses downstream static ports (APM=3, PRM=7 -> AudioPortsSun = 2, patch 0067);
    // allow probing other port sets if set 2 does not reply.
    audio_link_init_ports(&gLink, AudioPortsSun, (1u << AUDIO_PORT_SETS) - 1u, 10u, 15000u);
    gChannel = piano_adsp_channel("adsp_apps", AUDIO_INBOX_BYTES, 20u, 0, &kAdspClient, nullptr);
    if (!gChannel) {
        IOLog("TB322FC Audio: piano_adsp_channel(adsp_apps) refused\n");
        return false;
    }

    const uint32_t start = nowMs();
    uint8_t q[GPR_HEADER_BYTES];
    uint8_t in[AUDIO_INBOX_BYTES];
    PianoAdspHealth h = {};
    AdgObservation o = {};

    while (gLink.state != AlReady && gLink.state != AlGaveUp && gLink.state != AlOff) {
        const uint32_t now = nowMs();
        if (now - start > 90000u) {
            break;
        }
        bzero(&h, sizeof(h));
        piano_adsp_health(&h);
        o.contract_ok = (h.version == PIANO_ADSP_HEALTH_VERSION);
        o.dsp_up = (h.dsp_up != 0);
        o.fatal = (h.fatal != 0);
        o.fatal_reports = h.fatal_reports;
        o.link_generation = h.link_generation;
        o.charger_pd = h.charger_pd;
        o.charger_generation = h.charger_generation;
        o.quiet = h.quiet;
        o.crash = h.crash;
        o.channel_up = __atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE);

        for (uint32_t n; (n = audio_inbox_get(&gInbox, in, sizeof(in))) != 0;) {
            audio_link_receive(&gLink, in, n, now);
        }
        const uint32_t n = audio_link_tick(&gLink, &o, now, q);
        if (n && piano_adsp_send(gChannel, q, n) != 0) {
            audio_link_unsent(&gLink);
        }
        IOSleep(25);
    }

    if (gLink.state != AlReady) {
        IOLog("TB322FC Audio: ADSP link not ready (state=%d guard=%d reason=%s)\n",
              gLink.state, gLink.guard.state, adg_reason(gLink.guard.reason));
        return false;
    }

    const AudioPorts *ports = audio_ports(gLink.set);
    gApmPort = ports->apm;
    gPrmPort = ports->prm;
    gDataPort = ports->data;
    IOLog("TB322FC Audio: ADSP APM ready via ports set=%d (%s: APM=%u PRM=%u Data=%#x)\n",
          gLink.set, ports->name, gApmPort, gPrmPort, gDataPort);
    return true;
}

bool adspHealthy()
{
    PianoAdspHealth h = {};
    piano_adsp_health(&h);
    return h.version == PIANO_ADSP_HEALTH_VERSION && h.dsp_up && !h.fatal &&
           __atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE) != 0;
}

// ---------------------------------------------------------------------------
// Active playback session over Secondary MI2S RX + AW88461
// ---------------------------------------------------------------------------
void runPlaybackSession()
{
    const ArFormat kStereo16 = {48000u, 16u, 2u};
    uint8_t pkt[GPR_MAX_PACKET];
    uint32_t len = 0;
    uint32_t memHandle = 0;
    uint64_t dspBase = 0;
    bool clockOn = false;
    bool beOpened = false;
    bool feOpened = false;
    bool ampsOn = false;

    if (!setMi2sPins(true)) {
        IOLog("TB322FC Audio: MI2S pin mux failed\n");
        return;
    }

    // 1. Request Secondary MI2S bit clock: 1.536 MHz (48000 * 2 * 16).
    uint32_t tok = gToken++;
    len = ar_prm_clock(pkt, sizeof(pkt), gPrmPort, tok, AR_CLK_SEC_TDM_IBIT, TB322FC_AR_MI2S_BIT_CLOCK);
    if (!sendGprAndWait(pkt, len, tok, ArPrmDone, nullptr, 1000u, "PRM sec_mi2s_ibit")) {
        goto teardown;
    }
    clockOn = true;

    // 2. Open, configure, prepare, and START Speaker BE graph FIRST (patch 0068: live BCLK for AW88461 PLL).
    tok = gToken++;
    len = tb322fc_ar_open_i2s_speaker(pkt, sizeof(pkt), gApmPort, tok);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "BE open")) {
        goto teardown;
    }
    beOpened = true;

    tok = gToken++;
    len = ar_config_speaker_logger(pkt, sizeof(pkt), gApmPort, tok);
    (void)sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 500u, "BE log cfg");

    tok = gToken++;
    len = ar_config_speaker_mfc(pkt, sizeof(pkt), gApmPort, tok, &kStereo16);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "BE MFC cfg")) {
        goto teardown;
    }

    tok = gToken++;
    len = tb322fc_ar_config_i2s_speaker(pkt, sizeof(pkt), gApmPort, tok, &kStereo16);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "BE I2S cfg")) {
        goto teardown;
    }

    tok = gToken++;
    len = ar_graph_command(pkt, sizeof(pkt), gApmPort, tok, AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "BE prepare")) {
        goto teardown;
    }

    tok = gToken++;
    len = ar_graph_command(pkt, sizeof(pkt), gApmPort, tok, AR_OP_GRAPH_START, AR_SG_SPEAKER);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "BE start")) {
        goto teardown;
    }

    // 3. Power up AW88461 amps now that Secondary MI2S BCLK is live!
    if (gAmpsReady) {
        applyPendingControls();
        if (tb322fc_aw88461_start() == 0) {
            ampsOn = true;
        }
    }

    // 4. Open, configure, prepare, and START Playback FE stream graph.
    tok = gToken++;
    len = ar_open_playback_stream(pkt, sizeof(pkt), gApmPort, tok);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "FE open")) {
        goto teardown;
    }
    feOpened = true;

    tok = gToken++;
    len = ar_config_playback_logger(pkt, sizeof(pkt), gApmPort, tok);
    (void)sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 500u, "FE log cfg");

    tok = gToken++;
    len = ar_config_playback_stream(pkt, sizeof(pkt), gApmPort, tok, &kStereo16);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "FE stream cfg")) {
        goto teardown;
    }

    tok = gToken++;
    len = ar_config_playback_shmem(pkt, sizeof(pkt), gApmPort, tok, &kStereo16);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "FE shmem cfg")) {
        goto teardown;
    }

    tok = gToken++;
    len = ar_graph_command(pkt, sizeof(pkt), gApmPort, tok, AR_OP_GRAPH_PREPARE, AR_SG_PLAY);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "FE prepare")) {
        goto teardown;
    }

    // 5. Map DMA ring buffer for stream 0x1001.
    if (ar_dsp_address(PIANO_DSP_MEMORY_AUDIO, kSmmuStreams[0], &dspBase) != 0) {
        IOLog("TB322FC Audio: ar_dsp_address failed\n");
        goto teardown;
    }
    {
        ArAnswer mapAns = {};
        tok = gToken++;
        len = ar_map(pkt, sizeof(pkt), gApmPort, tok, dspBase, kDmaBytes);
        if (!sendGprAndWait(pkt, len, tok, ArMapped, &mapAns, 1000u, "MEM_MAP") || !mapAns.handle) {
            goto teardown;
        }
        memHandle = mapAns.handle;
    }

    tok = gToken++;
    len = ar_graph_command(pkt, sizeof(pkt), gApmPort, tok, AR_OP_GRAPH_START, AR_SG_PLAY);
    if (!sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 1000u, "FE start")) {
        goto teardown;
    }

    IOLog("TB322FC Audio: live playback started (handle=%#x amps=%d)\n", memHandle, ampsOn ? 1 : 0);

    // 6. Pump 10 ms stereo S16 periods while CoreAudio StartIO is active.
    {
        uint32_t inFlight = 0;
        uint32_t nextSlot = 0;
        uint32_t lastActivityMs = nowMs();
        uint8_t rx[AUDIO_INBOX_BYTES];

        while (__atomic_load_n(&gOutWanted, __ATOMIC_ACQUIRE) && adspHealthy()) {
            applyPendingControls();

            // Drain completed writes.
            uint32_t n;
            while ((n = audio_inbox_get(&gInbox, rx, sizeof(rx))) != 0) {
                ArAnswer ans = {};
                if (ar_parse(rx, n, &ans) == ArWriteDone) {
                    if (inFlight > 0) {
                        --inFlight;
                    }
                    lastActivityMs = nowMs();
                }
            }

            // Submit new periods up to kMaxInFlight.
            while (inFlight < kMaxInFlight) {
                const uint32_t slotOff = nextSlot * kPeriodBytes;
                int16_t *dst = reinterpret_cast<int16_t *>(gDma.va + slotOff);
                const uint32_t got = fifoPop(dst, kPeriodFrames);
                if (got < kPeriodFrames) {
                    bzero(dst + got * 2u, (kPeriodFrames - got) * 4u);
                }
                dsb();

                tok = gToken++;
                len = ar_write(pkt, sizeof(pkt), gDataPort, tok, dspBase + slotOff, memHandle, kPeriodBytes);
                if (piano_adsp_send(gChannel, pkt, len) != 0) {
                    break;
                }
                nextSlot = (nextSlot + 1u) % kDmaSlots;
                ++inFlight;
            }

            if (nowMs() - lastActivityMs > 2000u && inFlight >= kMaxInFlight) {
                IOLog("TB322FC Audio: ADSP write stall, restarting session\n");
                break;
            }
            IOSleep(2);
        }
    }

teardown:
    if (ampsOn) {
        tb322fc_aw88461_stop();
    }
    if (feOpened && adspHealthy()) {
        tok = gToken++;
        len = ar_graph_command(pkt, sizeof(pkt), gApmPort, tok, AR_OP_GRAPH_STOP, AR_SG_PLAY);
        (void)sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 500u, "FE stop");
        tok = gToken++;
        len = ar_graph_command(pkt, sizeof(pkt), gApmPort, tok, AR_OP_GRAPH_CLOSE, AR_SG_PLAY);
        (void)sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 500u, "FE close");
    }
    if (memHandle && adspHealthy()) {
        tok = gToken++;
        len = ar_unmap(pkt, sizeof(pkt), gApmPort, tok, memHandle);
        (void)sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 500u, "MEM_UNMAP");
    }
    if (beOpened && adspHealthy()) {
        tok = gToken++;
        len = ar_graph_command(pkt, sizeof(pkt), gApmPort, tok, AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
        (void)sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 500u, "BE stop");
        tok = gToken++;
        len = ar_graph_command(pkt, sizeof(pkt), gApmPort, tok, AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER);
        (void)sendGprAndWait(pkt, len, tok, ArBasicResult, nullptr, 500u, "BE close");
    }
    if (clockOn && adspHealthy()) {
        tok = gToken++;
        len = ar_prm_clock(pkt, sizeof(pkt), gPrmPort, tok, AR_CLK_SEC_TDM_IBIT, 0u);
        (void)sendGprAndWait(pkt, len, tok, ArPrmDone, nullptr, 500u, "PRM release");
    }
    (void)setMi2sPins(false);
    IOLog("TB322FC Audio: playback session ended cleanly\n");
}

void audioWorker(void *, wait_result_t)
{
    gFifoLock = IOLockAlloc();
    gFifo = static_cast<int16_t *>(IOMallocData(kFifoFrames * 2u * sizeof(int16_t)));
    if (!gFifoLock || !gFifo) {
        thread_terminate(current_thread());
        return;
    }

    // Wait briefly for IOResources and IOAudio2Family.
    IOSleep(2000);

    // 1. Register deferred PianoAudioDevice metaclasses & attach CoreAudio HAL "Speaker".
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle) {
        tb322fc_piano_audio_meta_init();
        const OSReturn postRc = OSMetaClass::postModLoad(handle);
        if (postRc == kOSReturnSuccess) {
            const int attached = piano_audio_devices_attach(&kTransport);
            IOLog("TB322FC Audio: CoreAudio HAL attach rc=%d stage=%d\n",
                  attached, piano_audio_devices_stage());
        } else {
            IOLog("TB322FC Audio: postModLoad failed %x\n", postRc);
        }
    }

    // 2. Initialize AW88461 speaker amplifiers and SMMU/DMA slice.
    gAmpsReady = (tb322fc_aw88461_init() == 0);
    IOLog("TB322FC Audio: AW88461 init %s\n", gAmpsReady ? "ok" : "failed");

    if (!setupSmmuAndDma()) {
        IOLog("TB322FC Audio: SMMU/DMA setup failed (HAL stays active in null mode)\n");
        thread_terminate(current_thread());
        return;
    }

    // 3. Connect to ADSP adsp_apps GLINK channel and wait for APM readiness.
    if (!waitAdspReady()) {
        IOLog("TB322FC Audio: ADSP not ready (HAL stays active in null mode)\n");
        thread_terminate(current_thread());
        return;
    }

    // 4. Main service loop: start/stop Secondary MI2S + AW88461 whenever CoreAudio runs StartIO.
    for (;;) {
        applyPendingControls();
        if (__atomic_load_n(&gOutWanted, __ATOMIC_ACQUIRE) && adspHealthy()) {
            runPlaybackSession();
            // Brief cooldown before retrying if StartIO is still asserted after an error.
            IOSleep(100);
        } else {
            IOSleep(20);
        }
    }
}

}  // namespace

extern "C" void tb322fc_audio_start(void)
{
    uint32_t level = 2u;
    if (!PE_parse_boot_argn("tb322fc-audio", &level, sizeof(level))) {
        level = 2u;
    }
    if (!level) {
        return;
    }
    if (__atomic_exchange_n(&gAudioStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(audioWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC Audio: worker launched (tb322fc-audio=%u)\n", level);
    } else {
        printf("TB322FC Audio: worker launch failed\n");
    }
}
