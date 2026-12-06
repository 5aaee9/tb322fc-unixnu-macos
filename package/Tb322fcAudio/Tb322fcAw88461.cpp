// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (Lenovo Legion Tab Y700 Gen 4) dual Awinic AW88461 (PID 0x2308) I2S speaker amplifiers.
//
// Hardware facts (elden.dts:1395-1417, aw88461.c, y700-gen4-speakers.bin):
//   - I2C bus: i2c9 -> TLMM GPIO 4 (SDA), GPIO 5 (SCL), bit-banged open-drain via BitI2c.h,
//     restoring QUP2 SE1 pin CTL after every burst.
//   - Left amp:  addr 0x34, reset TLMM GPIO 120 (active-low), ACF dev_index 0
//   - Right amp: addr 0x37, reset TLMM GPIO 128 (active-low), ACF dev_index 1
//   - Register format: 8-bit reg address, 16-bit big-endian value.
//   - Power sequencing (patch 0068): start() MUST be called AFTER Secondary MI2S BE graph starts
//     so 1.536 MHz BCLK is live when AW88461 locks its PLL.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <stdint.h>
#include <string.h>

#include "BitI2c.h"
#include "Tb322fcAddonFw.h"
#include "Tb322fcAw88461.h"

namespace {

constexpr uint64_t kTlmmBasePa = 0x0f100000ull;
constexpr uint32_t kPinSda = 4u;
constexpr uint32_t kPinScl = 5u;
constexpr uint32_t kPinResetLeft = 120u;
constexpr uint32_t kPinResetRight = 128u;

constexpr uint8_t kRegId = 0x00u;
constexpr uint8_t kRegSysSt = 0x01u;
constexpr uint8_t kRegSysIntM = 0x03u;
constexpr uint8_t kRegSysCtrl = 0x04u;
constexpr uint8_t kRegSysCtrl2 = 0x05u;
constexpr uint8_t kRegI2sCtrl1 = 0x06u;
constexpr uint8_t kRegNgCtrl3 = 0x5eu;

constexpr uint16_t kChipId = 0x2308u;
constexpr uint16_t kSoftReset = 0x55aau;
constexpr uint16_t kBitPwdn = 1u << 0;
constexpr uint16_t kBitAmpPd = 1u << 1;
constexpr uint16_t kBitHMute = 1u << 8;
constexpr uint16_t kBitTxEn = 1u << 13;
constexpr uint16_t kBitUlsHMute = 1u << 15;
constexpr uint16_t kMaskVol = 0x3ffu;
constexpr uint16_t kBitNoiseGate = 1u << 0;
constexpr uint16_t kMaskPllLock = (1u << 4) | (1u << 0);
constexpr uint16_t kBitBoostReady = 1u << 9;
constexpr uint16_t kBitSwitching = 1u << 8;
constexpr uint16_t kMaskFaults = (1u << 14) | (1u << 11) | (1u << 5) | (1u << 3) | (1u << 1);

constexpr uint32_t kAcfMagic = 0x0a15f908u;
constexpr uint32_t kAcfDdeTypeDevIndex = 2u;
constexpr uint32_t kAcfDataTypeReg = 4u;
constexpr uint16_t kAcfProfileMusic = 0u;

struct PinMap {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0;
    uint32_t origCtl = 0;
    uint32_t origIo = 0;
};

struct AmpDev {
    const char *name;
    uint8_t addr;
    uint16_t devIndex;
    uint32_t resetGpio;
    PinMap resetPin;
    uint16_t profileVol = 0;
    uint16_t profileTxEn = 0;
    bool present = false;
    bool powered = false;
    bool faulted = false;
};

IOLock *gLock = nullptr;
PinMap gSda, gScl;
pianoaudio::BitI2c gI2c;
bool gBusReady = false;
bool gBusMuxed = false;
int gVolumePercent = 80;
bool gMuted = false;

AmpDev gAmps[2] = {
    {"Left", 0x34u, 0u, kPinResetLeft},
    {"Right", 0x37u, 1u, kPinResetRight},
};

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

inline uint16_t le16(const uint8_t *p)
{
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

inline uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

void delayUs(void *, unsigned us)
{
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(uint64_t(us) * 1000ull, &interval);
    const uint64_t start = mach_absolute_time();
    while (mach_absolute_time() - start < interval) {
        __asm__ volatile("yield");
    }
}

bool mapPin(PinMap &p, uint32_t gpio)
{
    if (p.va) {
        return true;
    }
    IODeviceMemory *mem = IODeviceMemory::withRange(kTlmmBasePa + uint64_t(gpio) * 0x1000ull, 0x1000u);
    p.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!p.map) {
        return false;
    }
    p.va = uintptr_t(p.map->getVirtualAddress());
    p.origCtl = rd32(p.va);
    p.origIo = rd32(p.va + 4u);
    return true;
}

// Open-drain GPIO control: drive low (func=0, OE=1, IO=0) or release (func=0, OE=0, pull-up).
uint32_t i2cPinCtl(uint32_t origCtl, bool driveLow)
{
    uint32_t ctl = origCtl & ~(0x3ffu);  // clear pull[1:0], func[5:2], drv[8:6], oe[9]
    ctl |= 3u;                           // pull-up
    ctl |= (1u << 6);                    // 4 mA drive
    if (driveLow) {
        ctl |= (1u << 9);                // OE=1 (IO_OUT is 0)
    }
    return ctl;
}

void sdaSet(void *, bool release)
{
    wr32(gSda.va, i2cPinCtl(gSda.origCtl, !release));
    dsb();
}

void sclSet(void *, bool release)
{
    wr32(gScl.va, i2cPinCtl(gScl.origCtl, !release));
    dsb();
}

bool sdaGet(void *)
{
    return (rd32(gSda.va + 4u) & 1u) != 0;
}

bool sclGet(void *)
{
    return (rd32(gScl.va + 4u) & 1u) != 0;
}

void muxBus()
{
    if (gBusMuxed) {
        return;
    }
    wr32(gSda.va + 4u, 0u);
    wr32(gScl.va + 4u, 0u);
    wr32(gSda.va, i2cPinCtl(gSda.origCtl, false));
    wr32(gScl.va, i2cPinCtl(gScl.origCtl, false));
    dsb();
    gBusMuxed = true;
    delayUs(nullptr, 25);
}

void restoreBus()
{
    if (!gBusMuxed) {
        return;
    }
    wr32(gSda.va + 4u, gSda.origIo & 2u);
    wr32(gScl.va + 4u, gScl.origIo & 2u);
    wr32(gSda.va, gSda.origCtl);
    wr32(gScl.va, gScl.origCtl);
    dsb();
    gBusMuxed = false;
}

void setResetLine(AmpDev &amp, bool assertReset)
{
    // Reset pin is active-low: assertReset=true -> output low (0), false -> output high (2).
    wr32(amp.resetPin.va + 4u, assertReset ? 0u : 2u);
    uint32_t ctl = (amp.resetPin.origCtl & ~(0x3ffu)) | (0u << 6) | (1u << 9);  // func=0, 2mA, no-pull, OE=1
    wr32(amp.resetPin.va, ctl);
    dsb();
}

bool regRead(uint8_t addr, uint8_t reg, uint16_t *out)
{
    muxBus();
    uint8_t rx[2] = {};
    const pianoaudio::I2c r = gI2c.writeRead(addr, &reg, 1u, rx, 2u);
    if (r != pianoaudio::I2c::ok) {
        return false;
    }
    *out = uint16_t((uint16_t(rx[0]) << 8) | rx[1]);
    return true;
}

bool regWrite(uint8_t addr, uint8_t reg, uint16_t val)
{
    muxBus();
    const uint8_t tx[3] = {reg, uint8_t(val >> 8), uint8_t(val & 0xffu)};
    return gI2c.write(addr, tx, 3u) == pianoaudio::I2c::ok;
}

bool regUpdate(uint8_t addr, uint8_t reg, uint16_t mask, uint16_t val)
{
    uint16_t cur = 0;
    if (!regRead(addr, reg, &cur)) {
        return false;
    }
    const uint16_t next = uint16_t((cur & ~mask) | (val & mask));
    return regWrite(addr, reg, next);
}

uint16_t calcAttenuation(const AmpDev &amp)
{
    if (gMuted || gVolumePercent <= 0) {
        return 1023u;
    }
    const uint32_t vol = uint32_t(gVolumePercent >= 100 ? 1023u : (gVolumePercent * 1023u) / 100u);
    const uint32_t att = uint32_t(amp.profileVol) + (1023u - vol);
    return uint16_t(att > 1023u ? 1023u : att);
}

bool fadeVolume(AmpDev &amp, int from, int to, unsigned delayPerStepUs)
{
    const int step = from < to ? 64 : -64;
    while (from != to) {
        if (!regUpdate(amp.addr, kRegSysCtrl2, kMaskVol, uint16_t(from > 1023 ? 1023 : (from < 0 ? 0 : from)))) {
            return false;
        }
        delayUs(nullptr, delayPerStepUs);
        if (step > 0) {
            from = (from + step < to) ? (from + step) : to;
        } else {
            from = (from + step > to) ? (from + step) : to;
        }
    }
    return regUpdate(amp.addr, kRegSysCtrl2, kMaskVol, uint16_t(to > 1023 ? 1023 : (to < 0 ? 0 : to)));
}

bool loadProfileFromAcf(AmpDev &amp, const uint8_t *acf, uint32_t acfLen)
{
    if (!acf || acfLen < 80u || le32(acf) != kAcfMagic) {
        IOLog("TB322FC Audio: AW88461 %s bad ACF header\n", amp.name);
        return false;
    }
    const uint32_t ddtSize = le32(acf + 52u);
    const uint32_t ddtNum = le32(acf + 56u);
    const uint32_t hdrOff = le32(acf + 60u);
    if (!ddtNum || (ddtSize % ddtNum) != 0 || hdrOff + ddtSize > acfLen) {
        IOLog("TB322FC Audio: AW88461 %s invalid ACF DDE table\n", amp.name);
        return false;
    }
    const uint32_t entrySize = ddtSize / ddtNum;
    if (entrySize < 44u) {
        return false;
    }

    const uint8_t *regData = nullptr;
    uint32_t regBytes = 0;
    for (uint32_t i = 0; i < ddtNum; ++i) {
        const uint8_t *e = acf + hdrOff + i * entrySize;
        const uint32_t type = le32(e + 0u);
        const uint16_t devIdx = le16(e + 20u);
        const uint16_t devProf = le16(e + 26u);
        const uint32_t dataType = le32(e + 28u);
        const uint32_t dataSize = le32(e + 32u);
        const uint32_t dataOff = le32(e + 36u);
        if (type == kAcfDdeTypeDevIndex && devIdx == amp.devIndex &&
            devProf == kAcfProfileMusic && dataType == kAcfDataTypeReg &&
            dataSize >= 4u && (dataSize % 4u) == 0 &&
            dataOff <= acfLen && dataSize <= acfLen - dataOff) {
            regData = acf + dataOff;
            regBytes = dataSize;
            break;
        }
    }
    if (!regData) {
        IOLog("TB322FC Audio: AW88461 %s MUSIC profile missing in ACF\n", amp.name);
        return false;
    }

    // Validate register ranges before writing.
    for (uint32_t off = 0; off < regBytes; off += 4u) {
        const uint16_t reg = le16(regData + off);
        const uint16_t val = le16(regData + off + 2u);
        if (reg == 0xffu && val == 0u) {
            continue;
        }
        const bool ok = (reg >= 3u && reg <= 0x1fu) ||
                        (reg >= 0x30u && reg <= 0x38u) ||
                        (reg >= 0x3au && reg <= 0x3fu) ||
                        (reg >= 0x50u && reg <= 0x6du);
        if (!ok) {
            IOLog("TB322FC Audio: AW88461 %s rejected reg %#x in ACF\n", amp.name, reg);
            return false;
        }
    }

    if (!regWrite(amp.addr, kRegId, kSoftReset)) {
        return false;
    }
    restoreBus();
    IOSleep(2);

    unsigned written = 0;
    for (uint32_t off = 0; off < regBytes; off += 4u) {
        const uint16_t reg = le16(regData + off);
        uint16_t val = le16(regData + off + 2u);
        if (reg == 0xffu) {
            continue;
        }
        if (reg == kRegSysIntM) {
            val = 0xffffu;
        }
        if (reg == kRegSysCtrl) {
            amp.profileTxEn = uint16_t(val & kBitTxEn);
            val = uint16_t((val | kBitPwdn | kBitAmpPd | kBitHMute | kBitUlsHMute) & ~kBitTxEn);
        }
        if (reg == kRegSysCtrl2) {
            amp.profileVol = uint16_t(val & kMaskVol);
            val = uint16_t(val | kMaskVol);
        }
        if (!regWrite(amp.addr, uint8_t(reg), val)) {
            restoreBus();
            return false;
        }
        ++written;
    }

    // Configure 48 kHz 16-bit 2ch I2S format (width=0, frame=0, | 8).
    if (!regUpdate(amp.addr, kRegI2sCtrl1, 0x3ffu, 0x0008u)) {
        restoreBus();
        return false;
    }
    restoreBus();
    IOLog("TB322FC Audio: AW88461 %s (0x%02x) loaded %u ACF regs (profVol=%u txen=%#x)\n",
          amp.name, amp.addr, written, amp.profileVol, amp.profileTxEn);
    return true;
}

bool startOneAmp(AmpDev &amp)
{
    uint16_t status = 0;
    uint16_t ng = 0;
    uint16_t readyMask = 0;
    bool locked = false;
    bool ready = false;

    if (!amp.present || amp.faulted) {
        return false;
    }
    if (amp.powered) {
        return true;
    }
    if (!regUpdate(amp.addr, kRegSysCtrl, kBitPwdn, 0u)) {
        goto fail;
    }
    amp.powered = true;
    restoreBus();
    IOSleep(3);

    for (unsigned tries = 0; tries < 50u; ++tries) {
        if (regRead(amp.addr, kRegSysSt, &status) &&
            (status & kMaskPllLock) == kMaskPllLock) {
            locked = true;
            break;
        }
        restoreBus();
        IOSleep(2);
    }
    if (!locked) {
        IOLog("TB322FC Audio: AW88461 %s PLL lock timeout (SYSST=%#x)\n", amp.name, status);
        goto fail;
    }

    if (!regUpdate(amp.addr, kRegSysCtrl, kBitAmpPd, 0u)) {
        goto fail;
    }
    restoreBus();
    IOSleep(2);

    if (!regRead(amp.addr, kRegNgCtrl3, &ng)) {
        goto fail;
    }
    readyMask = uint16_t(kMaskPllLock | kBitBoostReady);
    if (!(ng & kBitNoiseGate)) {
        readyMask = uint16_t(readyMask | kBitSwitching);
    }
    for (unsigned tries = 0; tries < 15u; ++tries) {
        if (regRead(amp.addr, kRegSysSt, &status) &&
            (status & readyMask) == readyMask) {
            ready = true;
            break;
        }
        restoreBus();
        IOSleep(2);
    }
    if (!ready || (status & kMaskFaults)) {
        IOLog("TB322FC Audio: AW88461 %s ready/fault error (SYSST=%#x want=%#x)\n",
              amp.name, status, readyMask);
        goto fail;
    }

    if (!regUpdate(amp.addr, kRegSysCtrl, kBitTxEn, amp.profileTxEn) ||
        !regUpdate(amp.addr, kRegSysCtrl, uint16_t(kBitHMute | kBitUlsHMute), gMuted ? kBitHMute : 0u) ||
        !fadeVolume(amp, 1023, int(calcAttenuation(amp)), 100)) {
        goto fail;
    }
    restoreBus();
    IOLog("TB322FC Audio: AW88461 %s powered on (SYSST=%#x att=%u)\n",
          amp.name, status, calcAttenuation(amp));
    return true;

fail:
    amp.powered = false;
    (void)regUpdate(amp.addr, kRegSysCtrl,
                    uint16_t(kBitPwdn | kBitAmpPd | kBitHMute | kBitUlsHMute | kBitTxEn),
                    uint16_t(kBitPwdn | kBitAmpPd | kBitHMute | kBitUlsHMute));
    restoreBus();
    return false;
}

void stopOneAmp(AmpDev &amp)
{
    if (!amp.present || !amp.powered) {
        return;
    }
    amp.powered = false;
    (void)regUpdate(amp.addr, kRegSysCtrl, kBitUlsHMute, kBitUlsHMute);
    (void)fadeVolume(amp, int(calcAttenuation(amp)), 1023, 300);
    (void)regUpdate(amp.addr, kRegSysCtrl, kBitHMute, kBitHMute);
    restoreBus();
    IOSleep(10);
    (void)regUpdate(amp.addr, kRegSysCtrl, kBitTxEn, 0u);
    restoreBus();
    IOSleep(2);
    (void)regUpdate(amp.addr, kRegSysCtrl, uint16_t(kBitAmpPd | kBitPwdn), uint16_t(kBitAmpPd | kBitPwdn));
    restoreBus();
}

}  // namespace

extern "C" int tb322fc_aw88461_init(void)
{
    if (!gLock) {
        gLock = IOLockAlloc();
        if (!gLock) {
            return -1;
        }
    }
    IOLockLock(gLock);
    if (!mapPin(gSda, kPinSda) || !mapPin(gScl, kPinScl)) {
        IOLockUnlock(gLock);
        IOLog("TB322FC Audio: i2c9 GPIO 4/5 map failed\n");
        return -1;
    }
    gI2c.configure({nullptr, sdaSet, sclSet, sdaGet, sclGet, delayUs}, 5u, 2000u);
    gBusReady = true;

    static const uint8_t kAcfSha[32] = {
        0x9f,0x2a,0x14,0xb4,0x14,0x8c,0x7d,0xc4,0xbc,0x54,0xf3,0xa3,0x8d,0x85,0x9a,0x49,
        0x39,0x10,0x1e,0x0e,0x32,0x38,0x7a,0x62,0x6d,0x62,0x23,0x7b,0x88,0x07,0x4b,0xb4,
    };
    uint8_t *acfData = nullptr;
    uint32_t acfLen = 0;
    if (tb322fc_addon_fw_load("firmware/awinic/y700-gen4-speakers.bin", 1792u, kAcfSha,
                              &acfData, &acfLen) != 0 || !acfData) {
        IOLockUnlock(gLock);
        IOLog("TB322FC Audio: failed to load AW88461 ACF from GpuAddon\n");
        return -1;
    }

    int found = 0;
    for (AmpDev &amp : gAmps) {
        if (!mapPin(amp.resetPin, amp.resetGpio)) {
            IOLog("TB322FC Audio: AW88461 %s reset gpio%u map failed\n", amp.name, amp.resetGpio);
            continue;
        }
        // Pulse active-low reset then release.
        setResetLine(amp, true);
        IOSleep(2);
        setResetLine(amp, false);
        IOSleep(5);

        uint16_t id = 0;
        const bool readOk = regRead(amp.addr, kRegId, &id);
        restoreBus();
        if (!readOk || id != kChipId) {
            IOLog("TB322FC Audio: AW88461 %s (0x%02x) probe failed (ok=%d id=%#x)\n",
                  amp.name, amp.addr, readOk ? 1 : 0, id);
            continue;
        }
        IOLog("TB322FC Audio: AW88461 %s detected at 0x%02x (ID=%#x)\n", amp.name, amp.addr, id);
        if (loadProfileFromAcf(amp, acfData, acfLen)) {
            amp.present = true;
            ++found;
        }
    }
    IOFreeData(acfData, acfLen);
    IOLockUnlock(gLock);
    return found > 0 ? 0 : -1;
}

extern "C" int tb322fc_aw88461_start(void)
{
    if (!gLock || !gBusReady) {
        return -1;
    }
    IOLockLock(gLock);
    int ok = 0;
    for (AmpDev &amp : gAmps) {
        if (startOneAmp(amp)) {
            ++ok;
        }
    }
    IOLockUnlock(gLock);
    return ok > 0 ? 0 : -1;
}

extern "C" void tb322fc_aw88461_stop(void)
{
    if (!gLock || !gBusReady) {
        return;
    }
    IOLockLock(gLock);
    for (AmpDev &amp : gAmps) {
        stopOneAmp(amp);
    }
    IOLockUnlock(gLock);
}

extern "C" void tb322fc_aw88461_set_volume(int percent, int mute)
{
    if (!gLock || !gBusReady) {
        return;
    }
    IOLockLock(gLock);
    if (percent >= 0) {
        gVolumePercent = percent > 100 ? 100 : percent;
    }
    if (mute >= 0) {
        gMuted = (mute != 0);
    }
    for (AmpDev &amp : gAmps) {
        if (!amp.present || !amp.powered) {
            continue;
        }
        (void)regUpdate(amp.addr, kRegSysCtrl, kBitHMute, gMuted ? kBitHMute : 0u);
        (void)regUpdate(amp.addr, kRegSysCtrl2, kMaskVol, calcAttenuation(amp));
    }
    restoreBus();
    IOLockUnlock(gLock);
}
