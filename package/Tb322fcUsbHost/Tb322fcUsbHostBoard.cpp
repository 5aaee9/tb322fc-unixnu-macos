// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) USB Host board glue:
//  - Registers the 3 macOS 27.3 USB HID personalities missing from stock kernelcache
//    (IOUSBHostHIDDevice class 3 subclass 0/1 + IOHIDEventDriver Transport=USB) so USB
//    mice, keyboards, hubs, and docks bind automatically.
//  - Controls TB322FC's dual USB-C port mux on TLMM GPIO 29 (elden.dts:610-676, 2295-2328):
//      * 0 = long-edge USB-C (connector@0, SuperSpeed + HighSpeed, priority)
//      * 1 = short-edge USB-C (connector@1, HighSpeed, automatic fallback via ADSP PAN)
//  - Registers deferred PianoUsbHost + PianoUsbHostNub metaclasses and adopted PianoXhciHost,
//    then attaches and starts PianoUsbHost on IOPlatformExpert.
#include <IOKit/IOCatalogue.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include <PianoAdspContract.h>
#include "Ucsi.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb322fc_piano_usbhost_meta_init(void) __asm__("__GLOBAL__sub_I_PianoUsbHost.cpp");
extern "C" bool tb322fc_xhcihost_register(void);
extern "C" int piano_port_events(const PianoPortClient *client, void *context) __attribute__((weak_import));

extern "C" void tb322fc_usb_select_port(uint32_t port);

namespace {

constexpr uint64_t kTlmmBasePa = 0x0f100000ull;
constexpr uint32_t kUsbPortSelectPin = 29u; /* 0 = long-edge SS+HS, 1 = short-edge HS */

uint32_t gUsbHostStarted = 0;
uint32_t gPortForced = 0;
uint32_t gPortActive = 0;
bool gPortConnected[2] = {false, false};
bool gHidPersonalitiesAdded = false;
IOMemoryMap *gMuxPinMap = nullptr;
volatile uint32_t *gMuxPinVa = nullptr;

bool setStr(OSDictionary *d, const char *k, const char *v)
{
    OSString *s = OSString::withCString(v);
    if (!s) return false;
    bool ok = d->setObject(k, s);
    s->release();
    return ok;
}

bool setU32(OSDictionary *d, const char *k, uint32_t v)
{
    OSNumber *n = OSNumber::withNumber(v, 32);
    if (!n) return false;
    bool ok = d->setObject(k, n);
    n->release();
    return ok;
}

OSDictionary *makeUsbHidIfaceMatch(uint32_t subClass)
{
    OSDictionary *d = OSDictionary::withCapacity(8);
    if (!d) return nullptr;
    if (!setStr(d, "CFBundleIdentifier", "com.apple.driver.usb.IOUSBHostHIDDevice") ||
        !setStr(d, "IOClass", "IOUSBHostHIDDevice") ||
        !setStr(d, "IOProviderClass", "IOUSBHostInterface") ||
        !setU32(d, "bInterfaceClass", 3u) ||
        !setU32(d, "bInterfaceSubClass", subClass) ||
        !setU32(d, "IOProbeScore", 2000u) ||
        !setStr(d, "HIDDefaultBehavior", "")) {
        d->release();
        return nullptr;
    }
    return d;
}

OSDictionary *makeUsbHidEventDriverMatch(void)
{
    static const uint32_t kPairs[][2] = {
        {1u, 1u},   /* Generic Desktop: Pointer */
        {1u, 2u},   /* Generic Desktop: Mouse */
        {1u, 6u},   /* Generic Desktop: Keyboard */
        {1u, 7u},   /* Generic Desktop: Keypad */
        {12u, 1u},  /* Consumer: Consumer Control */
    };
    OSDictionary *d = OSDictionary::withCapacity(8);
    OSDictionary *propMatch = OSDictionary::withCapacity(2);
    OSArray *pairs = OSArray::withCapacity(5);
    if (!d || !propMatch || !pairs) {
        OSSafeReleaseNULL(d);
        OSSafeReleaseNULL(propMatch);
        OSSafeReleaseNULL(pairs);
        return nullptr;
    }
    bool ok = setStr(propMatch, "Transport", "USB");
    for (unsigned i = 0; ok && i < 5u; ++i) {
        OSDictionary *p = OSDictionary::withCapacity(2);
        ok = p && setU32(p, "DeviceUsagePage", kPairs[i][0]) && setU32(p, "DeviceUsage", kPairs[i][1]) &&
             pairs->setObject(p);
        OSSafeReleaseNULL(p);
    }
    ok = ok &&
         setStr(d, "CFBundleIdentifier", "com.apple.iokit.IOHIDFamily") &&
         setStr(d, "IOClass", "IOHIDEventDriver") &&
         setStr(d, "IOProviderClass", "IOHIDInterface") &&
         d->setObject("IOPropertyMatch", propMatch) &&
         d->setObject("DeviceUsagePairs", pairs) &&
         setU32(d, "IOProbeScore", 2000u);
    propMatch->release();
    pairs->release();
    if (!ok) {
        d->release();
        return nullptr;
    }
    return d;
}

void registerUsbHidPersonalities(void)
{
    if (gHidPersonalitiesAdded || !gIOCatalogue) {
        return;
    }
    OSArray *arr = OSArray::withCapacity(3);
    OSDictionary *m0 = makeUsbHidIfaceMatch(0u);
    OSDictionary *m1 = makeUsbHidIfaceMatch(1u);
    OSDictionary *m2 = makeUsbHidEventDriverMatch();
    if (arr && m0 && m1 && m2) {
        arr->setObject(m0);
        arr->setObject(m1);
        arr->setObject(m2);
        const bool added = gIOCatalogue->addDrivers(arr, true);
        gHidPersonalitiesAdded = added;
        printf("TB322FC UsbHost: registered 3 USB HID IOCatalogue personalities -> %s\n",
               added ? "OK" : "FAILED");
    } else {
        printf("TB322FC UsbHost: failed to build USB HID personality dicts\n");
    }
    OSSafeReleaseNULL(m0);
    OSSafeReleaseNULL(m1);
    OSSafeReleaseNULL(m2);
    OSSafeReleaseNULL(arr);
}

void onAdspPortEvent(void *, const PianoPortEvent *ev)
{
    if (!ev || gPortForced) {
        return;
    }
    const pianoucsi::PortNotification p = pianoucsi::decodePort(ev->data, ev->length);
    if (!p.ok || p.port > 1u) {
        return;
    }
    const bool connected = (p.mux != pianoucsi::kMuxNone);
    gPortConnected[p.port] = connected;
    /* Long-edge port 0 takes priority over short-edge port 1 (elden.dts:2307). */
    const uint32_t want = gPortConnected[0] ? 0u : (gPortConnected[1] ? 1u : gPortActive);
    if (want != gPortActive) {
        tb322fc_usb_select_port(want);
    }
}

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

    uint32_t forcedPort = 0;
    if (PE_parse_boot_argn("tb322fc-usb-port", &forcedPort, sizeof(forcedPort))) {
        gPortForced = 1u;
    }

    /* Register USB HID personalities so USB mice, keyboards, hubs, and docks bind cleanly. */
    registerUsbHidPersonalities();

    /* Pre-map TLMM GPIO 29 before registering PAN callback so mux switches are allocation-free. */
    if (!gMuxPinVa) {
        IODeviceMemory *mem = IODeviceMemory::withRange(
            kTlmmBasePa + (uint64_t)kUsbPortSelectPin * 0x1000ull, 0x1000u);
        gMuxPinMap = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (gMuxPinMap) {
            gMuxPinVa = reinterpret_cast<volatile uint32_t *>(gMuxPinMap->getVirtualAddress());
        }
    }

    /* Watch ADSP PAN port notifications to auto-switch dual USB-C mux GPIO 29. */
    if (!gPortForced && piano_port_events) {
        static const PianoPortClient kPortClient = {onAdspPortEvent};
        const int slot = piano_port_events(&kPortClient, nullptr);
        printf("TB322FC UsbHost: dual-port PAN watcher slot=%d\n", slot);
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
    return gPortConnected[0] ? 0u : (gPortConnected[1] ? 1u : 0u);
}

extern "C" void tb322fc_usb_select_port(uint32_t port)
{
    const uint32_t sel = port ? 1u : 0u;
    volatile uint32_t *pin = gMuxPinVa;
    if (!pin) {
        IODeviceMemory *mem = IODeviceMemory::withRange(
            kTlmmBasePa + (uint64_t)kUsbPortSelectPin * 0x1000ull, 0x1000u);
        IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) {
            IOLog("TB322FC UsbHost: TLMM GPIO %u map failed\n", kUsbPortSelectPin);
            return;
        }
        gMuxPinMap = map;
        gMuxPinVa = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        pin = gMuxPinVa;
    }
    uint32_t io = (pin[1] & ~(1u << 1)) | (sel << 1);
    pin[1] = io;
    __asm__ volatile("dsb sy" ::: "memory");
    /* Preserve drive strength bits [8:6], set func=0 ([5:2]), pull-down=1 ([1:0]), OE=1 (bit 9). */
    uint32_t cfg = (pin[0] & ~((0xfu << 2) | 0x3u)) | 0x1u | (1u << 9);
    pin[0] = cfg;
    __asm__ volatile("dsb sy" ::: "memory");
    gPortActive = sel;
    IOLog("TB322FC UsbHost: dual USB-C mux GPIO %u -> %u (%s)\n",
          kUsbPortSelectPin, sel, sel ? "short-edge HS" : "long-edge SS+HS");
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
