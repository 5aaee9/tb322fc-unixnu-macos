// SPDX-License-Identifier: BSD-2-Clause-Patent
// AGXAccelerator: deferred IOAccelerator subclass bound dynamically to the live
// IOGraphicsFamily IOAccelerator OSMetaClass, advertising NativeAdrenoMetal and
// routing user-client opens (type 0x4147) to NativeAdrenoPublish / AGXDeviceUserClient.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "NativeAdrenoPublish.h"

extern "C" void proc_selfname(char *, int);
extern "C" const OSMetaClass *native_tb322fc_a830_accel_parent(void);

class AGXAccelerator : public IOService {
    OSDeclareDefaultStructors(AGXAccelerator)
private:
    uint8_t accelPad[0x180];
public:
    bool start(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    OSObject *copyProperty(const OSSymbol *key) const override;
    OSObject *copyProperty(const OSString *key) const override;
    OSObject *copyProperty(const char *key) const override;
};

AGXAccelerator::MetaClass AGXAccelerator::gMetaClass;
const OSMetaClass * const AGXAccelerator::metaClass = &AGXAccelerator::gMetaClass;
const OSMetaClass * const AGXAccelerator::superClass = &IOService::gMetaClass;

AGXAccelerator::AGXAccelerator(const OSMetaClass *meta) : IOService(meta)
{
    memset(accelPad, 0, sizeof(accelPad));
}

AGXAccelerator::~AGXAccelerator() {}

const OSMetaClass *AGXAccelerator::getMetaClass() const
{
    return &gMetaClass;
}

AGXAccelerator::MetaClass::MetaClass()
    : OSMetaClass("AGXAccelerator", native_tb322fc_a830_accel_parent(), sizeof(AGXAccelerator)) {}

OSDefineBasicStructors(AGXAccelerator, IOService)
OSDefineOperatorMethods(AGXAccelerator)

extern "C" IOService *tb322fc_a830_accel_allocate(void)
{
    return OSTypeAlloc(AGXAccelerator);
}

extern "C" uint32_t tb322fc_a830_accel_instance_size(void)
{
    return (uint32_t)sizeof(AGXAccelerator);
}

bool AGXAccelerator::start(IOService *provider)
{
    if (!provider || !IOService::start(provider)) {
        return false;
    }
    setProperty("IOClass", "AGXAccelerator");
    setProperty("IOProviderClass", "NativeAdrenoGpuPublished");
    setProperty("IOMatchCategory", "AGXAccelerator");
    setProperty("MetalPluginName", "NativeAdrenoMetal");
    setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    setProperty("NativeSandboxGrantProcess", NativeAdrenoSandboxGrantList);
    setProperty("NativeAdrenoCoherentImports", (unsigned long long)native_adreno_coherent_imports(), 32);
    setProperty(NativeAdrenoImportCleanKey, 1ULL, 32);
    registerService();
    printf("TB322FC A830: registered AGXAccelerator on %s (MetalPluginName=NativeAdrenoMetal, coherent=%u)\n",
           provider->getName(), native_adreno_coherent_imports());
    return true;
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties, IOUserClient **handler)
{
    uint32_t limit = 0;
    PE_parse_boot_argn("tb322fc-a830-metal-opens", &limit, sizeof(limit));
    const IOReturn status = native_adreno_new_user_client(
        this, owningTask, securityID, type, properties, handler, limit);
    static uint32_t logged = 0;
    if (__atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) < 96u) {
        char name[24] = {};
        proc_selfname(name, sizeof(name));
        printf("TB322FC A830: %s open AGXAccelerator type=%#x -> %#x\n",
               name, (unsigned)type, (unsigned)status);
    }
    return status;
}

static void notePropertyRead(const char *key)
{
    native_adreno_note_property_read(key);
    if (!key || (strcmp(key, "MetalPluginName") != 0 && strcmp(key, "MetalPluginClassName") != 0)) {
        return;
    }
    static uint32_t logged = 0;
    if (__atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) < 48u) {
        char name[24] = {};
        proc_selfname(name, sizeof(name));
        printf("TB322FC A830: %s reads %s\n", name, key);
    }
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key->getCStringNoCopy());
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key->getCStringNoCopy());
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key);
    return IORegistryEntry::copyProperty(key);
}
