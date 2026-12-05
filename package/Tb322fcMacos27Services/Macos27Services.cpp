// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) macOS 27.3 OS services bootstrap:
//   - AppleKeyStoreState (aks=1 aks-sls=3)
//   - SoftwareAES (IOAESAccelerator on Oryon ARMv8.2 Crypto Extensions)
//   - Synthetic en0 Ethernet (for IOTimeSyncFamily / clocksyncd / WindowServer)
//   - NativeSoftGpu (Stage 2 CPU Metal accelerator for WindowServer bring-up)
//   - GopDisplay (macOS 27.3 IOMobileFramebufferLegacy 1904x3040 scanout)
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb322fc_aks_meta_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" void tb322fc_aes_meta_init(void) __asm__("__GLOBAL__sub_I_NativeAES.cpp");
extern "C" void tb322fc_soft_gpu_meta_init(void) __asm__("__GLOBAL__sub_I_NativeSoftGpu.cpp") __attribute__((weak_import));
extern "C" IOService *native_keyevents_allocate(void);
extern "C" IOService *native_aes_allocate(void);
extern "C" IOService *native_soft_gpu_allocate(void) __attribute__((weak_import));
extern "C" void tb322fc_ethernet_probe(void) __attribute__((weak_import));
extern "C" void native_tb322fc_gop_display_start(void) __attribute__((weak_import));
extern "C" volatile uint32_t native_aes_kat_status;
extern "C" volatile uint32_t native_aes_registered;
extern "C" volatile uint32_t native_aes_interface_status;

namespace {
uint32_t gServicesStarted = 0;
const OSMetaClass *gAesParent = nullptr;
const OSMetaClass *gAccelParent = nullptr;

void gopDisplayStartThread(void *)
{
    /* Wait briefly for bsd_init / root mount / IOKit matching before probing IOSurfaceRoot. */
    IOSleep(3000);
    if (native_tb322fc_gop_display_start) {
        native_tb322fc_gop_display_start();
    }
    IOExitThread();
}
}

extern "C" const OSMetaClass *native_tb322fc_aes_parent(void)
{
    if (!gAesParent) {
        panic("TB322FC Services: IOAESAccelerator parent not resolved before NativeAES metaclass init");
    }
    return gAesParent;
}

extern "C" const OSMetaClass *native_tb322fc_accel_parent(void)
{
    if (!gAccelParent) {
        panic("TB322FC Services: IOAccelerator parent not resolved before NativeSoftGpu metaclass init");
    }
    return gAccelParent;
}

extern "C" void native_tb322fc_services_start(void)
{
    if (__atomic_exchange_n(&gServicesStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }

    /* 1. Load IOCryptoAcceleratorFamily so IOAESAccelerator metaclass is live. */
    OSReturn aesLoad = OSKextLoadKextWithIdentifier("com.apple.iokit.IOCryptoAcceleratorFamily");
    const OSSymbol *aesName = OSSymbol::withCString("IOAESAccelerator");
    const OSMetaClass *aesMeta = aesName ? OSMetaClass::getMetaClassWithName(aesName) : nullptr;
    if (aesName) {
        aesName->release();
    }
    uint32_t aesSize = aesMeta ? aesMeta->getClassSize() : 0u;
    printf("TB322FC Services: IOAESAccelerator load=%x meta=%p size=0x%x\n",
           aesLoad, aesMeta, aesSize);
    bool aesParentOk = (aesMeta != nullptr && aesSize == 0x120u);
    if (aesParentOk) {
        gAesParent = aesMeta;
    }

    /* 2. Optionally load IOGraphicsFamily so IOAccelerator metaclass is live for NativeSoftGpu. */
    unsigned softGpuOn = 0;
    PE_parse_boot_argn("tb322fc-soft-gpu", &softGpuOn, sizeof(softGpuOn));
    bool softGpuParentOk = false;
    if (softGpuOn && tb322fc_soft_gpu_meta_init && native_soft_gpu_allocate) {
        OSReturn gfxLoad = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        const OSSymbol *accName = OSSymbol::withCString("IOAccelerator");
        const OSMetaClass *accMeta = accName ? OSMetaClass::getMetaClassWithName(accName) : nullptr;
        if (accName) {
            accName->release();
        }
        printf("TB322FC Services: IOAccelerator load=%x meta=%p size=0x%x\n",
               gfxLoad, accMeta, accMeta ? accMeta->getClassSize() : 0u);
        if (accMeta != nullptr) {
            gAccelParent = accMeta;
            softGpuParentOk = true;
        }
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("TB322FC Services: preModLoad failed\n");
        return;
    }
    tb322fc_aks_meta_init();
    if (aesParentOk) {
        tb322fc_aes_meta_init();
    }
    if (softGpuParentOk) {
        tb322fc_soft_gpu_meta_init();
    }
    OSReturn status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess) {
        printf("TB322FC Services: postModLoad failed %x\n", status);
        return;
    }

    OSDictionary *matching = IOService::serviceMatching("IOResources");
    IOService *resources = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    if (matching) {
        matching->release();
    }
    if (!resources) {
        printf("TB322FC Services: IOResources unavailable\n");
        return;
    }

    if (IOService *aks = native_keyevents_allocate()) {
        const char *step = !aks->init() ? "init" : !aks->attach(resources) ? "attach" :
                           !aks->start(resources) ? "start" : nullptr;
        printf("TB322FC Services: AppleKeyStore %s\n", step ? step : "started");
    }

    if (aesParentOk) {
        if (IOService *aes = native_aes_allocate()) {
            const char *step = !aes->init() ? "init" : !aes->attach(resources) ? "attach" :
                               !aes->start(resources) ? "start" : nullptr;
            printf("TB322FC Services: SoftwareAES %s kat=%u reg=%u iface=%u\n",
                   step ? step : "started",
                   native_aes_kat_status, native_aes_registered, native_aes_interface_status);
        }
    }

    if (softGpuParentOk) {
        if (IOService *gpu = native_soft_gpu_allocate()) {
            OSDictionary *props = OSDictionary::withCapacity(2);
            if (props) {
                OSString *plugin = OSString::withCStringNoCopy("NativeSoftMetal");
                if (plugin) {
                    props->setObject("MetalPluginName", plugin);
                    plugin->release();
                }
            }
            const char *step = !gpu->init(props) ? "init" : !gpu->attach(resources) ? "attach" :
                               !gpu->start(resources) ? "start" : nullptr;
            if (props) {
                props->release();
            }
            printf("TB322FC Services: NativeSoftGpu %s\n", step ? step : "started");
        }
    }

    if (tb322fc_ethernet_probe) {
        tb322fc_ethernet_probe();
    }

    if (native_tb322fc_gop_display_start) {
        IOThread thr = IOCreateThread(gopDisplayStartThread, nullptr);
        printf("TB322FC Services: GopDisplay async thread=%p\n", (void *)thr);
    }
}
