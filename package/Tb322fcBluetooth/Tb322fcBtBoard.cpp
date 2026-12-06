// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) WCN7861 Bluetooth static-archive bootstrap and embedded firmware lookup.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void tb322fc_piano_bt_meta_init(void) __asm__("__GLOBAL__sub_I_PianoBluetooth.cpp");
extern const uint8_t tb322fc_bt_fw[];
extern const uint32_t tb322fc_bt_fw_len;
extern const uint8_t tb322fc_bt_nvm[];
extern const uint32_t tb322fc_bt_nvm_len;
}

namespace {

uint32_t gBtStarted = 0;

void btStartWorker(void *, wait_result_t)
{
    IOService *platform = IOService::getPlatform();
    for (unsigned tries = 0; !platform && tries < 50u; ++tries) {
        IOSleep(100);
        platform = IOService::getPlatform();
    }
    if (!platform) {
        printf("TB322FC Bluetooth: IOPlatformExpert unavailable\n");
        thread_terminate(current_thread());
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("TB322FC Bluetooth: preModLoad failed\n");
        thread_terminate(current_thread());
        return;
    }
    tb322fc_piano_bt_meta_init();
    const OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        printf("TB322FC Bluetooth: postModLoad failed %x\n", postRc);
        thread_terminate(current_thread());
        return;
    }

    OSObject *obj = OSMetaClass::allocClassWithName("PianoBluetooth");
    IOService *bt = OSDynamicCast(IOService, obj);
    if (!bt) {
        printf("TB322FC Bluetooth: PianoBluetooth alloc failed\n");
        OSSafeReleaseNULL(obj);
        thread_terminate(current_thread());
        return;
    }
    if (!bt->init() || !bt->attach(platform)) {
        printf("TB322FC Bluetooth: PianoBluetooth init/attach failed\n");
        bt->release();
        thread_terminate(current_thread());
        return;
    }
    SInt32 score = 0;
    if (!bt->probe(platform, &score) || !bt->start(platform)) {
        printf("TB322FC Bluetooth: PianoBluetooth probe/start declined or failed\n");
        bt->detach(platform);
        bt->release();
        thread_terminate(current_thread());
        return;
    }
    bt->registerService();
    bt->release();
    printf("TB322FC Bluetooth: PianoBluetooth started and registered on platform\n");
    thread_terminate(current_thread());
}

}  // namespace

extern "C" int tb322fc_bt_embedded_stat(const char *name, uint32_t *bytes)
{
    if (!name) return -1;
    if (strcmp(name, "brhbtfw20.tlv") == 0) {
        if (bytes) *bytes = tb322fc_bt_fw_len;
        return 0;
    }
    if (strcmp(name, "brhbtnv20.bin") == 0) {
        if (bytes) *bytes = tb322fc_bt_nvm_len;
        return 0;
    }
    return -1;
}

extern "C" int tb322fc_bt_embedded_read(const char *name, uint32_t offset, uint8_t *to, uint32_t n)
{
    if (!name || !to) return -1;
    const uint8_t *src = nullptr;
    uint32_t len = 0;
    if (strcmp(name, "brhbtfw20.tlv") == 0) {
        src = tb322fc_bt_fw;
        len = tb322fc_bt_fw_len;
    } else if (strcmp(name, "brhbtnv20.bin") == 0) {
        src = tb322fc_bt_nvm;
        len = tb322fc_bt_nvm_len;
    } else {
        return -1;
    }
    if (offset > len || n > len - offset) return -1;
    memcpy(to, src + offset, n);
    return 0;
}

extern "C" void tb322fc_bt_start(void)
{
    uint32_t level = 5u;
    if (!PE_parse_boot_argn("tb322fc-bt", &level, sizeof(level))) {
        if (!PE_parse_boot_argn("piano-bt", &level, sizeof(level))) {
            level = 5u;
        }
    }
    if (!level) {
        return;
    }
    if (__atomic_exchange_n(&gBtStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(btStartWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC Bluetooth: startup worker launched (level=%u)\n", level);
    } else {
        printf("TB322FC Bluetooth: startup worker launch failed\n");
    }
}
