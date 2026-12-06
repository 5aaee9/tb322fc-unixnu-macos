// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) Awinic AW99706 panel backlight driver for native macOS 27.3:
//   - I2C10 (QUP2 SE2): TLMM GPIO 8 (SDA) / GPIO 9 (SCL), open-drain bit-banged I2C
//     via BitI2c.h, restoring original TLMM pin mux after every burst (zero QUP clocks touched).
//   - Chip address: 0x76, Chip ID reg 0x11 == 0x07 (AW99706_ID).
//   - Enable GPIO: TLMM GPIO 88 (active high, left on by UEFI; read-only check).
//   - Brightness: 12-bit 0..4095 via reg 0x04 (MSB [3:0]) and reg 0x05 (LSB [7:0]),
//     backlight enable via reg 0x0d bit 7 (never touches MTP regs 0x1e/0x1f).
//   - Exposes macOS 27.3 CoreBrightness / BrightnessControl properties
//     (backlight-control, force-brightness-control, IODisplayParameters, brightness-nits)
//     and strong tb322fc_backlight_power(bool) hook for Tb322fcGopDisplay sleep/wake.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include <sys/codesign.h>
#include <sys/proc.h>
#include <sys/ubc.h>

#include "BitI2c.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb322fc_backlight_meta_init(void) __asm__("__GLOBAL__sub_I_Tb322fcBacklight.cpp");

namespace {

using pianobacklight::BitI2c;
using pianobacklight::I2c;
using pianobacklight::LineIo;
using pianobacklight::i2cName;

constexpr uint64_t kTlmmBasePa = 0x0f100000ull;
constexpr uint32_t kTlmmStride = 0x1000u;
constexpr uint32_t kRegCtl = 0x0u;
constexpr uint32_t kRegIo  = 0x4u;
constexpr uint32_t kPullUp = 3u;
constexpr uint32_t kFuncMask = 0xfu << 2;
constexpr uint32_t kOeBit = 1u << 9;
constexpr uint32_t kEgpioPresent = 1u << 11;
constexpr uint32_t kEgpioEnable  = 1u << 12;

constexpr unsigned kGpioSda  = 8u;   /* i2c10 SDA (QUP2 SE2, sm8750.dtsi:4100) */
constexpr unsigned kGpioScl  = 9u;   /* i2c10 SCL (QUP2 SE2, sm8750.dtsi:4100) */
constexpr unsigned kGpioHwen = 88u;  /* aw99706_bl_active (elden.dts:1488) */

constexpr uint8_t kAwAddr     = 0x76u;
constexpr uint8_t kAwRegBrtHi = 0x04u;
constexpr uint8_t kAwRegBrtLo = 0x05u;
constexpr uint8_t kAwRegCfgD  = 0x0du;
constexpr uint8_t kAwRegId    = 0x11u;
constexpr uint8_t kAwChipId   = 0x07u;
constexpr uint8_t kAwBlEnMask = 0x80u;

constexpr uint16_t kBrtFloor = 64u;
constexpr uint16_t kBrtMax   = 4095u;
constexpr uint32_t kMinNits  = 15u;
constexpr uint32_t kMidNits  = 250u;
constexpr uint32_t kMaxNits  = 500u;
constexpr uint32_t kMinFixed = kMinNits << 16;
constexpr uint32_t kMidFixed = kMidNits << 16;
constexpr uint32_t kMaxFixed = kMaxNits << 16;

inline uint32_t rd32(uintptr_t a)
{
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
    return v;
}

inline void wr32(uintptr_t a, uint32_t v)
{
    __asm__ volatile("str %w0, [%1]\n dsb sy" :: "r"(v), "r"(a) : "memory");
}

struct Pin {
    unsigned gpio;
    IOMemoryMap *map;
    uintptr_t va;
    uint32_t savedCtl;
    uint32_t savedIo;
};

struct AwBus {
    Pin sda;
    Pin scl;
    Pin hwen;
    BitI2c i2c;
    unsigned halfUs;
    bool usable;
    bool muxed;
};

AwBus gBus = {{kGpioSda, nullptr, 0, 0, 0},
              {kGpioScl, nullptr, 0, 0, 0},
              {kGpioHwen, nullptr, 0, 0, 0},
              {},
              5u,
              false,
              false};

uint32_t gBacklightStarted = 0;
uint32_t gLevel = 2u; /* 0 = off, 1 = survey only, 2 = full control */
IOLock *gBlLock = nullptr;

class Tb322fcBacklight;
Tb322fcBacklight *gBlService = nullptr;

bool mapPin(Pin &p)
{
    if (p.va) return true;
    IODeviceMemory *m = IODeviceMemory::withRange(kTlmmBasePa + (uint64_t)p.gpio * kTlmmStride, 0x1000u);
    p.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(m);
    if (!p.map) return false;
    p.va = (uintptr_t)p.map->getVirtualAddress();
    p.savedCtl = rd32(p.va + kRegCtl);
    p.savedIo  = rd32(p.va + kRegIo);
    return true;
}

bool pinForeign(const Pin &p)
{
    return (p.savedCtl & kEgpioPresent) && !(p.savedCtl & kEgpioEnable);
}

uint32_t openDrainCtl(const Pin &p, bool driveLow)
{
    return (p.savedCtl & ~(kFuncMask | kOeBit | 3u)) | kPullUp | (driveLow ? kOeBit : 0u);
}

void lineSda(void *ctx, bool release)
{
    AwBus *b = static_cast<AwBus *>(ctx);
    wr32(b->sda.va + kRegCtl, openDrainCtl(b->sda, !release));
}

void lineScl(void *ctx, bool release)
{
    AwBus *b = static_cast<AwBus *>(ctx);
    wr32(b->scl.va + kRegCtl, openDrainCtl(b->scl, !release));
}

bool readSda(void *ctx)
{
    AwBus *b = static_cast<AwBus *>(ctx);
    return (rd32(b->sda.va + kRegIo) & 1u) != 0u;
}

bool readScl(void *ctx)
{
    AwBus *b = static_cast<AwBus *>(ctx);
    return (rd32(b->scl.va + kRegIo) & 1u) != 0u;
}

void delayUs(void *, unsigned us)
{
    IODelay(us);
}

void busAcquire(void)
{
    if (gBus.muxed) return;
    gBus.sda.savedCtl = rd32(gBus.sda.va + kRegCtl);
    gBus.sda.savedIo  = rd32(gBus.sda.va + kRegIo);
    gBus.scl.savedCtl = rd32(gBus.scl.va + kRegCtl);
    gBus.scl.savedIo  = rd32(gBus.scl.va + kRegIo);
    wr32(gBus.sda.va + kRegIo, 0u);
    wr32(gBus.sda.va + kRegCtl, openDrainCtl(gBus.sda, false));
    wr32(gBus.scl.va + kRegIo, 0u);
    wr32(gBus.scl.va + kRegCtl, openDrainCtl(gBus.scl, false));
    gBus.muxed = true;
    IODelay(2u * gBus.halfUs);
}

void busRelease(void)
{
    if (!gBus.muxed) return;
    wr32(gBus.sda.va + kRegIo, gBus.sda.savedIo & 2u);
    wr32(gBus.sda.va + kRegCtl, gBus.sda.savedCtl);
    wr32(gBus.scl.va + kRegIo, gBus.scl.savedIo & 2u);
    wr32(gBus.scl.va + kRegCtl, gBus.scl.savedCtl);
    gBus.muxed = false;
}

bool awReadReg(uint8_t reg, uint8_t *val)
{
    if (!gBus.usable) return false;
    busAcquire();
    const I2c rc = gBus.i2c.writeRead(kAwAddr, &reg, 1u, val, 1u);
    if (rc != I2c::ok) {
        IOLog("TB322FC Backlight: read reg 0x%02x failed (%s)\n", reg, i2cName(rc));
        return false;
    }
    return true;
}

bool awWriteReg(uint8_t reg, uint8_t val)
{
    if (!gBus.usable || gLevel < 2u) return false;
    if (reg != kAwRegBrtHi && reg != kAwRegBrtLo && reg != kAwRegCfgD) {
        return false;
    }
    busAcquire();
    const uint8_t buf[2] = {reg, val};
    const I2c rc = gBus.i2c.write(kAwAddr, buf, 2u);
    if (rc != I2c::ok) {
        IOLog("TB322FC Backlight: write reg 0x%02x=0x%02x failed (%s)\n", reg, val, i2cName(rc));
        return false;
    }
    return true;
}

bool authorizedBrightnessCaller(void)
{
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) == kIOReturnSuccess) {
        return true;
    }
    proc_t p = current_proc();
    if (!p || !csproc_get_platform_binary(p)) {
        return false;
    }
    const char *id = cs_identity_get(p);
    return id && (strcmp(id, "com.apple.WindowServer") == 0 || strcmp(id, "com.apple.corebrightnessd") == 0);
}

uint16_t nitsFixedToCode(uint64_t fixed)
{
    if (fixed <= kMinFixed) return kBrtFloor;
    if (fixed >= kMaxFixed) return kBrtMax;
    const uint64_t span = kMaxFixed - kMinFixed;
    return (uint16_t)(kBrtFloor + ((fixed - kMinFixed) * (kBrtMax - kBrtFloor) + span / 2u) / span);
}

uint32_t codeToMilliNits(uint16_t code)
{
    if (code <= kBrtFloor) return kMinNits * 1000u;
    if (code >= kBrtMax) return kMaxNits * 1000u;
    const uint32_t span = kBrtMax - kBrtFloor;
    return kMinNits * 1000u + ((kMaxNits - kMinNits) * 1000u * (uint32_t)(code - kBrtFloor) + span / 2u) / span;
}

bool putNum(OSDictionary *d, const char *k, uint32_t v)
{
    OSNumber *n = OSNumber::withNumber(v, 32);
    if (!n) return false;
    const bool ok = d->setObject(k, n);
    n->release();
    return ok;
}

bool putRange(OSDictionary *parent, const char *k, uint32_t mn, uint32_t mx, uint32_t val)
{
    OSDictionary *r = OSDictionary::withCapacity(3);
    if (!r) return false;
    const bool ok = putNum(r, "min", mn) && putNum(r, "max", mx) && putNum(r, "value", val) &&
                    parent->setObject(k, r);
    r->release();
    return ok;
}

class Tb322fcBacklight : public IOService {
    OSDeclareDefaultStructors(Tb322fcBacklight)

public:
    bool start(IOService *provider) override;
    IOReturn setProperties(OSObject *properties) override;

    bool applyCodeLocked(uint16_t code);
    bool setPowerLocked(bool on);
    void publishDisplayParams(uint16_t code);
    void publishNativeCalibration(void);

    uint16_t fCode = 2048u;
    bool fLit = true;
    bool fReady = false;
};

OSDefineMetaClassAndStructors(Tb322fcBacklight, IOService)

void Tb322fcBacklight::publishDisplayParams(uint16_t code)
{
    OSDictionary *params = OSDictionary::withCapacity(2);
    if (!params) return;
    if (putRange(params, "brightness", kBrtFloor, kBrtMax, code) &&
        putRange(params, "BrightnessMilliNits", kMinNits * 1000u, kMaxNits * 1000u, codeToMilliNits(code))) {
        setProperty("IODisplayParameters", params);
    }
    params->release();
    setProperty("tb322fc-backlight-code", (uint64_t)code, 32);
    setProperty("tb322fc-backlight-lit", fLit);
}

void Tb322fcBacklight::publishNativeCalibration(void)
{
    const uint32_t table[3] = {kMinFixed, kMidFixed, kMaxFixed};
    OSDictionary *cal = OSDictionary::withCapacity(6);
    if (cal) {
        if (putNum(cal, "lMinProduct", table[0]) &&
            putNum(cal, "lMidProduct", table[1]) &&
            putNum(cal, "lMaxProduct", table[2]) &&
            putNum(cal, "lMinPanel", table[0]) &&
            putNum(cal, "lMidPanel", table[1]) &&
            putNum(cal, "lMaxPanel", table[2])) {
            setProperty("backlight-calibration-parameters", cal);
        }
        cal->release();
    }
    if (OSData *mkt = OSData::withBytes(table, sizeof(table))) {
        setProperty("backlight-marketing-table", mkt);
        mkt->release();
    }
    if (OSData *lmax = OSData::withBytes(&table[2], sizeof(table[2]))) {
        setProperty("LmaxProduct", lmax);
        lmax->release();
    }
    setProperty("LminProduct", (uint64_t)kMinNits, 32);
    setProperty("LmidProduct", (uint64_t)kMidNits, 32);
    static const uint8_t kOne = 1u;
    if (OSData *force = OSData::withBytes(&kOne, 1u)) {
        setProperty("force-brightness-control", force);
        force->release();
    }
    setProperty("backlight-control", true);
}

bool Tb322fcBacklight::applyCodeLocked(uint16_t code)
{
    if (!fReady || gLevel < 2u) return false;
    if (code < kBrtFloor) code = kBrtFloor;
    if (code > kBrtMax) code = kBrtMax;
    const uint8_t hi = (uint8_t)((code >> 8) & 0x0fu);
    const uint8_t lo = (uint8_t)(code & 0xffu);
    bool ok = awWriteReg(kAwRegBrtHi, hi) && awWriteReg(kAwRegBrtLo, lo);
    if (ok && !fLit) {
        uint8_t cfgd = 0;
        if (awReadReg(kAwRegCfgD, &cfgd)) {
            ok = awWriteReg(kAwRegCfgD, (uint8_t)(cfgd | kAwBlEnMask));
            if (ok) fLit = true;
        }
    }
    busRelease();
    if (ok) {
        fCode = code;
    }
    return ok;
}

bool Tb322fcBacklight::setPowerLocked(bool on)
{
    if (!fReady || gLevel < 2u) return false;
    uint8_t cfgd = 0;
    bool ok = false;
    if (on) {
        const uint8_t hi = (uint8_t)((fCode >> 8) & 0x0fu);
        const uint8_t lo = (uint8_t)(fCode & 0xffu);
        ok = awWriteReg(kAwRegBrtHi, hi) && awWriteReg(kAwRegBrtLo, lo) &&
             awReadReg(kAwRegCfgD, &cfgd) &&
             awWriteReg(kAwRegCfgD, (uint8_t)(cfgd | kAwBlEnMask));
        if (ok) fLit = true;
    } else {
        ok = awReadReg(kAwRegCfgD, &cfgd) &&
             awWriteReg(kAwRegCfgD, (uint8_t)(cfgd & ~kAwBlEnMask));
        if (ok) fLit = false;
    }
    busRelease();
    return ok;
}

bool Tb322fcBacklight::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;

    if (!mapPin(gBus.sda) || !mapPin(gBus.scl) || !mapPin(gBus.hwen)) {
        IOLog("TB322FC Backlight: TLMM pin mapping failed\n");
        return false;
    }
    if (pinForeign(gBus.sda) || pinForeign(gBus.scl)) {
        IOLog("TB322FC Backlight: i2c10 pins owned by LPI TLMM, aborting\n");
        return false;
    }

    const LineIo io = {&gBus, lineSda, lineScl, readSda, readScl, delayUs};
    gBus.i2c.configure(io, gBus.halfUs, 20000u);
    gBus.usable = true;

    uint8_t chipId = 0, brtHi = 0, brtLo = 0, cfgD = 0;
    const bool probed = awReadReg(kAwRegId, &chipId) &&
                        awReadReg(kAwRegBrtHi, &brtHi) &&
                        awReadReg(kAwRegBrtLo, &brtLo) &&
                        awReadReg(kAwRegCfgD, &cfgD);
    busRelease();

    const uint32_t hwenLevel = (rd32(gBus.hwen.va + kRegIo) & 1u);
    if (!probed || chipId != kAwChipId) {
        IOLog("TB322FC Backlight: AW99706 probe failed (probed=%u id=0x%02x want=0x%02x hwen=%u)\n",
              probed ? 1u : 0u, chipId, kAwChipId, hwenLevel);
        return false;
    }

    uint16_t foundCode = (uint16_t)(((uint16_t)(brtHi & 0x0fu) << 8) | brtLo);
    if (foundCode < kBrtFloor) foundCode = 2048u;
    fCode = foundCode;
    fLit = (cfgD & kAwBlEnMask) != 0u;
    fReady = true;

    IOLog("TB322FC Backlight: AW99706 ready on i2c10 (gpio8/9) addr=0x76 id=0x%02x code=%u/%u en=%u hwen=%u\n",
          chipId, fCode, kBrtMax, fLit ? 1u : 0u, hwenLevel);

    publishDisplayParams(fCode);
    if (gLevel >= 2u) {
        publishNativeCalibration();
    }
    gBlService = this;
    registerService(kIOServiceAsynchronous);
    return true;
}

IOReturn Tb322fcBacklight::setProperties(OSObject *properties)
{
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (!d || gLevel < 2u || !gBlLock || !fReady) {
        return kIOReturnUnsupported;
    }

    if (OSObject *nitsObj = d->getObject("brightness-nits")) {
        if (!authorizedBrightnessCaller()) {
            return kIOReturnNotPrivileged;
        }
        OSNumber *num = OSDynamicCast(OSNumber, nitsObj);
        if (!num) return kIOReturnBadArgument;
        const unsigned bits = num->numberOfBits();
        const int64_t asked = (bits == 32u)
                                  ? (int64_t)(int32_t)(uint32_t)num->unsigned64BitValue()
                                  : (int64_t)num->unsigned64BitValue();
        if (asked <= 0) {
            return kIOReturnSuccess; /* Ignore dark-ramp 0; display PM handles blanking. */
        }
        const uint16_t code = nitsFixedToCode((uint64_t)asked);
        IOLockLock(gBlLock);
        const bool ok = applyCodeLocked(code);
        IOLockUnlock(gBlLock);
        if (ok) {
            publishDisplayParams(code);
        }
        return ok ? kIOReturnSuccess : kIOReturnIOError;
    }

    if (OSNumber *pctObj = OSDynamicCast(OSNumber, d->getObject("tb322fc-backlight-percent"))) {
        if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
            return kIOReturnNotPrivileged;
        }
        uint32_t pct = pctObj->unsigned32BitValue();
        if (pct > 100u) pct = 100u;
        const uint16_t code = (uint16_t)(kBrtFloor + (pct * (kBrtMax - kBrtFloor) + 50u) / 100u);
        IOLockLock(gBlLock);
        const bool ok = applyCodeLocked(code);
        IOLockUnlock(gBlLock);
        if (ok) {
            publishDisplayParams(code);
        }
        return ok ? kIOReturnSuccess : kIOReturnIOError;
    }

    return kIOReturnUnsupported;
}

void backlightStartWorker(void *, wait_result_t)
{
    IOService *platform = IOService::getPlatform();
    for (unsigned tries = 0; !platform && tries < 50u; ++tries) {
        IOSleep(100);
        platform = IOService::getPlatform();
    }
    if (!platform) {
        printf("TB322FC Backlight: IOPlatformExpert unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    gBlLock = IOLockAlloc();
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle || !gBlLock) {
        printf("TB322FC Backlight: preModLoad/lock failed\n");
        thread_terminate(current_thread());
        return;
    }
    tb322fc_backlight_meta_init();
    const OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        printf("TB322FC Backlight: postModLoad failed %x\n", postRc);
        thread_terminate(current_thread());
        return;
    }

    OSObject *obj = OSMetaClass::allocClassWithName("Tb322fcBacklight");
    IOService *svc = OSDynamicCast(IOService, obj);
    if (!svc || !svc->init() || !svc->attach(platform) || !svc->start(platform)) {
        printf("TB322FC Backlight: start failed\n");
        if (svc) {
            svc->detach(platform);
            svc->release();
        } else {
            OSSafeReleaseNULL(obj);
        }
        thread_terminate(current_thread());
        return;
    }
    svc->release();
    printf("TB322FC Backlight: AW99706 service started\n");
    thread_terminate(current_thread());
}

}  // namespace

/* Strong override of GopDisplaySupport.cpp weak stub for display sleep/wake. */
extern "C" bool tb322fc_backlight_power(bool on)
{
    if (!gBlLock || !gBlService) {
        return false;
    }
    IOLockLock(gBlLock);
    const bool ok = gBlService->setPowerLocked(on);
    const uint16_t code = gBlService->fCode;
    IOLockUnlock(gBlLock);
    if (ok) {
        gBlService->publishDisplayParams(code);
    }
    return ok;
}

extern "C" void tb322fc_backlight_start(void)
{
    uint32_t level = 2u; /* Enabled by default; pass tb322fc-backlight=0 to disable. */
    (void)PE_parse_boot_argn("tb322fc-backlight", &level, sizeof(level));
    if (!level) {
        return;
    }
    if (__atomic_exchange_n(&gBacklightStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    gLevel = level;
    thread_t thread = nullptr;
    if (kernel_thread_start(backlightStartWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC Backlight: startup worker launched (level=%u)\n", gLevel);
    }
}
