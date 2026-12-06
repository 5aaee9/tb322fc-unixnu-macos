// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) physical hardware keys driver (Power, Volume Up, Volume Down):
//   - Power key:   PMK8550 PON (SPMI SID 0, PPID 0x013), INT_RT_STS 0x10 bit 7 (active high)
//   - Volume Down: PMK8550 PON (SPMI SID 0, PPID 0x013), INT_RT_STS 0x10 bit 6 (active high)
//   - Volume Up:   PM8550 GPIO6 (SPMI SID 1, PPID 0x18d), INT_RT_STS 0x10 bit 0 (active low)
// Read-only over the SPMI v7 observer channel (sharing piano_spmi_words lock with Tb322fcPower
// and Tb322fcWifi), debounced via PianoInput/Buttons.h, and published as a Consumer Control
// HID device via runtime-adopted Tb322fcHidDevice (zero IOHIDFamily link symbols).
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

#include "Buttons.h"
#include "HidReports.h"
#include "SpmiObserver.h"
#include "Tb322fcHidDevice.h"

namespace {

using namespace pianoinput;

struct Region {
    IOMemoryMap *map;
    uintptr_t va;
};

Region gCore = {};
Region gCnfg = {};
Region gObsv = {};
uint32_t gInputStarted = 0;
uint32_t gLevel = 2u;
uint32_t gMask = kKeysAll;

inline uint32_t rd32(uintptr_t a)
{
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
    return v;
}

inline void wr32(uintptr_t a, uint32_t v)
{
    __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(a) : "memory");
}

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
    if (r.va) return true;
    const uint64_t base = pa & ~0xfffull;
    const uint64_t len = ((pa + bytes + 0xfffu) & ~0xfffull) - base;
    IODeviceMemory *m = IODeviceMemory::withRange(base, len);
    r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(m);
    r.va = r.map ? (uintptr_t)r.map->getVirtualAddress() + (uintptr_t)(pa - base) : 0;
    return r.va != 0;
}

uintptr_t windowBase(Window w)
{
    return w == Window::core ? gCore.va : (w == Window::cnfg ? gCnfg.va : gObsv.va);
}

uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
void ioWr(void *, Window w, uint32_t offset, uint32_t value) { wr32(windowBase(w) + offset, value); }
void ioDelay(void *, unsigned us) { IODelay(us); }

const Io gIo = {nullptr, ioRd, ioWr, ioDelay};

uint64_t nowMs(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

void inputWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "tb322fc-input");

    IOService *platform = IOService::getPlatform();
    for (unsigned tries = 0; !platform && tries < 50u; ++tries) {
        IOSleep(100);
        platform = IOService::getPlatform();
    }
    if (!platform) {
        printf("TB322FC Input: IOPlatformExpert unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) ||
        !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
        !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
        printf("TB322FC Input: SPMI observer windows failed to map\n");
        thread_terminate(current_thread());
        return;
    }

    const Arbiter arb = spmiArbiter(gIo);
    if (!arb.v7) {
        printf("TB322FC Input: SPMI arbiter version %#x not v7\n", arb.version);
        thread_terminate(current_thread());
        return;
    }

    const int ponApid = spmiFindApid(gIo, arb, kPonPpid).apid;
    const int gpioApid = spmiFindApid(gIo, arb, kVolUpGpioPpid).apid;
    if (ponApid < 0 || gpioApid < 0) {
        printf("TB322FC Input: key APIDs missing (pon=%d volup=%d)\n", ponApid, gpioApid);
        thread_terminate(current_thread());
        return;
    }

    uint8_t pon0 = 0, gpio0 = 0;
    uint32_t status = 0;
    const ReadResult r0 = spmiRead8(gIo, ponApid, kRegRtStatus, &pon0, &status);
    const ReadResult r1 = spmiRead8(gIo, gpioApid, kRegRtStatus, &gpio0, &status);
    IOLog("TB322FC Input: SPMI v7 (%u APIDs) PON apid=%d rt=%02x (rc=%u), VolUp GPIO6 apid=%d rt=%02x (rc=%u)\n",
          arb.count, ponApid, pon0, (unsigned)r0, gpioApid, gpio0, (unsigned)r1);

    const DeviceInfo &info = deviceInfo(Kind::buttons);
    const Tb322fcHidConfig cfg = {
        "SPMI",
        "UniXNU",
        info.product,
        kVendorId,
        info.productId,
        0x50490000u,
        info.usagePage,
        info.usage,
        info.descriptor,
        (uint32_t)info.descriptorBytes,
        false,
    };

    IOService *hidDev = tb322fc_hid_create_device(platform, &cfg);
    if (!hidDev) {
        printf("TB322FC Input: failed to publish Tb322fcHidDevice buttons\n");
        thread_terminate(current_thread());
        return;
    }
    IOLog("TB322FC Input: hardware keys active (Power, Vol+, Vol-; mask=%#x)\n", gMask);

    Debounce filter;
    PollPlan plan(kIdlePollMs);
    uint8_t lastSent = 0;
    uint8_t lastDown = 0;
    uint32_t readErrors = 0;

    for (;;) {
        uint8_t pon = 0, gpio = 0;
        ReadResult rc = spmiRead8(gIo, ponApid, kRegRtStatus, &pon, &status);
        if (rc == ReadResult::ok) {
            rc = spmiRead8(gIo, gpioApid, kRegRtStatus, &gpio, &status);
        }
        const bool valid = (rc == ReadResult::ok);
        if (!valid && ++readErrors <= 5u) {
            IOLog("TB322FC Input: SPMI read error #%u (rc=%u status=%08x)\n",
                  readErrors, (unsigned)rc, status);
        }

        const uint64_t now = nowMs();
        const uint8_t down = filter.update(valid, valid ? decodeKeys(pon, gpio) : 0u, now);
        const uint8_t report = (uint8_t)(down & gMask);

        if (down != lastDown) {
            lastDown = down;
            if (gLevel >= 2u) {
                IOLog("TB322FC Input: keys=%02x (power=%u vol+=%u vol-=%u) pon=%02x gpio6=%02x\n",
                      down,
                      (down & kKeyPower) ? 1u : 0u,
                      (down & kKeyVolumeUp) ? 1u : 0u,
                      (down & kKeyVolumeDown) ? 1u : 0u,
                      pon, gpio);
            }
        }

        if (report != lastSent) {
            IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(
                &report, kButtonsReportBytes, kIODirectionNone);
            const IOReturn hrc = md ? tb322fc_hid_handle_report(hidDev, md) : kIOReturnNoMemory;
            OSSafeReleaseNULL(md);
            if (hrc == kIOReturnSuccess) {
                lastSent = report;
            }
        }

        IOSleep(plan.next(filter, now));
    }
}

}  // namespace

extern "C" void tb322fc_input_start(void)
{
    uint32_t level = 2u; /* Enabled by default; pass tb322fc-input=0 to disable. */
    (void)PE_parse_boot_argn("tb322fc-input", &level, sizeof(level));
    if (!level) {
        return;
    }
    if (__atomic_exchange_n(&gInputStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    gLevel = level;
    uint32_t mask = kKeysAll;
    if (PE_parse_boot_argn("tb322fc-input-mask", &mask, sizeof(mask))) {
        gMask = mask & kKeysAll;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(inputWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC Input: startup worker launched (level=%u mask=%#x)\n", gLevel, gMask);
    }
}
