// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) runtime-adopted AppleUSBXHCI subclass ("PianoXhciHost"):
// Zero AppleUSBXHCI link symbols (compatible with static kernel archive + XnuPrelink).
//
// Adopts the live prelinked com.apple.driver.usb.AppleUSBXHCI metaclass & 427-slot vtable
// (abi-26C5035r-mac17j.json, instance size 0xf88) and installs the exact 4 overrides needed
// by Qualcomm SM8750 DWC3 xHCI:
//   - slot   7: getMetaClass      -> our runtime OSMetaClass ("PianoXhciHost")
//   - slot 292: defaultPowerState -> 3 (always on during host session)
//   - slot 419: regRead64         -> two 32-bit loads, low half first
//   - slot 421: regWrite64        -> two 32-bit stores, high half first + dsb sy (write-64-hi-lo-quirk)
#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>

#include "Reg64.h"
#include "Tb322fcXhciSlots.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1;
constexpr unsigned kSlotGetMetaClass  = 7;
constexpr unsigned kSlotDesiredPower  = 292;
constexpr unsigned kSlotRegRead64     = 419;
constexpr unsigned kSlotRegWrite64    = 421;

struct XhciWindow {
    volatile uint32_t *at;
    uint32_t load(uint64_t offset) { return at[offset / 4]; }
    void store(uint64_t offset, uint32_t value) { at[offset / 4] = value; }
    void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
};

uint64_t gReads = 0;
uint64_t gWrites = 0;

const OSMetaClass *gXhciMeta = nullptr;
uintptr_t gXhciC2Addr = 0;
uint64_t gAdoptedXhciVtable[TB322FC_XHCI_SLOT_COUNT];
uint32_t gXhciRegistered = 0;

bool canonicalKernelVa(uintptr_t addr)
{
    return (addr >> 48) == 0xffffull && (addr & 1u) == 0;
}

void installXhciOverride(unsigned slot, void *fn)
{
    const uint16_t div = tb322fc_xhci_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedXhciVtable[slot], div));
    gAdoptedXhciVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

const OSMetaClass *xhci_getMetaClass(const void *)
{
    return gXhciMeta;
}

uint32_t xhci_desiredPower(void *)
{
    return 3u;
}

uint64_t xhci_read64(void *, void *base, uint32_t offset)
{
    XhciWindow w = {static_cast<volatile uint32_t *>(base)};
    const uint64_t val = pianoxhci::read64(w, offset);
    const uint64_t n = ++gReads;
    if (n <= 8u) {
        IOLog("Tb322fcXhciHost: read64 #%llu base=%p +%#x = %#llx\n",
              (unsigned long long)n, base, offset, (unsigned long long)val);
    }
    return val;
}

void xhci_write64(void *, void *base, uint32_t offset, uint64_t value)
{
    XhciWindow w = {static_cast<volatile uint32_t *>(base)};
    pianoxhci::write64(w, offset, value);
    const uint64_t n = ++gWrites;
    if (n <= 8u) {
        IOLog("Tb322fcXhciHost: write64 #%llu base=%p +%#x = %#llx (hi=%#x lo=%#x)\n",
              (unsigned long long)n, base, offset, (unsigned long long)value,
              (uint32_t)(value >> 32), (uint32_t)value);
    }
}

class AdoptedXhciMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    AdoptedXhciMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override
    {
        void *mem = OSObject::operator new(TB322FC_XHCI_INSTANCE_SIZE);
        if (!mem) {
            return nullptr;
        }
        memset(mem, 0, TB322FC_XHCI_INSTANCE_SIZE);
        typedef void (*C2Fn)(void *, const OSMetaClass *);
        C2Fn c2 = reinterpret_cast<C2Fn>(
            ptrauth_sign_unauthenticated((void *)gXhciC2Addr, ptrauth_key_function_pointer, 0));
        c2(mem, gXhciMeta);
        void *signedVptr = ptrauth_sign_unauthenticated(
            (void *)gAdoptedXhciVtable,
            ptrauth_key_cxx_vtable_pointer,
            ptrauth_blend_discriminator(mem, kMetaClassBaseDiversity));
        memcpy(mem, &signedVptr, sizeof(signedVptr));
        return reinterpret_cast<OSObject *>(mem);
    }
};

alignas(AdoptedXhciMetaClass) unsigned char gXhciMetaStorage[sizeof(AdoptedXhciMetaClass)];

const OSMetaClass *findMetaClass(const char *name)
{
    const OSSymbol *sym = OSSymbol::withCString(name);
    if (!sym) return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return meta;
}

}  // namespace

extern "C" bool tb322fc_xhcihost_register(void)
{
    if (__atomic_load_n(&gXhciRegistered, __ATOMIC_ACQUIRE)) {
        return true;
    }

    const OSMetaClass *baseMeta = findMetaClass("AppleUSBXHCI");
    if (!baseMeta) {
        const OSReturn rc = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
        printf("TB322FC XhciHost: load AppleUSBXHCI rc=%#x\n", rc);
        baseMeta = findMetaClass("AppleUSBXHCI");
    }
    if (!baseMeta) {
        printf("TB322FC XhciHost: AppleUSBXHCI metaclass missing\n");
        return false;
    }

    const unsigned int instSize = baseMeta->getClassSize();
    if (instSize != TB322FC_XHCI_INSTANCE_SIZE) {
        printf("TB322FC XhciHost: instance size mismatch got=0x%x want=0x%x\n",
               instSize, (unsigned)TB322FC_XHCI_INSTANCE_SIZE);
        return false;
    }

    const uintptr_t slide = (uintptr_t)baseMeta - TB322FC_XHCI_METACLASS_VA;
    if ((slide & 0x3fffull) != 0) {
        printf("TB322FC XhciHost: unaligned slide %llx\n", (unsigned long long)slide);
        return false;
    }

    const uintptr_t liveVtableAddr = TB322FC_XHCI_VTABLE_VA + slide;
    const uintptr_t c2Addr = TB322FC_XHCI_C2_VA + slide;
    if (!canonicalKernelVa(liveVtableAddr) || (liveVtableAddr & 7u) != 0 ||
        !canonicalKernelVa(c2Addr) || (c2Addr & 3u) != 0) {
        printf("TB322FC XhciHost: invalid vtable=%p or c2=%p\n", (void *)liveVtableAddr, (void *)c2Addr);
        return false;
    }

    uint32_t c2Prologue = 0;
    memcpy(&c2Prologue, (const void *)c2Addr, sizeof(c2Prologue));
    if (c2Prologue == 0u || c2Prologue == 0xffffffffu) {
        printf("TB322FC XhciHost: C2 prologue invalid (%08x) at %p\n", c2Prologue, (void *)c2Addr);
        return false;
    }
    printf("TB322FC XhciHost: C2=%p prologue=%08x\n", (void *)c2Addr, c2Prologue);

    const volatile uint64_t *liveVtable = (const volatile uint64_t *)liveVtableAddr;
    for (unsigned s = 0; s < TB322FC_XHCI_SLOT_COUNT; ++s) {
        const uintptr_t target = (uintptr_t)ptrauth_strip((void *)(uintptr_t)liveVtable[s],
                                                          ptrauth_key_function_pointer);
        if (!canonicalKernelVa(target) || (target & 3u) != 0) {
            printf("TB322FC XhciHost: live vtable slot %u invalid (%p)\n", s, (void *)target);
            return false;
        }
    }

    gXhciC2Addr = c2Addr;
    for (unsigned s = 0; s < TB322FC_XHCI_SLOT_COUNT; ++s) {
        const uint16_t div = tb322fc_xhci_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s],
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedXhciVtable[s], div));
        gAdoptedXhciVtable[s] = (uint64_t)(uintptr_t)resigned;
    }

    installXhciOverride(kSlotGetMetaClass, (void *)&xhci_getMetaClass);
    installXhciOverride(kSlotDesiredPower, (void *)&xhci_desiredPower);
    installXhciOverride(kSlotRegRead64,    (void *)&xhci_read64);
    installXhciOverride(kSlotRegWrite64,   (void *)&xhci_write64);

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!modHandle) {
        printf("TB322FC XhciHost: preModLoad failed\n");
        return false;
    }
    gXhciMeta = new (gXhciMetaStorage) AdoptedXhciMetaClass(
        "PianoXhciHost", baseMeta, (unsigned int)TB322FC_XHCI_INSTANCE_SIZE);
    const OSReturn postRc = OSMetaClass::postModLoad(modHandle);
    if (postRc != kOSReturnSuccess) {
        printf("TB322FC XhciHost: postModLoad failed %x\n", postRc);
        return false;
    }

    __atomic_store_n(&gXhciRegistered, 1u, __ATOMIC_RELEASE);
    printf("TB322FC XhciHost: PianoXhciHost adopted AppleUSBXHCI (%u slots, size=0x%x, slide=%llx)\n",
           (unsigned)TB322FC_XHCI_SLOT_COUNT, instSize, (unsigned long long)slide);
    return true;
}
