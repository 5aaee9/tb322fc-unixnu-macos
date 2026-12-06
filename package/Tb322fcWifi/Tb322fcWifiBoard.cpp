// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) WCN7861 "Peach" board hooks & static-archive startup:
//  1. Sends TB322FC's 4 AOSS QMP wlan_pdc messages (elden.dts:684-688) before WCN7861 PMU rails.
//  2. Configures TLMM GPIO 202 (wlan_host_sol, elden.dts:2193-2199) output-low before PCIe/WLFW.
//  3. Registers deferred PianoWifi metaclass, starts Tb322fcWifiNet (en0), and starts PianoWifi.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "Sm8750AossQmp.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb322fc_piano_wifi_meta_init(void) __asm__("__GLOBAL__sub_I_PianoWifi.cpp");
extern "C" void tb322fc_wifi_net_start(void);

namespace {

constexpr uint64_t kAossMsgRamPa = 0x0c300000ull;
constexpr uint32_t kAossMsgRamBytes = 0x400u;
constexpr uint64_t kIpccPa = 0x00406000ull;
constexpr uint32_t kIpccBytes = 0x1000u;
constexpr uint64_t kTlmmBasePa = 0x0f100000ull;
constexpr uint32_t kWlanHostSolPin = 202u;

uint32_t gWifiStarted = 0;

struct MmioWin {
    volatile uint8_t *va;
};

uint32_t mmioRead(void *ctx, uint32_t offset)
{
    return *reinterpret_cast<volatile uint32_t *>(static_cast<MmioWin *>(ctx)->va + offset);
}

void mmioWrite(void *ctx, uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(static_cast<MmioWin *>(ctx)->va + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

void mmioDelay(void *, unsigned us)
{
    if (us >= 1000u) {
        IOSleep(us / 1000u);
    } else {
        IODelay(us);
    }
}

void wifiStartWorker(void *, wait_result_t)
{
    /* Wait briefly for platform expert & UFS to settle. */
    IOService *platform = IOService::getPlatform();
    for (unsigned tries = 0; !platform && tries < 50u; ++tries) {
        IOSleep(100);
        platform = IOService::getPlatform();
    }
    if (!platform) {
        printf("TB322FC Wifi: IOPlatformExpert unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    /* Register deferred PianoWifi metaclass cleanly inside preModLoad/postModLoad. */
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("TB322FC Wifi: preModLoad failed\n");
        thread_terminate(current_thread());
        return;
    }
    tb322fc_piano_wifi_meta_init();
    const OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        printf("TB322FC Wifi: postModLoad failed %x\n", postRc);
        thread_terminate(current_thread());
        return;
    }

    /* Start native macOS en0 Wi-Fi interface right away so clocksyncd/WindowServer never stall. */
    tb322fc_wifi_net_start();

    OSObject *obj = OSMetaClass::allocClassWithName("PianoWifi");
    IOService *wifi = OSDynamicCast(IOService, obj);
    if (!wifi) {
        printf("TB322FC Wifi: PianoWifi allocClassWithName failed\n");
        OSSafeReleaseNULL(obj);
        thread_terminate(current_thread());
        return;
    }

    if (!wifi->init() || !wifi->attach(platform)) {
        printf("TB322FC Wifi: PianoWifi init/attach failed\n");
        wifi->release();
        thread_terminate(current_thread());
        return;
    }
    SInt32 score = 0;
    if (!wifi->probe(platform, &score) || !wifi->start(platform)) {
        printf("TB322FC Wifi: PianoWifi probe/start declined or failed\n");
        wifi->detach(platform);
        wifi->release();
        thread_terminate(current_thread());
        return;
    }
    wifi->registerService();
    wifi->release();
    printf("TB322FC Wifi: PianoWifi started and registered on platform\n");
    thread_terminate(current_thread());
}

}  // namespace

/* Called from PianoWifi.cpp inside piano_wcn_pmu_lock right before piano_wcn_rails_get(). */
extern "C" void tb322fc_wifi_send_wlan_pdc_qmp(void)
{
    static const char *const kInitMsgs[] = {
        "{class: wlan_pdc, ss: rf, res: s5f.m, enable: 1}",
        "{class: wlan_pdc, ss: rf, res: s5f.v, enable: 1}",
        "{class: wlan_pdc, ss: rf, res: s5f.v, upval: 876}",
        "{class: wlan_pdc, ss: rf, res: s5f.v, dwnval: 876}",
    };

    IODeviceMemory *memRam = IODeviceMemory::withRange(kAossMsgRamPa, kAossMsgRamBytes);
    IODeviceMemory *memIpcc = IODeviceMemory::withRange(kIpccPa, kIpccBytes);
    IOMemoryMap *mapRam = memRam ? memRam->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    IOMemoryMap *mapIpcc = memIpcc ? memIpcc->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(memRam);
    OSSafeReleaseNULL(memIpcc);

    if (!mapRam || !mapIpcc) {
        IOLog("TB322FC Wifi: AOSS QMP map failed (ram=%p ipcc=%p)\n", (void *)mapRam, (void *)mapIpcc);
        OSSafeReleaseNULL(mapRam);
        OSSafeReleaseNULL(mapIpcc);
        return;
    }

    MmioWin ramWin = {reinterpret_cast<volatile uint8_t *>(mapRam->getVirtualAddress())};
    MmioWin ipccWin = {reinterpret_cast<volatile uint8_t *>(mapIpcc->getVirtualAddress())};
    const Sm8750AossQmpIo ramIo = {&ramWin, mmioRead, mmioWrite, mmioDelay};
    const Sm8750AossQmpIo ipccIo = {&ipccWin, mmioRead, mmioWrite, mmioDelay};

    Sm8750AossQmp qmp = {};
    Sm8750AossQmpInit(&qmp, &ramIo, kAossMsgRamBytes, &ipccIo);
    int okCount = 0;
    for (unsigned i = 0; i < sizeof(kInitMsgs) / sizeof(kInitMsgs[0]); ++i) {
        const int rc = Sm8750AossQmpSend(&qmp, kInitMsgs[i]);
        if (rc == Sm8750AossQmpOk) {
            okCount++;
        } else {
            IOLog("TB322FC Wifi: AOSS QMP wlan_pdc[%u] failed rc=%d step=%u\n", i, rc, qmp.step);
        }
    }
    IOLog("TB322FC Wifi: AOSS QMP wlan_pdc init sent (%d/4 ok, reused=%u)\n", okCount, qmp.reused);

    OSSafeReleaseNULL(mapRam);
    OSSafeReleaseNULL(mapIpcc);
}

/* Called from PianoWifi.cpp right after WLAN_EN powerUp succeeds (elden.dts:2193-2199). */
extern "C" void tb322fc_wifi_set_host_sol_low(void)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(kTlmmBasePa + (uint64_t)kWlanHostSolPin * 0x1000ull, 0x1000u);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) {
        IOLog("TB322FC Wifi: TLMM GPIO %u map failed\n", kWlanHostSolPin);
        return;
    }
    volatile uint32_t *pin = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    /* Drive output low first (GPIO_IN_OUT bit 1 = 0), then configure func 0 + output-enable (bit 9). */
    uint32_t io = pin[1] & ~(1u << 1);
    pin[1] = io;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t cfg = (pin[0] & ~(0x3fu << 2)) | (1u << 9);
    pin[0] = cfg;
    __asm__ volatile("dsb sy" ::: "memory");
    IOLog("TB322FC Wifi: TLMM GPIO %u (wlan_host_sol) set output-low (cfg=%#x io=%#x)\n",
          kWlanHostSolPin, pin[0], pin[1]);
    map->release();
}

extern "C" void tb322fc_wifi_start(void)
{
    uint32_t level = 0;
    if (!PE_parse_boot_argn("piano-wifi", &level, sizeof(level)) || !level) {
        return;
    }
    if (__atomic_exchange_n(&gWifiStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(wifiStartWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC Wifi: startup worker launched (piano-wifi=%u)\n", level);
    } else {
        printf("TB322FC Wifi: startup worker launch failed\n");
    }
}
