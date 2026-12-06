// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC macOS 27.3 native Wi-Fi en0 interface (runtime-adopted IOEthernetController +
// IOEthernetInterface + IOUserClient + Apple80211 ioctl/event bridge) backed by PianoWifi.
//
// Zero IONetworkingFamily link symbols and zero IO80211Controller metaclass collision with
// prelinked com.apple.iokit.IO80211Family (uses IOClassNameOverride + IFNET_SUBFAMILY_WIFI).
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/copyio.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/sockio.h>

#include "PianoWifiNet.h"
#include "PianoWifiUcTransport.h"
#include "Tb322fcWifiSlots.h"
#include "WifiApple80211.h"
#include "WifiAssocSnapshot.h"
#include "WifiProfile.h"
#include "WifiUserControl.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb322fc_wifi_net_uc_meta_init(void) __asm__("__GLOBAL__sub_I_Tb322fcWifiNet.cpp");
extern "C" int tb322fc_kev_post_msg(struct kev_msg *) __asm__("_kev_post_msg");
extern "C" int piano_wifi_net_menu_join_profile(const struct piano_wifi_profile *profile);

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1;
constexpr unsigned long kSiocSa80211 = 0x802869c8UL;
constexpr unsigned long kSiocGa80211 = 0xc02869c9UL;

/* IOEthernetController slots (26C5035r net-ether-26C5035r.json). */
constexpr unsigned kSlotGetMetaClass     = 7;
constexpr unsigned kSlotStart            = 190;
constexpr unsigned kSlotStop             = 191;
constexpr unsigned kSlotNewUserClient    = 245;
constexpr unsigned kSlotOutputPacket     = 273;
constexpr unsigned kSlotGetFeatures      = 274;
constexpr unsigned kSlotAllocatePacket   = 299;
constexpr unsigned kSlotFreePacket       = 303;
constexpr unsigned kSlotSetLinkStatus    = 310;
constexpr unsigned kSlotEnable           = 316;
constexpr unsigned kSlotDisable          = 317;
constexpr unsigned kSlotAttachInterface  = 318;
constexpr unsigned kSlotDetachInterface  = 319;
constexpr unsigned kSlotCreateInterface  = 320;
constexpr unsigned kSlotGetHwAddress     = 362;
constexpr unsigned kSlotSetMulticastMode = 364;
constexpr unsigned kSlotSetMulticastList = 365;
constexpr unsigned kSlotSetPromiscMode   = 366;

/* IOEthernetInterface slots (26C5035r net-ether-26C5035r.json). */
constexpr unsigned kIfaceSlotGetMetaClass  = 7;
constexpr unsigned kIfaceSlotNewUserClient = 245;
constexpr unsigned kIfaceSlotInit          = 273;
constexpr unsigned kIfaceSlotInputPacket   = 277;
constexpr unsigned kIfaceSlotGetNamePrefix = 282;
constexpr unsigned kIfaceSlotGetUnitNumber = 289;
constexpr unsigned kIfaceSlotPerformCmd    = 306;
constexpr unsigned kIfaceSlotGetIfnet      = 307;
constexpr unsigned kIfaceSlotAttachDLL     = 314;

constexpr uint32_t kUcReqAt                = 0x3c08u;
constexpr uint32_t kUcDataAt               = 8u;

constexpr uint32_t kIONetworkFeatureNoBSDWait = 0x00000001u;
constexpr uint32_t kIONetworkLinkValid        = 0x00000001u;
constexpr uint32_t kIONetworkLinkActive       = 0x00000002u;
constexpr uint32_t kIOReturnOutputSuccess     = 0x00000000u;
constexpr uint32_t kIOMediumIEEE80211Auto     = 0x00000080u; /* IFM_IEEE80211 | IFM_AUTO */
constexpr uint64_t kLinkBaud                  = 300000000ULL;

const pianowifi::a80211::Identity kIdentity = {"TB322FC Wifi 1.0", "Qualcomm WCN7861", "Tb322fcWifi"};

struct Tb322fcWifiNetObj {
    uint8_t familyStorage[TB322FC_WIFI_INSTANCE_SIZE];
    IOService *iface;
    const void *medium;
    uint8_t mac[6];
    uint8_t enabled;
    uint8_t netAttached;
    uint8_t linkUp;
    uint8_t pad[3];
    char ifName[16];
};
static_assert(offsetof(Tb322fcWifiNetObj, iface) == TB322FC_WIFI_INSTANCE_SIZE,
              "Family storage must match 26C5035r IOEthernetController instance size");

struct Tb322fcWifiIfaceObj {
    uint8_t familyStorage[TB322FC_WIFI_IFACE_INSTANCE_SIZE];
};
static_assert(sizeof(Tb322fcWifiIfaceObj) == TB322FC_WIFI_IFACE_INSTANCE_SIZE,
              "Interface storage must match 26C5035r IOEthernetInterface instance size");

class AdoptedMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    AdoptedMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override { return nullptr; }
};

alignas(AdoptedMetaClass) unsigned char gNetMetaStorage[sizeof(AdoptedMetaClass)];
alignas(AdoptedMetaClass) unsigned char gIfaceMetaStorage[sizeof(AdoptedMetaClass)];
const OSMetaClass *gNetMeta = nullptr;
const OSMetaClass *gIfaceMeta = nullptr;
uintptr_t gFamilySlide = 0;
const volatile uint64_t *gLiveFamilyVtable = nullptr;
const volatile uint64_t *gLiveIfaceVtable = nullptr;
uint64_t gAdoptedVtable[TB322FC_WIFI_SLOT_COUNT];
uint64_t gAdoptedIfaceVtable[TB322FC_WIFI_IFACE_SLOT_COUNT];
Tb322fcWifiNetObj *volatile gCtrl = nullptr;

IOLock *gStateLock = nullptr;
IOLock *gSyncLock = nullptr;
pianowifi::a80211::State *gA80211 = nullptr;
uint8_t *gScratch = nullptr;
IOService *gWifiService = nullptr;
thread_call_t gPollCall = nullptr;
thread_call_t gScanDoneCall = nullptr;
uint8_t gTxBounce[PIANO_WIFI_NET_FRAME_MAX];
int gDriverAvailPosted = -1;

template <typename Fn>
Fn familySlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveFamilyVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = tb322fc_wifi_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

template <typename Fn>
Fn ifaceSlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveIfaceVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = tb322fc_wifi_iface_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

template <typename Fn>
Fn familyFunc(uintptr_t unslidVa)
{
    return reinterpret_cast<Fn>(
        ptrauth_sign_unauthenticated((void *)(unslidVa + gFamilySlide), ptrauth_key_function_pointer, 0));
}

void installOverride(unsigned slot, void *fn)
{
    uint16_t div = tb322fc_wifi_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedVtable[slot], div));
    gAdoptedVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

void installIfaceOverride(unsigned slot, void *fn)
{
    uint16_t div = tb322fc_wifi_iface_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedIfaceVtable[slot], div));
    gAdoptedIfaceVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

void deriveBoardMac(uint8_t out[6])
{
    /* Match PianoWifi's default locally administered en0 MAC (02:50:49:41:4e:01) unless
     * PianoWifi has already published piano-wifi-mac. */
    static const uint8_t kDefault[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
    memcpy(out, kDefault, 6);
}

void post80211Event(uint32_t code, const void *payload, uint32_t payloadLen)
{
    Tb322fcWifiNetObj *ctrl = gCtrl;
    char ifName[16] = "en0";
    if (ctrl && ctrl->ifName[0]) {
        strlcpy(ifName, ctrl->ifName, sizeof(ifName));
    }
    struct kev_msg msg = {};
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = 6;     /* IEEE 802.11 */
    msg.kev_subclass = 1;  /* Apple80211 */
    msg.event_code = code;
    msg.dv[0].data_length = sizeof(ifName);
    msg.dv[0].data_ptr = ifName;
    if (payload && payloadLen) {
        msg.dv[1].data_length = payloadLen;
        msg.dv[1].data_ptr = const_cast<void *>(payload);
    }
    (void)tb322fc_kev_post_msg(&msg);
}

IOService *findPianoWifiService()
{
    if (gWifiService) {
        return gWifiService;
    }
    OSDictionary *match = IOService::serviceMatching("PianoWifi");
    if (!match) {
        return nullptr;
    }
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) {
        return nullptr;
    }
    IOService *svc = OSDynamicCast(IOService, it->getNextObject());
    if (svc) {
        svc->retain();
        gWifiService = svc;
    }
    it->release();
    return gWifiService;
}

void refreshScanLocked()
{
    using namespace pianowifi::a80211;
    if (!gA80211) {
        return;
    }
    IOService *wifi = findPianoWifiService();
    ScanSnapshot &snap = gA80211->scan;
    snap.count = 0;
    OSObject *prop = wifi ? wifi->copyProperty("piano-wifi-scan") : nullptr;
    OSArray *list = OSDynamicCast(OSArray, prop);
    for (unsigned i = 0; list && i < list->getCount() && snap.count < pianowifi::kScanEntriesMax; ++i) {
        OSDictionary *d = OSDynamicCast(OSDictionary, list->getObject(i));
        if (!d) continue;
        Bss &b = snap.bss[snap.count];
        bzero(&b, sizeof(b));
        OSString *bssid = OSDynamicCast(OSString, d->getObject("bssid"));
        if (!bssid || !parseBssid(bssid->getCStringNoCopy(), b.bssid)) continue;
        if (OSData *raw = OSDynamicCast(OSData, d->getObject("ssid-raw"))) {
            b.ssidLength = (uint8_t)(raw->getLength() <= pianowifi::kSsidMax ? raw->getLength() : pianowifi::kSsidMax);
            memcpy(b.ssid, raw->getBytesNoCopy(), b.ssidLength);
        } else if (OSString *ssid = OSDynamicCast(OSString, d->getObject("ssid"))) {
            b.ssidLength = (uint8_t)(ssid->getLength() <= pianowifi::kSsidMax ? ssid->getLength() : pianowifi::kSsidMax);
            memcpy(b.ssid, ssid->getCStringNoCopy(), b.ssidLength);
        }
        auto num = [d](const char *key) -> uint32_t {
            OSNumber *n = OSDynamicCast(OSNumber, d->getObject(key));
            return n ? n->unsigned32BitValue() : 0u;
        };
        b.channel = (uint16_t)num("channel");
        b.freq = num("freq");
        b.rssi = (int32_t)num("rssi");
        b.capability = (uint16_t)num("capability");
        b.beaconInterval = (uint16_t)num("beacon-interval");
        if (OSData *rates = OSDynamicCast(OSData, d->getObject("rates"))) {
            b.rateCount = (uint8_t)(rates->getLength() <= sizeof(b.rates) ? rates->getLength() : sizeof(b.rates));
            memcpy(b.rates, rates->getBytesNoCopy(), b.rateCount);
        }
        if (OSData *rsn = OSDynamicCast(OSData, d->getObject("rsn"))) {
            b.rsnLength = (uint8_t)(rsn->getLength() <= sizeof(b.rsn) ? rsn->getLength() : 0u);
            memcpy(b.rsn, rsn->getBytesNoCopy(), b.rsnLength);
        }
        b.hidden = d->getObject("hidden") == kOSBooleanTrue;
        ++snap.count;
    }
    OSSafeReleaseNULL(prop);
}

void applyLink(Tb322fcWifiNetObj *obj, bool up)
{
    if (!obj || !gLiveFamilyVtable) {
        return;
    }
    typedef bool (*SetLinkFn)(void *, uint32_t, const void *, uint64_t, void *);
    SetLinkFn setLink = familySlot<SetLinkFn>(kSlotSetLinkStatus);
    if (up) {
        setLink(obj, kIONetworkLinkValid | kIONetworkLinkActive, obj->medium, kLinkBaud, nullptr);
    } else {
        setLink(obj, kIONetworkLinkValid, nullptr, 0ULL, nullptr);
    }
}

void syncAssociation(bool emit, bool powerSetAccepted = false)
{
    using namespace pianowifi::a80211;
    if (!gA80211 || !gSyncLock || !gStateLock) {
        return;
    }
    IOLockLock(gSyncLock);
    struct piano_wifi_assoc_snapshot raw = {};
    if (piano_wifi_assoc_snapshot_v3(&raw) != 0 || raw.version != PIANO_WIFI_ASSOC_SNAPSHOT_VERSION) {
        IOLockUnlock(gSyncLock);
        return;
    }
    IOLockLock(gStateLock);
    const bool powerChanged = powerEventRequired(*gA80211, raw.power != 0, powerSetAccepted);
    const Association old = observeAssociation(*gA80211, raw, emit);
    const Association next = gA80211->association;
    IOLockUnlock(gStateLock);

    if (emit) {
        if (powerChanged) {
            post80211Event(kEvPowerChanged, nullptr, 0);
        }
        const int avail = piano_wifi_assoc_radio_usable() ? 1 : 0;
        if (avail != gDriverAvailPosted) {
            gDriverAvailPosted = avail;
            const auto rec = driverAvailabilityRecord(avail != 0);
            post80211Event(kEvDriverAvailable, &rec, sizeof(rec));
        }
        LinkEvent link = {};
        link.down = next.authorized ? 0 : 1;
        link.rssi = next.rssi;
        link.noise = (uint16_t)next.noise;
        link.involuntary = raw.user_stop ? 0 : 1;
        const auto events = associationEvents(old, next, raw.user_stop);
        for (unsigned i = 0; i < events.count; ++i) {
            if (events.codes[i] == kEvLinkChanged) {
                post80211Event(events.codes[i], &link, sizeof(link));
            } else {
                post80211Event(events.codes[i], nullptr, 0);
            }
        }
    }
    IOLockUnlock(gSyncLock);
}

void scanDoneTick(thread_call_param_t, thread_call_param_t)
{
    post80211Event(pianowifi::a80211::kEvScanDone, nullptr, 0);
}

/* PianoWifi network callbacks (called on PianoWifi's thread). */
void onWifiInput(void *ctx, const uint8_t *frame, uint32_t length)
{
    Tb322fcWifiNetObj *obj = static_cast<Tb322fcWifiNetObj *>(ctx);
    if (!obj || !obj->iface || !frame || length < 14u || length > PIANO_WIFI_NET_FRAME_MAX) {
        return;
    }
    typedef mbuf_t (*AllocPktFn)(void *, uint32_t);
    mbuf_t m = familySlot<AllocPktFn>(kSlotAllocatePacket)(obj, length);
    if (!m) {
        return;
    }
    if (mbuf_copyback(m, 0, length, frame, MBUF_DONTWAIT) != 0) {
        mbuf_freem(m);
        return;
    }
    typedef uint32_t (*InputPktFn)(void *, mbuf_t, uint32_t, IOOptionBits, void *);
    (void)ifaceSlot<InputPktFn>(kIfaceSlotInputPacket)(obj->iface, m, length, 0, nullptr);
}

void onWifiLink(void *ctx, int up, const uint8_t *mac)
{
    Tb322fcWifiNetObj *obj = static_cast<Tb322fcWifiNetObj *>(ctx);
    if (!obj) {
        return;
    }
    if (mac) {
        memcpy(obj->mac, mac, 6);
    }
    obj->linkUp = up ? 1u : 0u;
    if (obj->enabled) {
        applyLink(obj, up != 0);
    }
    syncAssociation(true);
}

void pollTick(thread_call_param_t, thread_call_param_t)
{
    Tb322fcWifiNetObj *ctrl = gCtrl;
    if (ctrl && !ctrl->netAttached && piano_wifi_assoc_radio_usable()) {
        struct piano_wifi_net_client cl = {PIANO_WIFI_NET_VERSION, ctrl, onWifiInput, onWifiLink};
        if (piano_wifi_net_attach(&cl) == 0) {
            ctrl->netAttached = 1;
            printf("TB322FC WifiNet: attached to PianoWifi data path\n");
        }
    }
    syncAssociation(true);
    if (gPollCall) {
        uint64_t dl = 0;
        clock_interval_to_deadline(500u, kMillisecondScale, &dl);
        thread_call_enter_delayed(gPollCall, dl);
    }
}

int plainUserIn(void *, uint64_t from, void *to, uint32_t length) { return copyin(from, to, length); }
int plainUserOut(void *, const void *from, uint64_t to, uint32_t length) { return copyout(from, to, length); }

struct UcCopyCtx {
    const uint8_t *inBase = nullptr;
    uint32_t inBytes = 0;
    uint8_t *outBase = nullptr;
    uint32_t outBytes = 0;
    IOMemoryDescriptor *outDesc = nullptr;
    uint32_t outDescBytes = 0;
    uint64_t outDescToken = 0;
    bool inlineData = false;
};

int ucCopyIn(void *ctx, uint64_t from, void *to, uint32_t length)
{
    UcCopyCtx *c = static_cast<UcCopyCtx *>(ctx);
    if (c && c->inlineData && c->inBase) {
        const uint64_t base = reinterpret_cast<uint64_t>(c->inBase);
        if (from >= base && from - base <= c->inBytes && length <= c->inBytes - (from - base)) {
            memcpy(to, reinterpret_cast<const void *>(from), length);
            return 0;
        }
    }
    return copyin(from, to, length);
}

int ucCopyOut(void *ctx, const void *from, uint64_t to, uint32_t length)
{
    UcCopyCtx *c = static_cast<UcCopyCtx *>(ctx);
    if (c && c->outDesc && c->outDescToken && to >= c->outDescToken) {
        const uint64_t off = to - c->outDescToken;
        if (off <= c->outDescBytes && length <= c->outDescBytes - off) {
            return (c->outDesc->writeBytes(off, from, length) == length) ? 0 : EFAULT;
        }
        return EFAULT;
    }
    if (c && c->outBase) {
        const uint64_t base = reinterpret_cast<uint64_t>(c->outBase);
        if (to >= base && to - base <= c->outBytes && length <= c->outBytes - (to - base)) {
            memcpy(reinterpret_cast<void *>(to), from, length);
            return 0;
        }
    }
    return copyout(from, to, length);
}

errno_t handleApple80211(bool set, pianowifi::a80211::Req &rq, const pianowifi::a80211::UserIo *ioOverride)
{
    using namespace pianowifi::a80211;
    if (!gA80211 || !gScratch || !gStateLock) {
        return ENXIO;
    }
    syncAssociation(false);
    const UserIo plain = {nullptr, plainUserIn, plainUserOut};
    const UserIo &io = ioOverride ? *ioOverride : plain;
    const bool scanSet = set && (rq.type == kScanReq || rq.type == kScanReqMultiple);

    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &nowNs);

    IOLockLock(gStateLock);
    if (scanSet) {
        refreshScanLocked();
    }
    gA80211->nowNs = nowNs;
    Answer a = handle(*gA80211, kIdentity, set, rq, io, gScratch);
    IOLockUnlock(gStateLock);

    if (set && rq.type == kAssociate && a.associationProfile) {
        const int e = piano_wifi_net_menu_join_profile(&a.associationProfileData);
        piano_wifi_profile_wipe(&a.associationProfileData);
        if (e) {
            a.error = e;
        }
    }
    if (a.effects & (kDoPowerChanged | kDoDisassociate)) {
        a.error = piano_wifi_user_control((a.effects & kDoDisassociate) ? PIANO_WIFI_USER_LEAVE
                                          : a.powerOn                   ? PIANO_WIFI_USER_ON
                                                                        : PIANO_WIFI_USER_OFF);
        syncAssociation(true, !a.error && (a.effects & kDoPowerChanged));
    }
    if (scanSet && !a.error && gScanDoneCall) {
        uint64_t dl = 0;
        clock_interval_to_deadline(1200u, kMillisecondScale, &dl);
        thread_call_enter_delayed(gScanDoneCall, dl);
    }
    return a.error;
}

}  // namespace

/* Apple80211 IOUserClient (selectors 0/1/5/7 for CoreWiFi / airportd on macOS 27.3). */
class Tb322fcWifiUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Tb322fcWifiUserClient)
    bool fAdmin = false;

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override
    {
        if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
            return false;
        }
        fAdmin = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        return true;
    }

    IOReturn clientClose() override
    {
        terminate();
        return kIOReturnSuccess;
    }

    static IOReturn answerByte(IOExternalMethodArguments *args, uint8_t value)
    {
        if (!args->structureOutput || args->structureOutputSize < 1) {
            return kIOReturnBadArgument;
        }
        *static_cast<uint8_t *>(args->structureOutput) = value;
        args->structureOutputSize = 1;
        return kIOReturnSuccess;
    }

    IOReturn handleSelector0(IOExternalMethodArguments *args)
    {
        using namespace pianowifi::a80211;
        uint8_t *stagedIn = nullptr;
        const uint8_t *in = static_cast<const uint8_t *>(args->structureInput);
        uint32_t inBytes = args->structureInputSize;
        if (IOMemoryDescriptor *inDesc = args->structureInputDescriptor) {
            const IOByteCount dlen = inDesc->getLength();
            if (dlen < kUcReqAt + 40u || dlen > 65536u) {
                return kIOReturnBadArgument;
            }
            stagedIn = static_cast<uint8_t *>(IOMallocData((size_t)dlen));
            if (!stagedIn) {
                return kIOReturnNoMemory;
            }
            if (inDesc->prepare(kIODirectionOut) != kIOReturnSuccess) {
                IOFreeData(stagedIn, (size_t)dlen);
                return kIOReturnVMError;
            }
            const bool ok = inDesc->readBytes(0, stagedIn, (size_t)dlen) == dlen;
            inDesc->complete();
            if (!ok) {
                IOFreeData(stagedIn, (size_t)dlen);
                return kIOReturnVMError;
            }
            in = stagedIn;
            inBytes = (uint32_t)dlen;
        }
        if (!in || inBytes < kUcReqAt + 40u) {
            if (stagedIn) IOFreeData(stagedIn, inBytes);
            return kIOReturnBadArgument;
        }

        uint32_t cmd = 0;
        memcpy(&cmd, in, 4);
        const bool isSet = (cmd == kUcSetCmd);
        const bool isGet = (cmd == kUcGetCmd);
        if (!isSet && !isGet) {
            if (stagedIn) IOFreeData(stagedIn, inBytes);
            return kIOReturnBadArgument;
        }
        if (isSet && !fAdmin) {
            if (stagedIn) IOFreeData(stagedIn, inBytes);
            return kIOReturnNotPrivileged;
        }

        Req rq = {};
        memcpy(rq.name, in + kUcReqAt, 16);
        rq.name[15] = 0;
        memcpy(&rq.type, in + kUcReqAt + 16, 4);
        memcpy(&rq.value, in + kUcReqAt + 20, 4);
        memcpy(&rq.length, in + kUcReqAt + 24, 4);
        memcpy(&rq.data, in + kUcReqAt + 32, 8);

        UcCopyCtx uc;
        uc.inBase = in;
        uc.inBytes = inBytes;
        uc.outBase = static_cast<uint8_t *>(args->structureOutput);
        uc.outBytes = args->structureOutputSize;

        IOMemoryDescriptor *outDesc = args->structureOutputDescriptor;
        uint32_t outDescBytes = 0;
        bool outPrepared = false;
        if (outDesc) {
            const IOByteCount olen = outDesc->getLength();
            outDescBytes = (olen > UINT32_MAX) ? UINT32_MAX : (uint32_t)olen;
            if (args->structureOutputDescriptorSize && args->structureOutputDescriptorSize < outDescBytes) {
                outDescBytes = args->structureOutputDescriptorSize;
            }
            if (outDesc->prepare(kIODirectionIn) != kIOReturnSuccess) {
                if (stagedIn) IOFreeData(stagedIn, inBytes);
                return kIOReturnVMError;
            }
            outPrepared = true;
            uc.outDesc = outDesc;
            uc.outDescBytes = outDescBytes;
            uc.outDescToken = 0xffffffffffff0000ull;
        }

        if (isGet && outDesc && outDescBytes) {
            rq.data = uc.outDescToken;
            rq.length = outDescBytes;
        } else if (isGet && uc.outBase && uc.outBytes) {
            rq.data = reinterpret_cast<uint64_t>(uc.outBase);
            rq.length = uc.outBytes;
        }

        uint64_t inlineSetPtr = 0;
        if (isSet && ucInlineSetPayload(in, inBytes, kUcDataAt, rq.length, inlineSetPtr)) {
            uc.inlineData = true;
            rq.data = inlineSetPtr;
        }

        const UserIo uio = {&uc, ucCopyIn, ucCopyOut};
        const errno_t err = handleApple80211(isSet, rq, &uio);

        if (isGet && outDesc && outDescBytes) {
            args->structureOutputDescriptorSize = (rq.length < outDescBytes) ? rq.length : outDescBytes;
        } else if (isGet && uc.outBase && uc.outBytes) {
            args->structureOutputSize = (rq.length < uc.outBytes) ? rq.length : uc.outBytes;
        } else if (isSet) {
            uint32_t pair[2] = {rq.length, (uint32_t)rq.value};
            if (outDesc && outDescBytes >= 8u) {
                (void)outDesc->writeBytes(0, pair, 8u);
                args->structureOutputDescriptorSize = 8u;
            } else if (uc.outBase && uc.outBytes >= 8u) {
                memcpy(uc.outBase, pair, 8u);
                args->structureOutputSize = 8u;
            }
        }

        if (outPrepared) {
            outDesc->complete();
        }
        if (stagedIn) {
            IOFreeData(stagedIn, inBytes);
        }
        return (err == 0) ? kIOReturnSuccess : (err > 0 ? (IOReturn)err : kIOReturnError);
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        switch (selector) {
        case 0: return handleSelector0(args);
        case 1: return answerByte(args, 1);
        case 5:
        case 7: return answerByte(args, 0);
        default: return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(Tb322fcWifiUserClient, IOUserClient)

namespace {

IOReturn openWifiUserClient(void *self, task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
    IOService *svc = reinterpret_cast<IOService *>(self);
    Tb322fcWifiUserClient *client = OSTypeAlloc(Tb322fcWifiUserClient);
    if (!client || !client->initWithTask(owningTask, securityID, type)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    if (!client->attach(svc) || !client->start(svc)) {
        client->detach(svc);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

/* ---- IOEthernetInterface overrides ---- */

const OSMetaClass *iface_getMetaClass(const void *) { return gIfaceMeta; }

IOReturn iface_newUserClient(void *self, task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
    if (type == 0) {
        return openWifiUserClient(self, owningTask, securityID, type, handler);
    }
    typedef IOReturn (*NewUcFn)(void *, task_t, void *, UInt32, IOUserClient **);
    return ifaceSlot<NewUcFn>(kIfaceSlotNewUserClient)(self, owningTask, securityID, type, handler);
}

SInt32 iface_performCommand(void *self, void *controller, unsigned long cmd, void *arg0, void *arg1)
{
    if (cmd == kSiocSa80211 || cmd == kSiocGa80211) {
        if (!arg1) {
            return EINVAL;
        }
        pianowifi::a80211::Req rq = {};
        memcpy(&rq, arg1, sizeof(rq));
        const errno_t err = handleApple80211(cmd == kSiocSa80211, rq, nullptr);
        memcpy(arg1, &rq, sizeof(rq));
        return err;
    }
    if (cmd == SIOCGIFMEDIA && arg1) {
        struct ifmediareq *m = static_cast<struct ifmediareq *>(arg1);
        m->ifm_current = IFM_IEEE80211 | IFM_AUTO;
        m->ifm_active = IFM_IEEE80211 | IFM_AUTO;
        m->ifm_mask = 0;
        m->ifm_status = IFM_AVALID | ((gCtrl && gCtrl->linkUp) ? IFM_ACTIVE : 0);
        m->ifm_count = 1;
        return 0;
    }
    typedef SInt32 (*PerformFn)(void *, void *, unsigned long, void *, void *);
    return ifaceSlot<PerformFn>(kIfaceSlotPerformCmd)(self, controller, cmd, arg0, arg1);
}

IOReturn iface_attachToDataLinkLayer(void *self, IOOptionBits options, void *parameter)
{
    typedef bool (*SetSubTypeFn)(void *, uint32_t);
    familyFunc<SetSubTypeFn>(TB322FC_WIFI_SET_SUBTYPE_VA)(self, IFNET_SUBFAMILY_WIFI);
    typedef IOReturn (*AttachDllFn)(void *, IOOptionBits, void *);
    const IOReturn rc = ifaceSlot<AttachDllFn>(kIfaceSlotAttachDLL)(self, options, parameter);
    if (rc == kIOReturnSuccess) {
        typedef const char *(*PrefixFn)(const void *);
        typedef uint16_t (*UnitFn)(const void *);
        const char *prefix = ifaceSlot<PrefixFn>(kIfaceSlotGetNamePrefix)(self);
        const uint16_t unit = ifaceSlot<UnitFn>(kIfaceSlotGetUnitNumber)(self);
        char name[16];
        snprintf(name, sizeof(name), "%s%u", prefix ? prefix : "en", (unsigned)unit);
        reinterpret_cast<IOService *>(self)->setProperty("IOInterfaceName", name);
        if (gCtrl) {
            strlcpy(gCtrl->ifName, name, sizeof(gCtrl->ifName));
            reinterpret_cast<IOService *>(gCtrl)->setProperty("IOInterfaceName", name);
        }
        printf("TB322FC WifiNet: attached %s (IFNET_SUBFAMILY_WIFI)\n", name);
    }
    return rc;
}

void *wifi_createInterface(void *self)
{
    Tb322fcWifiIfaceObj *iface = static_cast<Tb322fcWifiIfaceObj *>(OSObject::operator new(sizeof(Tb322fcWifiIfaceObj)));
    if (!iface) {
        return nullptr;
    }
    memset(iface, 0, sizeof(Tb322fcWifiIfaceObj));
    typedef void (*IfaceC2Fn)(void *, const OSMetaClass *);
    familyFunc<IfaceC2Fn>(TB322FC_WIFI_IFACE_C2_VA)(iface, gIfaceMeta);
    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedIfaceVtable,
        ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)iface, kMetaClassBaseDiversity));
    memcpy(iface, &signedVptr, sizeof(signedVptr));
    typedef bool (*IfaceInitFn)(void *, void *);
    if (!ifaceSlot<IfaceInitFn>(kIfaceSlotInit)(iface, self)) {
        reinterpret_cast<OSObject *>(iface)->release();
        return nullptr;
    }
    return iface;
}

/* ---- IOEthernetController overrides ---- */

const OSMetaClass *wifi_getMetaClass(const void *) { return gNetMeta; }
uint32_t wifi_getFeatures(const void *) { return kIONetworkFeatureNoBSDWait; }

IOReturn wifi_newUserClient(void *self, task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
    if (type == 0) {
        return openWifiUserClient(self, owningTask, securityID, type, handler);
    }
    typedef IOReturn (*NewUcFn)(void *, task_t, void *, UInt32, IOUserClient **);
    return familySlot<NewUcFn>(kSlotNewUserClient)(self, owningTask, securityID, type, handler);
}

IOReturn wifi_getHardwareAddress(void *self, void *out)
{
    if (!self || !out) {
        return kIOReturnBadArgument;
    }
    memcpy(out, reinterpret_cast<Tb322fcWifiNetObj *>(self)->mac, 6);
    return kIOReturnSuccess;
}

IOReturn wifi_enable(void *self, void *)
{
    Tb322fcWifiNetObj *obj = reinterpret_cast<Tb322fcWifiNetObj *>(self);
    obj->enabled = 1;
    applyLink(obj, obj->linkUp != 0);
    return kIOReturnSuccess;
}

IOReturn wifi_disable(void *self, void *)
{
    Tb322fcWifiNetObj *obj = reinterpret_cast<Tb322fcWifiNetObj *>(self);
    obj->enabled = 0;
    applyLink(obj, false);
    return kIOReturnSuccess;
}

uint32_t wifi_outputPacket(void *self, void *pkt, void *)
{
    mbuf_t m = reinterpret_cast<mbuf_t>(pkt);
    if (!m) {
        return kIOReturnOutputSuccess;
    }
    Tb322fcWifiNetObj *obj = reinterpret_cast<Tb322fcWifiNetObj *>(self);
    const size_t len = mbuf_pkthdr_len(m);
    int rc = ENETDOWN;
    if (obj && obj->netAttached && obj->linkUp && len >= 14u && len <= PIANO_WIFI_NET_FRAME_MAX) {
        if (mbuf_copydata(m, 0, len, gTxBounce) == 0) {
            rc = piano_wifi_net_send(gTxBounce, (uint32_t)len);
        }
    }
    typedef void (*FreePktFn)(void *, void *, uint32_t);
    familySlot<FreePktFn>(kSlotFreePacket)(self, pkt, 0);
    return (rc == 0) ? kIOReturnOutputSuccess : (uint32_t)rc;
}

IOReturn wifi_setMulticastMode(void *, bool) { return kIOReturnSuccess; }
IOReturn wifi_setMulticastList(void *, void *, uint32_t) { return kIOReturnSuccess; }
IOReturn wifi_setPromiscuousMode(void *, bool) { return kIOReturnSuccess; }

bool wifi_start(void *self, IOService *provider)
{
    Tb322fcWifiNetObj *obj = reinterpret_cast<Tb322fcWifiNetObj *>(self);
    IOService *svc = reinterpret_cast<IOService *>(self);
    deriveBoardMac(obj->mac);
    printf("TB322FC WifiNet: start MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
           obj->mac[0], obj->mac[1], obj->mac[2], obj->mac[3], obj->mac[4], obj->mac[5]);

    typedef bool (*BaseStartFn)(void *, IOService *);
    if (!familySlot<BaseStartFn>(kSlotStart)(self, provider)) {
        printf("TB322FC WifiNet: base IONetworkController::start failed\n");
        return false;
    }

    OSDictionary *media = OSDictionary::withCapacity(1);
    typedef OSObject *(*MedCreateFn)(uint32_t, uint64_t, uint32_t, uint32_t, const char *);
    typedef bool (*MedAddFn)(OSDictionary *, const OSObject *);
    typedef bool (*PubMedFn)(void *, const OSDictionary *);
    OSObject *med11 = familyFunc<MedCreateFn>(TB322FC_WIFI_MED_CREATE_VA)(
        kIOMediumIEEE80211Auto, kLinkBaud, 0, 0, nullptr);
    if (media && med11 && familyFunc<MedAddFn>(TB322FC_WIFI_MED_ADD_VA)(media, med11) &&
        familyFunc<PubMedFn>(TB322FC_WIFI_PUB_MED_VA)(self, media)) {
        med11->retain();
        obj->medium = med11;
    }
    OSSafeReleaseNULL(med11);
    OSSafeReleaseNULL(media);

    svc->setProperty("IOBuiltin", true);
    svc->setProperty("IOClassNameOverride", "IO80211Controller");
    svc->setProperty("IO80211InterfaceRole", "Infrastructure");
    svc->setProperty("IOInterfaceNamePrefix", "en");
    svc->setProperty("IOUserClientClass", "Tb322fcWifiUserClient");
    svc->setProperty("NativeSandboxGrantProcess", "airportd,sharingd,wifivelocityd");

    typedef bool (*AttachIfFn)(void *, IOService **, bool);
    IOService *iface = nullptr;
    if (!familySlot<AttachIfFn>(kSlotAttachInterface)(self, &iface, false) || !iface) {
        printf("TB322FC WifiNet: attachInterface failed\n");
        return false;
    }
    obj->iface = iface;
    iface->setProperty("IOPrimaryInterface", true);
    iface->setProperty("IOClassNameOverride", "IO80211Interface");
    iface->setProperty("IO80211InterfaceRole", "Infrastructure");
    iface->setProperty("IOInterfaceNamePrefix", "en");
    iface->setProperty("IOUserClientClass", "Tb322fcWifiUserClient");
    iface->setProperty("NativeSandboxGrantProcess", "airportd,sharingd,wifivelocityd");
    iface->registerService();
    return true;
}

void wifi_stop(void *self, IOService *provider)
{
    Tb322fcWifiNetObj *obj = reinterpret_cast<Tb322fcWifiNetObj *>(self);
    if (obj->netAttached) {
        piano_wifi_net_detach(obj);
        obj->netAttached = 0;
    }
    if (obj->iface) {
        typedef void (*DetachIfFn)(void *, IOService *, bool);
        familySlot<DetachIfFn>(kSlotDetachInterface)(self, obj->iface, true);
        obj->iface->release();
        obj->iface = nullptr;
    }
    typedef void (*BaseStopFn)(void *, IOService *);
    familySlot<BaseStopFn>(kSlotStop)(self, provider);
}

const OSMetaClass *findMetaClass(const char *name)
{
    const OSSymbol *sym = OSSymbol::withCString(name);
    if (!sym) return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return meta;
}

void wifiNetWorker(void *, wait_result_t)
{
    const OSMetaClass *ioEthMeta = findMetaClass("IOEthernetController");
    if (!ioEthMeta) {
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
        ioEthMeta = findMetaClass("IOEthernetController");
    }
    const OSMetaClass *ioIfaceMeta = findMetaClass("IOEthernetInterface");
    if (!ioEthMeta || !ioIfaceMeta) {
        printf("TB322FC WifiNet: IONetworkingFamily metaclasses missing\n");
        thread_terminate(current_thread());
        return;
    }
    if (ioEthMeta->getClassSize() != TB322FC_WIFI_INSTANCE_SIZE ||
        ioIfaceMeta->getClassSize() != TB322FC_WIFI_IFACE_INSTANCE_SIZE) {
        printf("TB322FC WifiNet: size mismatch ctrl=0x%x iface=0x%x\n",
               ioEthMeta->getClassSize(), ioIfaceMeta->getClassSize());
        thread_terminate(current_thread());
        return;
    }
    const uintptr_t slide = (uintptr_t)ioEthMeta - TB322FC_WIFI_METACLASS_VA;
    if ((slide & 0x3fffull) != 0 ||
        (uintptr_t)ioIfaceMeta - TB322FC_WIFI_IFACE_METACLASS_VA != slide) {
        printf("TB322FC WifiNet: slide mismatch %llx\n", (unsigned long long)slide);
        thread_terminate(current_thread());
        return;
    }
    gFamilySlide = slide;

    const volatile uint64_t *liveVtable = (const volatile uint64_t *)(TB322FC_WIFI_VTABLE_VA + slide);
    const volatile uint64_t *liveIfaceVtable = (const volatile uint64_t *)(TB322FC_WIFI_IFACE_VTABLE_VA + slide);
    gLiveFamilyVtable = liveVtable;
    gLiveIfaceVtable = liveIfaceVtable;

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    tb322fc_wifi_net_uc_meta_init();
    gNetMeta = new (gNetMetaStorage) AdoptedMetaClass(
        "Tb322fcWifiNet", ioEthMeta, (unsigned int)sizeof(Tb322fcWifiNetObj));
    gIfaceMeta = new (gIfaceMetaStorage) AdoptedMetaClass(
        "Tb322fcWifiInterface", ioIfaceMeta, (unsigned int)sizeof(Tb322fcWifiIfaceObj));
    const OSReturn postStatus = OSMetaClass::postModLoad(modHandle);
    printf("TB322FC WifiNet: metaclasses ready postModLoad=%x slide=%llx\n",
           postStatus, (unsigned long long)slide);

    for (unsigned s = 0; s < TB322FC_WIFI_SLOT_COUNT; ++s) {
        uint16_t div = tb322fc_wifi_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s], ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedVtable[s], div));
        gAdoptedVtable[s] = (uint64_t)(uintptr_t)resigned;
    }
    installOverride(kSlotGetMetaClass,     (void *)&wifi_getMetaClass);
    installOverride(kSlotStart,            (void *)&wifi_start);
    installOverride(kSlotStop,             (void *)&wifi_stop);
    installOverride(kSlotNewUserClient,    (void *)&wifi_newUserClient);
    installOverride(kSlotOutputPacket,     (void *)&wifi_outputPacket);
    installOverride(kSlotGetFeatures,      (void *)&wifi_getFeatures);
    installOverride(kSlotEnable,           (void *)&wifi_enable);
    installOverride(kSlotDisable,          (void *)&wifi_disable);
    installOverride(kSlotCreateInterface,  (void *)&wifi_createInterface);
    installOverride(kSlotGetHwAddress,     (void *)&wifi_getHardwareAddress);
    installOverride(kSlotSetMulticastMode, (void *)&wifi_setMulticastMode);
    installOverride(kSlotSetMulticastList, (void *)&wifi_setMulticastList);
    installOverride(kSlotSetPromiscMode,   (void *)&wifi_setPromiscuousMode);

    for (unsigned s = 0; s < TB322FC_WIFI_IFACE_SLOT_COUNT; ++s) {
        uint16_t div = tb322fc_wifi_iface_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveIfaceVtable[s], ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveIfaceVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedIfaceVtable[s], div));
        gAdoptedIfaceVtable[s] = (uint64_t)(uintptr_t)resigned;
    }
    installIfaceOverride(kIfaceSlotGetMetaClass,  (void *)&iface_getMetaClass);
    installIfaceOverride(kIfaceSlotNewUserClient, (void *)&iface_newUserClient);
    installIfaceOverride(kIfaceSlotPerformCmd,    (void *)&iface_performCommand);
    installIfaceOverride(kIfaceSlotAttachDLL,     (void *)&iface_attachToDataLinkLayer);

    gStateLock = IOLockAlloc();
    gSyncLock = IOLockAlloc();
    gA80211 = static_cast<pianowifi::a80211::State *>(IOMallocZeroData(sizeof(pianowifi::a80211::State)));
    gScratch = static_cast<uint8_t *>(IOMallocZeroData(pianowifi::a80211::kScratchBytes));
    if (gA80211) {
        pianowifi::a80211::reset(*gA80211);
        gA80211->power = true;
    }

    Tb322fcWifiNetObj *obj = static_cast<Tb322fcWifiNetObj *>(OSObject::operator new(sizeof(Tb322fcWifiNetObj)));
    if (!obj) {
        thread_terminate(current_thread());
        return;
    }
    memset(obj, 0, sizeof(Tb322fcWifiNetObj));
    typedef void (*C2Fn)(void *, const OSMetaClass *);
    familyFunc<C2Fn>(TB322FC_WIFI_C2_VA)(obj, gNetMeta);
    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedVtable, ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)obj, kMetaClassBaseDiversity));
    memcpy(obj, &signedVptr, sizeof(signedVptr));

    IOService *resources = IOService::getResourceService();
    for (unsigned tries = 0; !resources && tries < 50u; ++tries) {
        IOSleep(100);
        resources = IOService::getResourceService();
    }
    if (!resources) {
        thread_terminate(current_thread());
        return;
    }

    gCtrl = obj;
    IOService *svc = reinterpret_cast<IOService *>(obj);
    if (!svc->init() || !svc->attach(resources) || !svc->start(resources)) {
        printf("TB322FC WifiNet: attach/start failed\n");
        gCtrl = nullptr;
        thread_terminate(current_thread());
        return;
    }
    svc->registerService();
    printf("TB322FC WifiNet: en0 Wi-Fi controller registered (%p)\n", (void *)obj);

    gScanDoneCall = thread_call_allocate(scanDoneTick, nullptr);
    gPollCall = thread_call_allocate(pollTick, nullptr);
    if (gPollCall) {
        uint64_t dl = 0;
        clock_interval_to_deadline(500u, kMillisecondScale, &dl);
        thread_call_enter_delayed(gPollCall, dl);
    }
    thread_terminate(current_thread());
}

}  // namespace

extern "C" void tb322fc_wifi_net_start(void)
{
    if (gCtrl) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(wifiNetWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC WifiNet: worker started\n");
    }
}
