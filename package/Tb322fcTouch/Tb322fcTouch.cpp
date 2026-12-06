// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (Lenovo Legion Tab Y700 Gen 4, SM8750P) Novatek NT36536 SPI touchscreen driver.
//
// Hardware facts (verified against elden.dts, sm8750.dtsi, gcc-sm8750.c, novatek-nvt36xxx-spi.c):
//   - Bus: QUP1 SE4 (spi4) at 0x00a90000 (0x4000 B), QUP1 wrapper at 0x00ac0000 (0x2000 B)
//   - GCC: vote 0x52008 bits (0xf << 18) | (1 << 26) under sm8750_gcc_vote_owner;
//          wrapper CBCRs 0x23140, 0x23144, 0x23148, 0x2315c; SE4 CBCR 0x183cc; SE4 RCG 0x183dc
//   - TLMM: gpio48 MISO, gpio49 MOSI, gpio50 CLK (pull-down), gpio51 CS (pull-up) -> func 1, 6 mA;
//           gpio162 IRQ (input, pull-up, active-low)
//   - Panel coordinates: X in 0..19040 -> 0..1903, Y in 0..30400 -> 0..3039
//   - Publishes an absolute pointer + wheel + AC Pan runtime-adopted IOHIDDevice (VID 0x1af4 PID 0x5054)
//     via libTb322fcInput.a (Tb322fcHidDevice) with PianoTouch's gesture state machine.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "GeniSpi.h"
extern volatile uint32_t sm8750_gcc_vote_owner;
}

#include "Tb322fcAddonFw.h"
#include "Tb322fcHidDevice.h"
#include "TouchHid.h"
#include "TouchGesture.h"

namespace {

constexpr uint64_t kGccBasePa = 0x00100000ull;
constexpr uint64_t kGccBytes = 0x60000ull;
constexpr uint64_t kSe4BasePa = 0x00a90000ull;
constexpr uint64_t kSe4Bytes = 0x4000ull;
constexpr uint64_t kQup1BasePa = 0x00ac0000ull;
constexpr uint64_t kQup1Bytes = 0x2000ull;
constexpr uint64_t kTlmmBasePa = 0x0f100000ull;

constexpr uint32_t kGccVoteOff = 0x52008u;
constexpr uint32_t kGccVoteBits = (0xfu << 18) | (1u << 26);
constexpr uint32_t kGccVoteTag = 0x54434832u;  // "TCH2"
constexpr uint32_t kBranchCbcrs[5] = {0x23140u, 0x23144u, 0x23148u, 0x2315cu, 0x183ccu};
constexpr uint32_t kSe4RcgOff = 0x183dcu;

constexpr uint32_t kPinMiso = 48u;
constexpr uint32_t kPinMosi = 49u;
constexpr uint32_t kPinClk = 50u;
constexpr uint32_t kPinCs = 51u;
constexpr uint32_t kPinIrq = 162u;

// NT36536 registers & constants
constexpr uint32_t kNvtPointDataLen = 108u;
constexpr uint32_t kNvtChecksumLen = 65u;
constexpr uint32_t kNvtMaxTouches = 10u;
constexpr uint32_t kNvtTouchRecLen = 6u;
constexpr uint32_t kNvtFwChunkLen = 4096u;
constexpr uint32_t kNvtMaxPartitions = 32u;
constexpr uint16_t kNvtExpectedPid = 0x6097u;

constexpr uint32_t kNvtEventBuf = 0x130900u;
constexpr uint8_t kNvtEventResetComplete = 0x60u;
constexpr uint8_t kNvtEventFwInfo = 0x78u;
constexpr uint8_t kNvtEventHostCmd = 0x50u;
constexpr uint8_t kNvtResetInit = 0xa0u;
constexpr uint8_t kNvtResetMax = 0xafu;

constexpr uint32_t kNvtEngRst = 0x7fff80u;
constexpr uint32_t kNvtChipVerTrim = 0x1fb104u;
constexpr uint32_t kNvtSwRstN8 = 0x1fb43eu;
constexpr uint32_t kNvtBootRdy = 0x1fb50du;
constexpr uint32_t kNvtTxAutoCopyEn = 0x1fc825u;
constexpr uint32_t kNvtEnbCasc = 0x1fb12cu;
constexpr uint32_t kNvtIlmDes = 0x1fcc30u;
constexpr uint32_t kNvtIlmLen = 0x1fcc34u;
constexpr uint32_t kNvtGIlmCrc = 0x1fcc38u;
constexpr uint32_t kNvtDlmDes = 0x1fcc40u;
constexpr uint32_t kNvtDlmLen = 0x1fcc44u;
constexpr uint32_t kNvtGDlmCrc = 0x1fcc48u;

constexpr int32_t kRawMaxX = 19040;
constexpr int32_t kRawMaxY = 30400;
constexpr int32_t kPanelW = 1904;
constexpr int32_t kPanelH = 3040;

struct NvtPartition {
    uint32_t binAddr;
    uint32_t sramAddr;
    uint32_t size;
    uint32_t crc;
};

struct MmioMap {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0;
};

uint32_t gTouchStarted = 0;
uint32_t gTouchMode = 2;

MmioMap gGcc, gSe4, gQup1;
MmioMap gPinMap[5];  // MISO, MOSI, CLK, CS, IRQ
geni_spi gSpi = {};
uint8_t *gFwBuf = nullptr;
uint8_t gTxSmall[kNvtPointDataLen + 4];
uint8_t gRxSmall[kNvtPointDataLen + 4];
uint8_t gPointData[kNvtPointDataLen + 1];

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

uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

void delayUs(unsigned us)
{
    if (us >= 2000u) {
        IOSleep(us / 1000u);
        us %= 1000u;
    }
    if (us) {
        uint64_t interval = 0;
        nanoseconds_to_absolutetime(uint64_t(us) * 1000ull, &interval);
        const uint64_t start = mach_absolute_time();
        while (mach_absolute_time() - start < interval) {
            __asm__ volatile("yield");
        }
    }
}

bool mapMmio(MmioMap &m, uint64_t pa, uint64_t bytes)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, bytes);
    m.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    m.va = m.map ? uintptr_t(m.map->getVirtualAddress()) : 0;
    return m.va != 0;
}

uint32_t geniRd(void *ctx, uint32_t reg)
{
    return rd32(uintptr_t(ctx) + reg);
}

void geniWr(void *ctx, uint32_t reg, uint32_t val)
{
    wr32(uintptr_t(ctx) + reg, val);
    dsb();
}

void geniDelay(void *, unsigned us)
{
    delayUs(us);
}

bool gccVoteLock()
{
    for (unsigned i = 0; i < 5000u; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccVoteTag,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return true;
        }
        delayUs(10);
    }
    return false;
}

void gccVoteUnlock()
{
    __atomic_store_n(&sm8750_gcc_vote_owner, 0u, __ATOMIC_RELEASE);
}

uint32_t decodeRcgRate(uint32_t cfg, uint32_t m, uint32_t notNMinusM)
{
    static const uint32_t kParents[8] = {19200000u, 600000000u, 500000000u, 0u, 0u, 0u, 300000000u, 0u};
    uint64_t hz = kParents[(cfg >> 8) & 7u];
    if (!hz) {
        return 0;
    }
    const uint32_t div = cfg & 0x1fu;
    const uint32_t mode = (cfg >> 12) & 3u;
    if (div) {
        hz = (hz * 2ull) / (div + 1u);
    }
    if (mode) {
        const uint32_t mm = m & 0xffffu;
        const uint32_t n = ((~notNMinusM) & 0xffffu) + mm;
        if (!mm || !n || mm > n) {
            return 0;
        }
        hz = (hz * mm) / n;
    }
    return uint32_t(hz);
}

uint32_t readSe4ClockHz()
{
    const uint32_t dfs = rd32(gGcc.va + kSe4RcgOff + 0x14u);
    const bool dfsOn = (dfs & 1u) != 0;
    const uint32_t cfg = rd32(gGcc.va + kSe4RcgOff + (dfsOn ? 0x1cu : 0x4u));
    const uint32_t m = rd32(gGcc.va + kSe4RcgOff + (dfsOn ? 0x5cu : 0x8u));
    const uint32_t n = rd32(gGcc.va + kSe4RcgOff + (dfsOn ? 0x9cu : 0xcu));
    const uint32_t hz = decodeRcgRate(cfg, m, n);
    IOLog("TB322FC Touch: SE4 RCG dfs=%#x cfg=%#x m=%#x n=%#x -> %u Hz\n", dfs, cfg, m, n, hz);
    return hz ? hz : 19200000u;
}

uint32_t tlmmCtl(int pull, uint32_t func, uint32_t driveMa, bool output)
{
    const uint32_t pullBits = pull < 0 ? 1u : (pull > 0 ? 3u : 0u);
    const uint32_t drive = (driveMa >= 2u && driveMa <= 16u) ? ((driveMa / 2u) - 1u) : 0u;
    return pullBits | ((func & 0xfu) << 2) | ((drive & 7u) << 6) | (output ? (1u << 9) : 0u);
}

bool setupBus()
{
    if (!mapMmio(gGcc, kGccBasePa, kGccBytes) ||
        !mapMmio(gSe4, kSe4BasePa, kSe4Bytes) ||
        !mapMmio(gQup1, kQup1BasePa, kQup1Bytes)) {
        IOLog("TB322FC Touch: MMIO map failed\n");
        return false;
    }

    const uint32_t pins[5] = {kPinMiso, kPinMosi, kPinClk, kPinCs, kPinIrq};
    for (unsigned i = 0; i < 5u; ++i) {
        if (!mapMmio(gPinMap[i], kTlmmBasePa + uint64_t(pins[i]) * 0x1000ull, 0x1000u)) {
            IOLog("TB322FC Touch: TLMM pin %u map failed\n", pins[i]);
            return false;
        }
    }

    // Enable QUP1 wrapper + SE4 GCC branch clocks under shared vote lock.
    if (!gccVoteLock()) {
        IOLog("TB322FC Touch: GCC vote lock busy\n");
        return false;
    }
    const uint32_t vBefore = rd32(gGcc.va + kGccVoteOff);
    wr32(gGcc.va + kGccVoteOff, vBefore | kGccVoteBits);
    dsb();
    gccVoteUnlock();

    bool clocksOk = false;
    for (unsigned tries = 0; tries < 200u; ++tries) {
        clocksOk = true;
        for (unsigned i = 0; i < 5u; ++i) {
            const uint32_t cbcr = rd32(gGcc.va + kBranchCbcrs[i]);
            if (!(cbcr & 2u) && (cbcr & (1u << 31))) {
                clocksOk = false;
            }
        }
        if (clocksOk) {
            break;
        }
        delayUs(20);
    }
    if (!clocksOk) {
        IOLog("TB322FC Touch: QUP1/SE4 clocks failed to start (vote=%#x->%#x cbcr4=%#x)\n",
              vBefore, rd32(gGcc.va + kGccVoteOff), rd32(gGcc.va + kBranchCbcrs[4]));
        return false;
    }

    // Mux SPI4 pins (gpio48..51 -> func 1, 6 mA) and IRQ pin (gpio162 -> input pull-up).
    wr32(gPinMap[0].va, tlmmCtl(0, 1, 6, false));   // MISO
    wr32(gPinMap[1].va, tlmmCtl(0, 1, 6, false));   // MOSI
    wr32(gPinMap[2].va, tlmmCtl(-1, 1, 6, false));  // CLK
    wr32(gPinMap[3].va, tlmmCtl(1, 1, 6, false));   // CS
    wr32(gPinMap[4].va, tlmmCtl(1, 0, 2, false));   // IRQ input pull-up
    dsb();

    bzero(&gSpi, sizeof(gSpi));
    gSpi.se.ctx = reinterpret_cast<void *>(gSe4.va);
    gSpi.se.rd = geniRd;
    gSpi.se.wr = geniWr;
    gSpi.se.delay_us = geniDelay;
    gSpi.wrapper.ctx = reinterpret_cast<void *>(gQup1.va);
    gSpi.wrapper.rd = geniRd;
    gSpi.wrapper.wr = geniWr;
    gSpi.wrapper.delay_us = geniDelay;
    gSpi.allow_fifo_disabled = 1;
    gSpi.poll_only = 1;
    gSpi.poll_limit = 500000u;

    int rc = geni_spi_init(&gSpi);
    if (rc) {
        IOLog("TB322FC Touch: geni_spi_init failed rc=%d proto=%u fifo_dis=%d depth=%u width=%u\n",
              rc, gSpi.info.protocol, gSpi.info.fifo_disabled,
              gSpi.info.tx_fifo_depth, gSpi.info.fifo_width_bits);
        return false;
    }

    const uint32_t seHz = readSe4ClockHz();
    rc = geni_spi_setup(&gSpi, 0u, 0u);
    if (!rc) {
        const uint32_t targetHz = seHz >= 8000000u ? 8000000u : seHz;
        rc = geni_spi_set_clock(&gSpi, targetHz, seHz, 0u);
    }
    if (rc) {
        IOLog("TB322FC Touch: geni_spi_setup/clock failed rc=%d\n", rc);
        return false;
    }

    IOLog("TB322FC Touch: QUP1 SE4 ready (fw=%#x qup=%#x depth=%u seHz=%u speed=%u)\n",
          gSpi.info.fw_revision, gSpi.info.qup_hw_version,
          gSpi.info.tx_fifo_depth, seHz, gSpi.cur_speed_hz);
    return true;
}

// ---------------------------------------------------------------------------
// NT36536 SPI framing & firmware upload (exact protocol from novatek-nvt36xxx-spi.c)
// ---------------------------------------------------------------------------
inline uint32_t getLe32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

int nvtSpiRead(uint8_t *buf, size_t len)
{
    if (len < 2 || len > kNvtPointDataLen + 1) {
        return -1;
    }
    bzero(gTxSmall, len + 1);
    bzero(gRxSmall, len + 1);
    memcpy(gTxSmall, buf, len);
    gTxSmall[0] &= 0x7fu;
    const int rc = geni_spi_transfer(&gSpi, gTxSmall, gRxSmall, len + 1, 0);
    if (rc) {
        return rc;
    }
    memcpy(buf + 1, gRxSmall + 2, len - 1);
    return 0;
}

int nvtSpiWrite(const uint8_t *buf, size_t len)
{
    if (!len || len > kNvtFwChunkLen + 1) {
        return -1;
    }
    memcpy(gFwBuf, buf, len);
    gFwBuf[0] |= 0x80u;
    return geni_spi_transfer(&gSpi, gFwBuf, nullptr, len, 0);
}

int nvtSpiWriteChunk(uint8_t addr, const uint8_t *data, size_t len)
{
    if (!len || len > kNvtFwChunkLen) {
        return -1;
    }
    gFwBuf[0] = uint8_t((addr & 0x7fu) | 0x80u);
    memcpy(gFwBuf + 1, data, len);
    return geni_spi_transfer(&gSpi, gFwBuf, nullptr, len + 1, 0);
}

int nvtSetPage(uint32_t addr)
{
    const uint8_t buf[3] = {
        0xffu,
        uint8_t((addr >> 15) & 0xffu),
        uint8_t((addr >> 7) & 0xffu),
    };
    return nvtSpiWrite(buf, sizeof(buf));
}

int nvtWriteAddr(uint32_t addr, uint8_t value)
{
    const uint8_t buf[2] = {uint8_t(addr & 0x7fu), value};
    int rc = nvtSetPage(addr);
    return rc ? rc : nvtSpiWrite(buf, sizeof(buf));
}

int nvtReadAddr(uint32_t addr, uint8_t *value)
{
    uint8_t buf[2] = {uint8_t(addr & 0x7fu), 0};
    int rc = nvtSetPage(addr);
    if (rc) {
        return rc;
    }
    rc = nvtSpiRead(buf, sizeof(buf));
    if (!rc) {
        *value = buf[1];
    }
    return rc;
}

int nvtWriteLe24(uint32_t addr, uint32_t value)
{
    const uint8_t buf[4] = {
        uint8_t(addr & 0x7fu),
        uint8_t(value & 0xffu),
        uint8_t((value >> 8) & 0xffu),
        uint8_t((value >> 16) & 0xffu),
    };
    int rc = nvtSetPage(addr);
    return rc ? rc : nvtSpiWrite(buf, sizeof(buf));
}

int nvtWriteLe32(uint32_t addr, uint32_t value)
{
    const uint8_t buf[5] = {
        uint8_t(addr & 0x7fu),
        uint8_t(value & 0xffu),
        uint8_t((value >> 8) & 0xffu),
        uint8_t((value >> 16) & 0xffu),
        uint8_t((value >> 24) & 0xffu),
    };
    int rc = nvtSetPage(addr);
    return rc ? rc : nvtSpiWrite(buf, sizeof(buf));
}

int nvtBootloaderReset()
{
    int rc = nvtWriteAddr(kNvtSwRstN8, 0x69u);
    if (!rc) {
        IOSleep(6);
    }
    return rc;
}

int nvtCheckFwInfo(uint16_t *outPid)
{
    uint8_t buf[39] = {kNvtEventFwInfo};
    int rc = nvtSetPage(kNvtEventBuf | kNvtEventFwInfo);
    if (rc) {
        return rc;
    }
    rc = nvtSpiRead(buf, sizeof(buf));
    if (rc) {
        return rc;
    }
    if (uint8_t(buf[1] + buf[2]) != 0xffu) {
        return -2;
    }
    const uint16_t pid = uint16_t((uint16_t(buf[36]) << 8) | buf[35]);
    if (outPid) {
        *outPid = pid;
    }
    IOLog("TB322FC Touch: NT36536 fw %02x.%02x proto %02x PID %04x\n",
          buf[1], buf[14], buf[13], pid);
    return pid == kNvtExpectedPid ? 0 : -3;
}

bool nvtAlreadyRunning()
{
    uint8_t buf[6] = {kNvtEventResetComplete, 0, 0, 0, 0, 0};
    if (nvtSetPage(kNvtEventBuf)) {
        return false;
    }
    if (nvtSpiRead(buf, sizeof(buf))) {
        return false;
    }
    if (buf[1] < kNvtResetInit || buf[1] > kNvtResetMax) {
        return false;
    }
    uint16_t pid = 0;
    return nvtCheckFwInfo(&pid) == 0;
}

bool nvtAddPartition(const uint8_t *, uint32_t fwSize, NvtPartition *parts, unsigned *numParts,
                     uint32_t binAddr, uint32_t sramAddr, uint32_t size, uint32_t crc)
{
    if (!size) {
        return true;
    }
    if (*numParts >= kNvtMaxPartitions) {
        return false;
    }
    if (binAddr >= fwSize || size >= fwSize - binAddr) {
        return false;
    }
    if (sramAddr > 0x7fffffu || size > 0x7fffffu - sramAddr) {
        return false;
    }
    NvtPartition &p = parts[(*numParts)++];
    p.binAddr = binAddr;
    p.sramAddr = sramAddr;
    p.size = size;
    p.crc = crc;
    return true;
}

bool nvtParseFirmware(const uint8_t *data, uint32_t fwSize,
                      NvtPartition *parts, unsigned *numParts, bool *cascade)
{
    if (fwSize < 4096u || memcmp(data + fwSize - 3u, "NVT", 3u) != 0) {
        return false;
    }
    if (uint8_t(data[fwSize - 4096u] + data[fwSize - 4095u]) != 0xffu) {
        return false;
    }
    const uint32_t headerEnd = getLe32(data);
    if (headerEnd < 0x30u || headerEnd > fwSize || (headerEnd % 16u) != 0) {
        return false;
    }
    if (data[0x28] & (1u << 4)) {
        return false;
    }
    *cascade = (data[0x20] & (1u << 1)) != 0;
    if (*cascade && (data[0x29] & 1u)) {
        return false;
    }
    *numParts = 0;

    uint32_t limit = headerEnd;
    for (uint32_t pos = 0x30u; pos <= headerEnd - 0x10u; pos += 0x10u) {
        if (getLe32(data + pos + 4u) && !getLe32(data + pos + 8u)) {
            limit = pos + 0x10u;
            break;
        }
    }
    if (*cascade && limit > headerEnd / 2u) {
        return false;
    }

    for (unsigned i = 0; i < 2u; ++i) {
        const uint32_t pos = i * 12u;
        const uint32_t binAddr = getLe32(data + pos);
        const uint32_t sramAddr = getLe32(data + pos + 4u);
        const uint32_t size = getLe32(data + pos + 8u);
        const uint32_t crc = getLe32(data + 0x18u + i * 4u);
        if (!size || !nvtAddPartition(data, fwSize, parts, numParts, binAddr, sramAddr, size, crc)) {
            return false;
        }
    }

    for (uint32_t pos = 0x30u; pos <= limit - 0x10u; pos += 0x10u) {
        const uint32_t sramAddr = getLe32(data + pos);
        const uint32_t size = getLe32(data + pos + 4u);
        const uint32_t binAddr = getLe32(data + pos + 8u);
        const uint32_t crc = getLe32(data + pos + 12u);
        if (!nvtAddPartition(data, fwSize, parts, numParts, binAddr, sramAddr, size, crc)) {
            return false;
        }
    }

    if (*cascade) {
        const uint32_t pos = 2u * limit - 0x10u;
        const uint32_t sramAddr = getLe32(data + pos);
        const uint32_t size = getLe32(data + pos + 4u);
        const uint32_t binAddr = getLe32(data + pos + 8u);
        const uint32_t crc = getLe32(data + pos + 12u);
        if (!size || binAddr != limit ||
            !nvtAddPartition(data, fwSize, parts, numParts, binAddr, sramAddr, size, crc)) {
            return false;
        }
    }
    return *numParts >= 2u;
}

bool nvtUploadFirmware(const uint8_t *fwData, uint32_t fwLen)
{
    NvtPartition parts[kNvtMaxPartitions];
    unsigned numParts = 0;
    bool cascade = false;
    if (!nvtParseFirmware(fwData, fwLen, parts, &numParts, &cascade)) {
        IOLog("TB322FC Touch: firmware header parse failed (len=%u)\n", fwLen);
        return false;
    }

    // Identify silicon: engineering reset -> bootloader reset -> trim ID.
    if (nvtWriteAddr(kNvtEngRst, 0x5au)) {
        IOLog("TB322FC Touch: ENG_RST failed\n");
        return false;
    }
    IOSleep(12);
    if (nvtBootloaderReset()) {
        IOLog("TB322FC Touch: bootloader reset failed\n");
        return false;
    }

    uint8_t trim[7] = {uint8_t(kNvtChipVerTrim & 0x7fu), 0, 0, 0, 0, 0, 0};
    if (nvtSetPage(kNvtChipVerTrim) || nvtSpiWrite(trim, sizeof(trim))) {
        IOLog("TB322FC Touch: trim write failed\n");
        return false;
    }
    trim[0] = uint8_t(kNvtChipVerTrim & 0x7fu);
    if (nvtSpiRead(trim, sizeof(trim))) {
        IOLog("TB322FC Touch: trim read failed\n");
        return false;
    }
    IOLog("TB322FC Touch: trim ID %02x %02x %02x %02x %02x %02x\n",
          trim[1], trim[2], trim[3], trim[4], trim[5], trim[6]);
    if (trim[1] != 0x15u || trim[4] != 0x23u || trim[5] != 0x65u || trim[6] != 0x03u) {
        IOLog("TB322FC Touch: unexpected NT36536 trim ID\n");
        return false;
    }

    uint8_t cascReg = 0;
    (void)nvtReadAddr(kNvtEnbCasc, &cascReg);
    IOLog("TB322FC Touch: downloading %u partitions (cascade=%u strap=%02x)\n",
          numParts, cascade ? 1u : 0u, cascReg);

    // Second bootloader reset before SRAM download.
    if (nvtBootloaderReset()) {
        return false;
    }

    // Program ILM & DLM CRC banks.
    if (nvtWriteLe24(kNvtIlmDes, parts[0].sramAddr) ||
        nvtWriteLe24(kNvtIlmLen, parts[0].size) ||
        nvtWriteLe32(kNvtGIlmCrc, parts[0].crc) ||
        nvtWriteLe24(kNvtDlmDes, parts[1].sramAddr) ||
        nvtWriteLe24(kNvtDlmLen, parts[1].size) ||
        nvtWriteLe32(kNvtGDlmCrc, parts[1].crc)) {
        IOLog("TB322FC Touch: CRC bank setup failed\n");
        return false;
    }

    if (cascade && nvtWriteAddr(kNvtTxAutoCopyEn, 0x56u)) {
        IOLog("TB322FC Touch: TX_AUTO_COPY_EN failed\n");
        return false;
    }

    for (unsigned i = 0; i < numParts; ++i) {
        size_t rem = parts[i].size + 1u;
        uint32_t binAddr = parts[i].binAddr;
        uint32_t sramAddr = parts[i].sramAddr;
        while (rem) {
            const size_t chunk = rem > kNvtFwChunkLen ? kNvtFwChunkLen : rem;
            if (nvtSetPage(sramAddr) ||
                nvtSpiWriteChunk(uint8_t(sramAddr & 0x7fu), fwData + binAddr, chunk)) {
                IOLog("TB322FC Touch: partition %u write failed at sram=%#x\n", i, sramAddr);
                return false;
            }
            sramAddr += uint32_t(chunk);
            binAddr += uint32_t(chunk);
            rem -= chunk;
        }
    }

    if (cascade) {
        uint8_t val = 0xffu;
        bool dmaOk = false;
        for (unsigned tries = 0; tries < 200u; ++tries) {
            if (!nvtReadAddr(kNvtTxAutoCopyEn, &val) && val == 0u) {
                dmaOk = true;
                break;
            }
            IOSleep(2);
        }
        if (!dmaOk) {
            IOLog("TB322FC Touch: cascade auto-copy timeout (val=%02x)\n", val);
            return false;
        }
    }

    const uint8_t resetStatus[7] = {kNvtEventResetComplete, 0, 0, 0, 0, 0, 0};
    const uint8_t crcCmd[3] = {kNvtEventHostCmd, 0xaeu, 0};
    if (nvtSetPage(kNvtEventBuf) ||
        nvtSpiWrite(resetStatus, sizeof(resetStatus)) ||
        nvtSpiWrite(crcCmd, sizeof(crcCmd)) ||
        nvtWriteAddr(kNvtBootRdy, 1u)) {
        IOLog("TB322FC Touch: boot-ready sequence failed\n");
        return false;
    }

    // Wait for firmware reset-complete state [0xa0..0xaf].
    if (nvtSetPage(kNvtEventBuf)) {
        return false;
    }
    bool ready = false;
    uint8_t rbuf[6] = {};
    for (unsigned tries = 0; tries < 100u; ++tries) {
        IOSleep(10);
        bzero(rbuf, sizeof(rbuf));
        rbuf[0] = kNvtEventResetComplete;
        if (!nvtSpiRead(rbuf, sizeof(rbuf)) &&
            rbuf[1] >= kNvtResetInit && rbuf[1] <= kNvtResetMax) {
            ready = true;
            break;
        }
    }
    if (!ready) {
        IOLog("TB322FC Touch: reset-state timeout (%02x %02x %02x)\n", rbuf[1], rbuf[2], rbuf[3]);
        return false;
    }

    uint16_t pid = 0;
    if (nvtCheckFwInfo(&pid) != 0) {
        IOLog("TB322FC Touch: fw info verification failed (pid=%04x)\n", pid);
        return false;
    }
    return true;
}

bool validChecksum(const uint8_t *data)
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < kNvtChecksumLen - 1u; ++i) {
        sum = uint8_t(sum + data[i + 1u]);
    }
    return uint8_t(uint8_t(~sum) + 1u) == data[kNvtChecksumLen];
}

void touchWorker(void *, wait_result_t)
{
    // Wait briefly for display & HID stack to come up cleanly.
    IOSleep(1500);

    IOService *platform = IOService::getPlatform();
    for (unsigned tries = 0; !platform && tries < 50u; ++tries) {
        IOSleep(100);
        platform = IOService::getPlatform();
    }
    if (!platform) {
        IOLog("TB322FC Touch: IOPlatformExpert unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    gFwBuf = reinterpret_cast<uint8_t *>(IOMallocData(kNvtFwChunkLen + 4u));
    if (!gFwBuf) {
        IOLog("TB322FC Touch: failed to allocate SPI transfer buffer\n");
        thread_terminate(current_thread());
        return;
    }

    if (!setupBus()) {
        thread_terminate(current_thread());
        return;
    }

    bool fwReady = nvtAlreadyRunning();
    if (fwReady) {
        IOLog("TB322FC Touch: NT36536 firmware already running\n");
    } else {
        static const uint8_t kTouchFwSha[32] = {
            0x41,0x32,0x16,0xd0,0xe8,0x73,0x80,0x78,0x41,0x4f,0xa6,0x81,0x26,0x24,0x39,0xab,
            0x6d,0x1c,0x18,0x1f,0x02,0x97,0x42,0x15,0xe0,0x39,0x4f,0x10,0x2f,0xcc,0x08,0xdc,
        };
        uint8_t *fwData = nullptr;
        uint32_t fwLen = 0;
        if (tb322fc_addon_fw_load("firmware/novatek_ts_csot_3k_fw.bin", 253952u, kTouchFwSha,
                                  &fwData, &fwLen) == 0 && fwData) {
            for (unsigned attempt = 1; attempt <= 3u && !fwReady; ++attempt) {
                IOLog("TB322FC Touch: firmware upload attempt %u/3\n", attempt);
                fwReady = nvtUploadFirmware(fwData, fwLen);
                if (!fwReady) {
                    IOSleep(250);
                }
            }
            IOFreeData(fwData, fwLen);
        } else {
            IOLog("TB322FC Touch: failed to load firmware from GpuAddon\n");
        }
    }
    if (!fwReady) {
        IOLog("TB322FC Touch: NT36536 firmware upload failed after 3 attempts\n");
        thread_terminate(current_thread());
        return;
    }

    // Leave page pointed at EVENT_BUF for fast IRQ packet reads.
    (void)nvtSetPage(kNvtEventBuf);

    // Register runtime-adopted IOHIDDevice (absolute pointer + wheel + AC Pan).
    if (!tb322fc_hid_ensure_ready()) {
        IOLog("TB322FC Touch: IOHIDDevice adoption unavailable\n");
        thread_terminate(current_thread());
        return;
    }
    (void)tb322fc_hid_register_event_driver_match(pianotouch::kVendorId, pianotouch::kProductId, false);

    static constexpr pianotouch::TouchDescriptor kDesc = pianotouch::kTouchDescriptorDefault;
    Tb322fcHidConfig cfg = {};
    cfg.transport = "SPI";
    cfg.manufacturer = "Novatek";
    cfg.product = "TB322FC Touchscreen";
    cfg.vendorId = pianotouch::kVendorId;
    cfg.productId = pianotouch::kProductId;
    cfg.locationId = 0x54434830u;
    cfg.primaryUsagePage = 0x01u;  // Generic Desktop
    cfg.primaryUsage = 0x02u;      // Mouse / Pointer
    cfg.reportDescriptor = kDesc.bytes;
    cfg.reportDescriptorLen = kDesc.length;
    cfg.digitizer = false;

    IOService *hidDev = tb322fc_hid_create_device(platform, &cfg);
    if (!hidDev) {
        IOLog("TB322FC Touch: failed to publish IOHIDDevice\n");
        thread_terminate(current_thread());
        return;
    }

    IOBufferMemoryDescriptor *reportDesc = IOBufferMemoryDescriptor::withCapacity(
        pianotouch::kPointerBytes, kIODirectionOut, false);
    if (!reportDesc) {
        IOLog("TB322FC Touch: failed to allocate HID report buffer\n");
        thread_terminate(current_thread());
        return;
    }
    reportDesc->setLength(pianotouch::kPointerBytes);
    uint8_t *reportBytes = static_cast<uint8_t *>(reportDesc->getBytesNoCopy());

    pianotouch::Gesture gesture;
    pianotouch::GestureConfig gcfg;
    gcfg.gestures = (gTouchMode >= 2u);
    gcfg.slopPx = 48;
    gcfg.scrollPx = 4;
    pianotouch::gestureReset(gesture, gcfg);

    uint32_t slotFrames[kNvtMaxTouches] = {};
    bool hadContacts = false;
    uint64_t lastPacketMs = 0;
    uint64_t totalPackets = 0;
    uint64_t totalReports = 0;

    IOLog("TB322FC Touch: polling active (mode=%u, %dx%d)\n", gTouchMode, kPanelW, kPanelH);

    for (;;) {
        const bool irqLow = (rd32(gPinMap[4].va + 4u) & 1u) == 0;
        const uint64_t now = nowMs();

        if (irqLow) {
            bzero(gPointData, sizeof(gPointData));
            gPointData[0] = 0;
            if (nvtSpiRead(gPointData, sizeof(gPointData)) == 0 && validChecksum(gPointData)) {
                ++totalPackets;
                lastPacketMs = now;

                bool seenSlot[kNvtMaxTouches] = {};
                pianotouch::GestureContact contacts[kNvtMaxTouches];
                unsigned count = 0;

                for (unsigned i = 0; i < kNvtMaxTouches; ++i) {
                    const unsigned off = 1u + kNvtTouchRecLen * i;
                    const uint8_t status = gPointData[off] & 0x7u;
                    const uint8_t rawId = uint8_t((gPointData[off] >> 3) - 1u);
                    if (rawId >= kNvtMaxTouches) {
                        continue;
                    }
                    if (status != 1u && status != 2u) {
                        continue;
                    }
                    const uint32_t rx = (uint32_t(gPointData[off + 1u]) << 8) | gPointData[off + 2u];
                    const uint32_t ry = (uint32_t(gPointData[off + 3u]) << 8) | gPointData[off + 4u];
                    if (rx > uint32_t(kRawMaxX) || ry > uint32_t(kRawMaxY)) {
                        continue;
                    }
                    seenSlot[rawId] = true;
                    slotFrames[rawId] += 1u;

                    int32_t px = int32_t((uint64_t(rx) * uint64_t(kPanelW - 1)) / uint64_t(kRawMaxX));
                    int32_t py = int32_t((uint64_t(ry) * uint64_t(kPanelH - 1)) / uint64_t(kRawMaxY));
                    contacts[count++] = pianotouch::GestureContact{
                        uint8_t(rawId + 1u), false, px, py, slotFrames[rawId]
                    };
                }

                for (unsigned i = 0; i < kNvtMaxTouches; ++i) {
                    if (!seenSlot[i]) {
                        slotFrames[i] = 0;
                    }
                }

                hadContacts = (count > 0);
                pianotouch::GestureOut out;
                pianotouch::gestureUpdate(gesture, contacts, count, now, out);
                for (unsigned r = 0; r < out.n; ++r) {
                    uint8_t buf[pianotouch::kMaxReportBytes] = {};
                    const unsigned len = pianotouch::pointerReport(out.r[r], kPanelW, kPanelH, false, buf);
                    if (len == pianotouch::kPointerBytes) {
                        memcpy(reportBytes, buf, pianotouch::kPointerBytes);
                        (void)tb322fc_hid_handle_report(hidDev, reportDesc, 0, 0);
                        ++totalReports;
                    }
                }
                if (totalPackets == 1) {
                    IOLog("TB322FC Touch: first valid packet (contacts=%u reports=%llu)\n",
                          count, (unsigned long long)totalReports);
                }
            }
            IOSleep(2);
            continue;
        }

        // If contacts were active and IRQ stayed high for > 40 ms, synthesize a clean lift frame.
        if (hadContacts && (now - lastPacketMs) >= 40u) {
            hadContacts = false;
            bzero(slotFrames, sizeof(slotFrames));
            pianotouch::GestureOut out;
            pianotouch::gestureUpdate(gesture, nullptr, 0, now, out);
            for (unsigned r = 0; r < out.n; ++r) {
                uint8_t buf[pianotouch::kMaxReportBytes] = {};
                const unsigned len = pianotouch::pointerReport(out.r[r], kPanelW, kPanelH, false, buf);
                if (len == pianotouch::kPointerBytes) {
                    memcpy(reportBytes, buf, pianotouch::kPointerBytes);
                    (void)tb322fc_hid_handle_report(hidDev, reportDesc, 0, 0);
                    ++totalReports;
                }
            }
        }
        IOSleep(hadContacts ? 2 : 4);
    }
}

}  // namespace

extern "C" void tb322fc_touch_start(void)
{
    uint32_t mode = 2u;
    if (!PE_parse_boot_argn("tb322fc-touch", &mode, sizeof(mode))) {
        mode = 2u;
    }
    if (!mode) {
        return;
    }
    if (__atomic_exchange_n(&gTouchStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    gTouchMode = mode;
    thread_t thread = nullptr;
    if (kernel_thread_start(touchWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC Touch: worker launched (tb322fc-touch=%u)\n", mode);
    } else {
        printf("TB322FC Touch: worker launch failed\n");
    }
}
