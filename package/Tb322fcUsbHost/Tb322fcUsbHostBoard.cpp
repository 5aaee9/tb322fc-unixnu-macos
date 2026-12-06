// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) USB Host board glue:
//  - Controls TB322FC's dual USB-C port mux on TLMM GPIO 29 (elden.dts:610-676, 2295-2328):
//      * 0 = long-edge USB-C (connector@0, SuperSpeed + HighSpeed)
//      * 1 = short-edge USB-C (connector@1, HighSpeed)
//  - Registers deferred PianoUsbHost + PianoUsbHostNub metaclasses and adopted PianoXhciHost,
//    then attaches and starts PianoUsbHost on IOPlatformExpert.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb322fc_piano_usbhost_meta_init(void) __asm__("__GLOBAL__sub_I_PianoUsbHost.cpp");
extern "C" bool tb322fc_xhcihost_register(void);

namespace {

constexpr uint64_t kTlmmBasePa = 0x0f100000ull;
constexpr uint32_t kUsbPortSelectPin = 29u; /* 0 = long-edge SS, 1 = short-edge HS */

uint32_t gUsbHostStarted = 0;

void usbHostStartWorker(void *, wait_result_t)
{
    IOService *platform = IOService::getPlatform();
    for (unsigned tries = 0; !platform && tries < 50u; ++tries) {
        IOSleep(100);
        platform = IOService::getPlatform();
    }
    if (!platform) {
        printf("TB322FC UsbHost: IOPlatformExpert unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    /* Register runtime-adopted AppleUSBXHCI subclass ("PianoXhciHost"). */
    (void)tb322fc_xhcihost_register();

    /* Register deferred PianoUsbHost + PianoUsbHostNub metaclasses. */
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("TB322FC UsbHost: preModLoad failed\n");
        thread_terminate(current_thread());
        return;
    }
    tb322fc_piano_usbhost_meta_init();
    const OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        printf("TB322FC UsbHost: postModLoad failed %x\n", postRc);
        thread_terminate(current_thread());
        return;
    }

    OSObject *obj = OSMetaClass::allocClassWithName("PianoUsbHost");
    IOService *host = OSDynamicCast(IOService, obj);
    if (!host) {
        printf("TB322FC UsbHost: PianoUsbHost allocClassWithName failed\n");
        OSSafeReleaseNULL(obj);
        thread_terminate(current_thread());
        return;
    }

    if (!host->init() || !host->attach(platform)) {
        printf("TB322FC UsbHost: init/attach failed\n");
        host->release();
        thread_terminate(current_thread());
        return;
    }
    SInt32 score = 0;
    if (!host->probe(platform, &score) || !host->start(platform)) {
        printf("TB322FC UsbHost: probe/start declined or failed\n");
        host->detach(platform);
        host->release();
        thread_terminate(current_thread());
        return;
    }
    host->registerService();
    host->release();
    printf("TB322FC UsbHost: PianoUsbHost started and registered on platform\n");
    thread_terminate(current_thread());
}

}  // namespace

extern "C" uint32_t tb322fc_usb_default_port(void)
{
    uint32_t port = 0;
    if (PE_parse_boot_argn("tb322fc-usb-port", &port, sizeof(port))) {
        return port ? 1u : 0u;
    }
    return 0u; /* Default to long-edge SuperSpeed USB-C port (connector@0). */
}

extern "C" void tb322fc_usb_select_port(uint32_t port)
{
    const uint32_t sel = port ? 1u : 0u;
    IODeviceMemory *mem = IODeviceMemory::withRange(kTlmmBasePa + (uint64_t)kUsbPortSelectPin * 0x1000ull, 0x1000u);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) {
        IOLog("TB322FC UsbHost: TLMM GPIO %u map failed\n", kUsbPortSelectPin);
        return;
    }
    volatile uint32_t *pin = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    uint32_t io = (pin[1] & ~(1u << 1)) | (sel << 1);
    pin[1] = io;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t cfg = (pin[0] & ~(0x3fu << 2)) | (1u << 9);
    pin[0] = cfg;
    __asm__ volatile("dsb sy" ::: "memory");
    IOLog("TB322FC UsbHost: dual USB-C mux GPIO %u -> %u (%s)\n",
          kUsbPortSelectPin, sel, sel ? "short-edge HS" : "long-edge SS+HS");
    map->release();
}

extern "C" void tb322fc_usbhost_start(void)
{
    uint32_t level = 0;
    if (!PE_parse_boot_argn("piano-usbhost", &level, sizeof(level)) || !level) {
        return;
    }
    if (__atomic_exchange_n(&gUsbHostStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(usbHostStartWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC UsbHost: startup worker launched (piano-usbhost=%u)\n", level);
    } else {
        printf("TB322FC UsbHost: startup worker launch failed\n");
    }
}
