// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) ADSP PMIC GLINK Power & Battery service:
//  - Starts SM8750 ADSP PAS + GLINK + QRTR (piano_adsp_start / piano_adsp_survey)
//  - Owns GLINK channel "PMIC_RTR_ADSP_APPS" and demultiplexes:
//      * owner 0x800a -> standard SM8750 qcom_battmgr (Tb322fcBattmgr.c) -> AppleSmartBattery (IOPMPowerSource)
//      * owner 0x800b -> PianoUsbcRelay (UCSI for Tb322fcUsbHost)
//      * owner 0x800c -> Type-C PAN notifications (auto-acknowledged + published via PortEvents.c)
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "PianoAdsp.h"
#include "PortEvents.h"
#include "Tb322fcBattmgr.h"
#include "UsbcRelay.h"
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb322fc_battery_meta_init(void) __asm__("__GLOBAL__sub_I_Tb322fcBattery.cpp");
extern "C" void piano_usbc_relay_step(PianoAdspChannel *channel, int ready, uint32_t generation, const void *wake);
extern "C" int piano_usbc_relay_receive(const uint8_t *data, uint32_t length);
extern "C" int piano_usbc_relay_pending(void);

extern "C" volatile int32_t tb322fc_battery_stats[12] = {};

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)

    void number(const char *key, int64_t value)
    {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber((unsigned long long)value, 32);
        if (symbol && n) {
            setPSProperty(symbol, n);
        }
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(symbol);
    }

    void flag(const char *key, bool value)
    {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        if (symbol) {
            setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
        }
        OSSafeReleaseNULL(symbol);
    }

    void text(const char *key, const char *value)
    {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        OSString *s = OSString::withCString(value);
        if (symbol && s) {
            setPSProperty(symbol, s);
        }
        OSSafeReleaseNULL(s);
        OSSafeReleaseNULL(symbol);
    }

public:
    void applySnapshot(const Tb322fcBatterySnapshot &s, uint32_t updateSec)
    {
        setBatteryInstalled(s.present);
        if (s.external_known) {
            setExternalConnected(s.external);
            setExternalChargeCapable(s.external);
            flag("AppleRawExternalConnected", s.external);
        }
        if (s.external_known && s.status_known) {
            setIsCharging(s.charging);
            flag("FullyCharged", s.fully_charged);
        }
        /* Never raise low-battery emergency flags (tablet does not support macOS system sleep). */
        setAtWarnLevel(false);
        setAtCriticalLevel(false);
        setCurrentCapacity((unsigned)s.percent);
        setMaxCapacity(100u);
        setVoltage((unsigned)(s.voltage_mv > 0 ? s.voltage_mv : 0));
        setAmperage(s.current_ma);
        if (s.cycles > 0) {
            setCycleCount((unsigned)s.cycles);
        }
        const int timeRem = s.charging ? (s.time_to_full_min >= 0 ? s.time_to_full_min : 0xffff)
                                       : (s.time_to_empty_min >= 0 ? s.time_to_empty_min : 0xffff);
        setTimeRemaining(timeRem);

        number("InstantAmperage", s.current_ma);
        if (s.temperature_valid) {
            number("Temperature", s.temperature);
        }
        if (s.raw_mah > 0) {
            number("AppleRawCurrentCapacity", s.raw_mah);
        }
        if (s.full_mah > 0) {
            number("AppleRawMaxCapacity", s.full_mah);
            number("NominalChargeCapacity", s.full_mah);
        }
        if (s.design_mah > 0) {
            number(kIOPMPSDesignCapacityKey, s.design_mah);
        }
        if (s.time_to_empty_min >= 0) {
            number("AvgTimeToEmpty", s.time_to_empty_min);
        }
        if (s.time_to_full_min >= 0) {
            number("AvgTimeToFull", s.time_to_full_min);
        }
        if (updateSec) {
            number("UpdateTime", updateSec);
        }
        flag("built-in", true);
        text("DeviceName", "TB322FC-Battery");
        text("Manufacturer", "Lenovo");

        OSDictionary *adapter = OSDictionary::withCapacity(5);
        if (adapter) {
            uint32_t family = 0xe0004007u;
            switch (s.adapter_type) {
            case 1: family = 0xe0004000u; break; /* SDP */
            case 2: family = 0xe0004004u; break; /* DCP */
            case 3: family = 0xe0004005u; break; /* CDP */
            case 5: family = 0xe0004009u; break; /* Type-C */
            case 6:
            case 7:
            case 8: family = 0xe000400au; break; /* PD / PD DRP / PD PPS */
            default: break;
            }
            if (OSNumber *fam = OSNumber::withNumber((unsigned long long)family, 32)) {
                adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fam);
                fam->release();
            }
            if (s.external) {
                if (OSNumber *w = OSNumber::withNumber((unsigned long long)s.adapter_watts, 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsWattsKey, w);
                    w->release();
                }
                if (OSNumber *mv = OSNumber::withNumber((unsigned long long)s.adapter_mv, 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsVoltage, mv);
                    mv->release();
                }
                if (OSNumber *ma = OSNumber::withNumber((unsigned long long)s.adapter_ma, 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, ma);
                    ma->release();
                }
            }
            const OSSymbol *key = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
            if (key) {
                setPSProperty(key, adapter);
                key->release();
            }
            adapter->release();
        }
    }
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

namespace {

constexpr uint32_t kRingSlots = 32;
constexpr uint32_t kMaxMsgBytes = 560;
constexpr uint32_t kRequestTimeoutMs = 2000;
constexpr uint32_t kPollIntervalMs = 30000;   /* Match TB322FC Linux patch 0044 (30s periodic poll) */
constexpr uint32_t kChargerPdGraceMs = 45000;
constexpr uint32_t kServregStateUp = 0x1fffffffu;

struct RxSlot {
    uint32_t length;
    uint8_t data[kMaxMsgBytes];
};

struct PowerRuntime {
    IOSimpleLock *lock = nullptr;
    RxSlot ring[kRingSlots] = {};
    uint32_t head = 0;
    uint32_t count = 0;
    uint32_t dropped = 0;

    volatile uint32_t channelUp = 0;
    volatile uint32_t channelChanged = 0;
    uint32_t wakeToken = 0;

    PianoAdspChannel *channel = nullptr;
    AppleSmartBattery *battery = nullptr;
    bool batteryPublished = false;

    Tb322fcBattmgr bm = {};
    bool panEnableDue = false;
    uint8_t panAckMask = 0;
};

PowerRuntime gPower;
uint32_t gPowerStarted = 0;

uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t nowUnixSec()
{
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    return (uint32_t)sec;
}

void wakeWorker()
{
    thread_wakeup((event_t)&gPower.wakeToken);
}

void onChannelState(void *, int up)
{
    __atomic_store_n(&gPower.channelUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPower.channelChanged, 1u, __ATOMIC_RELEASE);
    wakeWorker();
}

void onChannelReceive(void *, const uint8_t *data, uint32_t length)
{
    if (!gPower.lock || !data || !length) {
        return;
    }
    IOSimpleLockLock(gPower.lock);
    if (gPower.count < kRingSlots && length <= kMaxMsgBytes) {
        RxSlot &slot = gPower.ring[(gPower.head + gPower.count) % kRingSlots];
        slot.length = length;
        memcpy(slot.data, data, length);
        gPower.count++;
    } else {
        gPower.dropped++;
    }
    IOSimpleLockUnlock(gPower.lock);
    wakeWorker();
}

bool ensureBatteryService()
{
    if (gPower.battery) {
        return true;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("TB322FC Power: AppleSmartBattery preModLoad failed\n");
        return false;
    }
    tb322fc_battery_meta_init();
    const OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        printf("TB322FC Power: AppleSmartBattery postModLoad failed %x\n", postRc);
        return false;
    }
    AppleSmartBattery *bat = OSTypeAlloc(AppleSmartBattery);
    IOService *platform = IOService::getPlatform();
    if (!bat || !platform || !bat->init() || !bat->attach(platform)) {
        printf("TB322FC Power: AppleSmartBattery attach failed\n");
        OSSafeReleaseNULL(bat);
        return false;
    }
    bat->setName("AppleSmartBattery");
    gPower.battery = bat;
    printf("TB322FC Power: AppleSmartBattery service attached (%p)\n", (void *)bat);
    return true;
}

void publishBattery(const Tb322fcBattmgr &bm)
{
    Tb322fcBatterySnapshot s = {};
    tb322fc_battmgr_snapshot(&bm, &s);
    tb322fc_battery_stats[1] = s.percent;
    tb322fc_battery_stats[2] = s.voltage_mv;
    tb322fc_battery_stats[3] = s.current_ma;
    tb322fc_battery_stats[4] = s.temperature;
    tb322fc_battery_stats[5] = s.present | (s.external << 1) | (s.charging << 2) | (s.fully_charged << 3);
    tb322fc_battery_stats[6] = (int32_t)bm.cycles_done;
    tb322fc_battery_stats[7] = (int32_t)bm.responses;
    tb322fc_battery_stats[8] = (int32_t)(bm.timeouts | (bm.errors << 16));
    tb322fc_battery_stats[9] = (int32_t)bm.notifications;

    if (!gPower.battery || (!gPower.batteryPublished && !s.charge_known)) {
        return;
    }
    gPower.battery->applySnapshot(s, nowUnixSec());
    if (!gPower.batteryPublished) {
        gPower.batteryPublished = true;
        gPower.battery->registerService();
        tb322fc_battery_stats[0] = 4;
        printf("TB322FC Power: AppleSmartBattery published %d%% %dmV %dmA ext=%d chg=%d temp=%d.%02dC full=%dmAh design=%dmAh\n",
               s.percent, s.voltage_mv, s.current_ma, s.external, s.charging,
               s.temperature / 100, (s.temperature < 0 ? -s.temperature : s.temperature) % 100,
               s.full_mah, s.design_mah);
    }
    gPower.battery->updateStatus();
}

void powerWorker(void *arg, wait_result_t)
{
    const uint32_t level = (uint32_t)(uintptr_t)arg;

    PianoAdspSurvey survey = {};
    const int surveyRc = piano_adsp_survey(&survey);
    printf("TB322FC Power: ADSP survey rc=%d mapped=%d part=%d items=%#x slave=%d aoss=%#x rsc=%#x%s%s\n",
           surveyRc, survey.mapped, survey.partition, survey.items, survey.slave, survey.aoss, survey.rsc_id,
           survey.crash[0] ? " crash=" : "", survey.crash);
    if (level < 2u) {
        thread_terminate(current_thread());
        return;
    }

    gPower.lock = IOSimpleLockAlloc();
    tb322fc_battmgr_init(&gPower.bm);
    (void)ensureBatteryService();

    static const PianoAdspClient kClient = {onChannelState, onChannelReceive};
    gPower.channel = piano_adsp_channel("PMIC_RTR_ADSP_APPS", 1024, 4, 0, &kClient, nullptr);
    if (!gPower.channel) {
        printf("TB322FC Power: failed to register PMIC_RTR_ADSP_APPS channel\n");
        tb322fc_battery_stats[0] = -1;
        thread_terminate(current_thread());
        return;
    }
    tb322fc_battery_stats[0] = 2;

    printf("TB322FC Power: starting SM8750 ADSP (adspslpi=0x9ee00000+0x3a80000 dtb=0x9ed80000+0x80000)\n");
    piano_adsp_start();

    bool chanUp = false;
    bool chargerReady = false;
    uint32_t generation = 0;
    uint64_t chanSinceMs = 0;
    uint64_t reqDueMs = 0;
    uint64_t nextPollMs = 0;
    uint32_t pollCount = 0;

    for (;;) {
        const uint64_t now = piano_adsp_now_ms();

        if (__atomic_exchange_n(&gPower.channelChanged, 0u, __ATOMIC_ACQ_REL)) {
            const bool up = __atomic_load_n(&gPower.channelUp, __ATOMIC_ACQUIRE) != 0;
            if (up != chanUp) {
                chanUp = up;
                chanSinceMs = now;
                printf("TB322FC Power: PMIC_RTR_ADSP_APPS %s\n", up ? "UP" : "DOWN");
                if (!up) {
                    chargerReady = false;
                    reqDueMs = 0;
                    tb322fc_battmgr_init(&gPower.bm);
                } else {
                    tb322fc_battery_stats[0] = gPower.batteryPublished ? 4 : 3;
                }
            }
        }

        uint32_t pdUps = 0;
        const uint32_t pdState = piano_qrtr_charger_pd(&pdUps);
        const bool pdReady = chanUp && (pdState == kServregStateUp || (now - chanSinceMs >= kChargerPdGraceMs));
        if (pdReady && !chargerReady) {
            chargerReady = true;
            generation++;
            tb322fc_battmgr_init(&gPower.bm);
            gPower.panEnableDue = true;
            gPower.panAckMask = 0;
            printf("TB322FC Power: charger_pd ready (state=%#x ups=%u gen=%u)\n", pdState, pdUps, generation);

            uint8_t enableMsg[TB322FC_BATTMGR_ENABLE_BYTES];
            const uint32_t elen = tb322fc_battmgr_enable_request(enableMsg);
            (void)piano_adsp_send(gPower.channel, enableMsg, elen);
            tb322fc_battmgr_refresh(&gPower.bm, 1);
            nextPollMs = now + kPollIntervalMs;
        }

        /* Drain incoming PMIC_RTR_ADSP_APPS frames. */
        for (;;) {
            uint8_t msg[kMaxMsgBytes];
            uint32_t len = 0;
            IOSimpleLockLock(gPower.lock);
            if (gPower.count) {
                RxSlot &slot = gPower.ring[gPower.head];
                len = slot.length;
                memcpy(msg, slot.data, len);
                gPower.head = (gPower.head + 1u) % kRingSlots;
                gPower.count--;
            }
            IOSimpleLockUnlock(gPower.lock);
            if (!len) {
                break;
            }

            /* 1. UCSI relay (owner 0x800b) */
            if (piano_usbc_relay_receive(msg, len)) {
                continue;
            }

            /* 2. Type-C PAN notifications (owner 0x800c) */
            if (len >= 12 && le32(msg) == TB322FC_BATTMGR_OWNER_PAN) {
                const uint32_t op = le32(msg + 8);
                if (op == TB322FC_BATTMGR_OP_PAN_NOTIFY && len >= 16) {
                    const uint32_t port = msg[12] & 0x07u;
                    gPower.panAckMask |= (uint8_t)(1u << port);
                    (void)piano_port_publish(msg, len);
                }
                continue;
            }

            /* 3. Standard SM8750 qcom_battmgr (owner 0x800a) */
            const int rc = tb322fc_battmgr_receive(&gPower.bm, msg, len);
            if (rc == TbBmAnswer || rc == TbBmCycleDone) {
                reqDueMs = 0;
            }
            if (rc == TbBmCycleDone) {
                publishBattery(gPower.bm);
            }
        }

        /* Step UCSI relay (deliver state changes + queued UCSI commands). */
        piano_usbc_relay_step(gPower.channel, chargerReady ? 1 : 0, generation, &gPower.wakeToken);

        if (chargerReady) {
            /* Send PAN enable or pending PAN ACKs so ADSP Type-C state machine never stalls. */
            if (gPower.panEnableDue) {
                uint8_t pan[TB322FC_BATTMGR_REQUEST_BYTES];
                const uint32_t plen = tb322fc_battmgr_pan_request(pan, TB322FC_BATTMGR_PAN_CMD_ENABLE, 0);
                if (piano_adsp_send(gPower.channel, pan, plen) == 0) {
                    gPower.panEnableDue = false;
                }
            }
            while (gPower.panAckMask) {
                uint32_t port = 0;
                while (((gPower.panAckMask >> port) & 1u) == 0u) {
                    port++;
                }
                uint8_t pan[TB322FC_BATTMGR_REQUEST_BYTES];
                const uint32_t plen = tb322fc_battmgr_pan_request(pan, TB322FC_BATTMGR_PAN_CMD_ACK, port);
                if (piano_adsp_send(gPower.channel, pan, plen) != 0) {
                    break;
                }
                gPower.panAckMask &= (uint8_t)~(1u << port);
            }

            /* Request timeout check. */
            if (reqDueMs && now >= reqDueMs) {
                const uint32_t before = gPower.bm.cycles_done;
                tb322fc_battmgr_timeout(&gPower.bm);
                reqDueMs = 0;
                if (gPower.bm.cycles_done != before) {
                    publishBattery(gPower.bm);
                }
            }

            /* Periodic 30s poll (SM8750 firmware does not push periodic capacity updates). */
            if (nextPollMs && now >= nextPollMs) {
                pollCount++;
                tb322fc_battmgr_refresh(&gPower.bm, (pollCount % 10u) == 0u);
                nextPollMs = now + kPollIntervalMs;
            }

            /* Pump next battmgr property request. */
            uint8_t req[TB322FC_BATTMGR_REQUEST_BYTES];
            const uint32_t rlen = tb322fc_battmgr_next(&gPower.bm, req);
            if (rlen) {
                (void)piano_adsp_send(gPower.channel, req, rlen);
                reqDueMs = now + kRequestTimeoutMs;
            }
        }

        /* Sleep up to 200 ms (or wake immediately on GLINK RX / UCSI TX). */
        if (!piano_usbc_relay_pending() && !gPower.count) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(200u, kMillisecondScale, &deadline);
            assert_wait_deadline((event_t)&gPower.wakeToken, THREAD_UNINT, deadline);
            thread_block(THREAD_CONTINUE_NULL);
        }
    }
}

}  // namespace

extern "C" void tb322fc_power_start(void)
{
    uint32_t level = 0;
    if (!PE_parse_boot_argn("tb322fc-power", &level, sizeof(level))) {
        PE_parse_boot_argn("piano-power", &level, sizeof(level));
    }
    if (!level) {
        return;
    }
    if (__atomic_exchange_n(&gPowerStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(powerWorker, (void *)(uintptr_t)level, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB322FC Power: worker started (level=%u)\n", level);
    } else {
        printf("TB322FC Power: worker start failed\n");
    }
}
