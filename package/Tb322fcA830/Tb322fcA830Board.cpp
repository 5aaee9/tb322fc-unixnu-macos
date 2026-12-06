// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) Adreno 830 board integration: populates Adreno830Board from
// elden.dtb-verified hardware constants + SHA-256-pinned firmware and bridges
// tb322fc-a830-* boot-args and status/event logging.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "Adreno830Board.h"
#include "Adreno830Status.h"
#include "Sm8750SocInfo.h"
#include "Tb322fcA830.h"
#include "Tb322fcGpuFirmwarePins.h"
#include "Tb322fcGpuInputs.h"
#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoScmLock.h>
#include <PianoSpmi.h>

extern "C" const uint8_t native_adreno_firmware_image[];
extern "C" const uint8_t native_adreno_sqe_firmware_image[];
extern "C" const uint8_t native_adreno_aqe_firmware_image[];
extern "C" const uint8_t native_adreno_zap_image[];
extern "C" const uint64_t native_adreno_firmware_image_size;
extern "C" const uint64_t native_adreno_sqe_firmware_image_size;
extern "C" const uint64_t native_adreno_aqe_firmware_image_size;
extern "C" const uint64_t native_adreno_zap_image_size;

namespace {

Adreno830Board gBoard;
unsigned gRunLevel = 0;
uint32_t gTraceEnabled = 0;
uint32_t gHangMs = 0;
uint32_t gEventLogged = 0;
char gLastRow0[Adreno830StatusRowBytes] = {};
char gLastRow3[Adreno830StatusRowBytes] = {};

static_assert(TB322FC_GPU_IRQ_SMMU_CB_COUNT == 4 &&
                  TB322FC_GPU_DDR_KBPS_COUNT <= 255 &&
                  TB322FC_GPU_CNOC_LEVELS_COUNT == 2 &&
                  TB322FC_GPU_GMU_KHZ_COUNT == 2 &&
                  TB322FC_GPU_GMU_VLVL_COUNT == 2 &&
                  TB322FC_GPU_BIN_COUNT == Adreno830BinCount &&
                  TB322FC_GPU_WINDOW_LLCC_COUNT == Adreno830LlccWindows,
              "TB322FC GPU table sizes must match Adreno830Board");

const uint32_t kDdrKbps[] = TB322FC_GPU_DDR_KBPS;
const Adreno830Level kBin0[] = TB322FC_GPU_BIN0_LEVELS;
const Adreno830Level kBin1[] = TB322FC_GPU_BIN1_LEVELS;
const Adreno830Level kBin2[] = TB322FC_GPU_BIN2_LEVELS;
const Adreno830Level kBin3[] = TB322FC_GPU_BIN3_LEVELS;
const Adreno830Level kBin4[] = TB322FC_GPU_BIN4_LEVELS;
const Adreno830Level kBin5[] = TB322FC_GPU_BIN5_LEVELS;
const Adreno830Level *const kBinLevels[Adreno830BinCount] = {kBin0, kBin1, kBin2, kBin3, kBin4, kBin5};
const uint8_t kBinCounts[Adreno830BinCount] = {
    TB322FC_GPU_BIN0_COUNT, TB322FC_GPU_BIN1_COUNT, TB322FC_GPU_BIN2_COUNT,
    TB322FC_GPU_BIN3_COUNT, TB322FC_GPU_BIN4_COUNT, TB322FC_GPU_BIN5_COUNT,
};
const uint32_t kSocIds[] = TB322FC_GPU_SOC_IDS;

Adreno830Firmware makeFirmware(const uint8_t *bytes, uint64_t length, const uint8_t (&pin)[32])
{
    Adreno830Firmware fw = {bytes, length, {}};
    for (unsigned i = 0; i < 32; ++i) {
        fw.sha256[i] = pin[i];
    }
    return fw;
}

uint32_t defaultPoolMib(uint64_t ramBytes)
{
    /* On 8 GiB owned window, 1024 MiB pool leaves generous wired headroom for XNU, APFS,
     * WindowServer, and 4 KiB paged GPU allocations above the pool. */
    uint64_t mib = (ramBytes >> 20) / 8;
    if (mib < 512) {
        mib = 512;
    }
    if (mib > 1024) {
        mib = 1024;
    }
    return (uint32_t)mib;
}

void fillBoard(Adreno830Board *b)
{
    *b = {};
    b->magic = Adreno830BoardMagic;
    b->version = Adreno830BoardVersion;
    b->gpu = TB322FC_GPU_WINDOW_GPU;
    b->rscc = TB322FC_GPU_WINDOW_RSCC;
    b->cx_dbgc = TB322FC_GPU_WINDOW_CX_DBGC;
    b->cx_misc = TB322FC_GPU_WINDOW_CX_MISC;
    b->gmu = TB322FC_GPU_WINDOW_GMU;
    b->gmu_ao = TB322FC_GPU_WINDOW_GMU_AO;
    b->gpucc = TB322FC_GPU_WINDOW_GPUCC;
    b->gcc = TB322FC_GPU_WINDOW_GCC;
    b->smmu = TB322FC_GPU_WINDOW_SMMU;
    b->cmd_db = TB322FC_GPU_WINDOW_CMD_DB;
    b->smem = TB322FC_GPU_WINDOW_SMEM;
    b->zap = TB322FC_GPU_WINDOW_ZAP;
    b->qfprom = TB322FC_GPU_WINDOW_QFPROM;
    b->rsc_drv2 = TB322FC_GPU_WINDOW_RSC_DRV2;
    b->aoss_msgram = TB322FC_GPU_WINDOW_AOSS_MSGRAM;
    b->ipcc = TB322FC_GPU_WINDOW_IPCC;
    b->tsens_tm = TB322FC_GPU_WINDOW_TSENS_TM;

    const Adreno830Window llcc[] = TB322FC_GPU_WINDOW_LLCC;
    for (unsigned i = 0; i < Adreno830LlccWindows; ++i) {
        b->llcc[i] = llcc[i];
    }

    b->chip_id = TB322FC_GPU_CHIP_ID;
    b->soc_id = TB322FC_GPU_SOC_ID;
    b->irq_gpu = TB322FC_GPU_IRQ_GPU;
    b->irq_cx_host = TB322FC_GPU_IRQ_CX_HOST;
    b->irq_hfi = TB322FC_GPU_IRQ_HFI;
    b->irq_gmu = TB322FC_GPU_IRQ_GMU;
    b->irq_smmu_global = TB322FC_GPU_IRQ_SMMU_GLOBAL;
    const uint32_t banks[] = TB322FC_GPU_IRQ_SMMU_CB;
    for (unsigned i = 0; i < 4; ++i) {
        b->irq_smmu_cb[i] = banks[i];
    }
    b->irq_scm_waitq = TB322FC_GPU_IRQ_SCM_WAITQ;

    b->sid_gpu = TB322FC_GPU_SID_GPU;
    b->sid_lpac = TB322FC_GPU_SID_LPAC;
    b->sid_gmu = TB322FC_GPU_SID_GMU;
    b->slot_gpu = 0;
    b->slot_lpac = 3;
    b->slot_gmu = 1;
    b->cb_gpu = 0;
    b->cb_gmu = 2;
    b->smmu_actlr = TB322FC_GPU_SMMU_ACTLR;
    b->pool_mib = defaultPoolMib(max_mem);

    b->qfprom_speedbin_offset = TB322FC_GPU_QFPROM_SPEEDBIN_OFFSET;
    b->speedbin_bits = TB322FC_GPU_SPEEDBIN_BITS;
    const uint32_t speed[] = TB322FC_GPU_BIN_SPEED;
    const uint32_t skuCount[] = TB322FC_GPU_BIN_SKU_COUNT;
    const uint32_t sku[][Adreno830BinSkus] = TB322FC_GPU_BIN_SKU;
    const uint32_t initial[] = TB322FC_GPU_BIN_INITIAL;
    for (unsigned i = 0; i < Adreno830BinCount; ++i) {
        b->levels[i] = kBinLevels[i];
        b->level_count[i] = kBinCounts[i];
        b->initial_level[i] = uint8_t(initial[i]);
        b->bin_speed[i] = speed[i];
        b->bin_sku_count[i] = skuCount[i];
        for (unsigned k = 0; k < Adreno830BinSkus; ++k) {
            b->bin_sku[i][k] = sku[i][k];
        }
    }
    b->common_level_count = TB322FC_GPU_COMMON_LEVEL_COUNT;
    b->ddr_kbps = kDdrKbps;
    b->ddr_levels = uint8_t(TB322FC_GPU_DDR_KBPS_COUNT);

    const uint32_t cnoc[] = TB322FC_GPU_CNOC_LEVELS;
    const uint32_t gmuKhz[] = TB322FC_GPU_GMU_KHZ;
    const uint32_t gmuVlvl[] = TB322FC_GPU_GMU_VLVL;
    for (unsigned i = 0; i < 2; ++i) {
        b->cnoc_levels[i] = cnoc[i];
        b->gmu_khz[i] = gmuKhz[i];
        b->gmu_vlvl[i] = gmuVlvl[i];
    }

    b->ubwc_mode = TB322FC_GPU_UBWC_MODE;
    b->min_access_length = TB322FC_GPU_MIN_ACCESS_LENGTH;
    b->highest_bank_bit = 16;

    b->gmu_fw = makeFirmware(native_adreno_firmware_image, native_adreno_firmware_image_size, TB322FC_GPU_FW_GMU_SHA256);
    b->sqe_fw = makeFirmware(native_adreno_sqe_firmware_image, native_adreno_sqe_firmware_image_size, TB322FC_GPU_FW_SQE_SHA256);
    b->aqe_fw = makeFirmware(native_adreno_aqe_firmware_image, native_adreno_aqe_firmware_image_size, TB322FC_GPU_FW_AQE_SHA256);
    b->zap_fw = makeFirmware(native_adreno_zap_image, native_adreno_zap_image_size, TB322FC_GPU_FW_ZAP_SHA256);
}

bool bootArgument(void *, const char *name, uint32_t *value)
{
    char mapped[64];
    if (!strncmp(name, "pagani-gpu-", 11)) {
        snprintf(mapped, sizeof(mapped), "tb322fc-a830-%s", name + 11);
        name = mapped;
    } else if (!strncmp(name, "pagani-", 7)) {
        snprintf(mapped, sizeof(mapped), "tb322fc-%s", name + 7);
        name = mapped;
    }

    if (gRunLevel < 2 && !strcmp(name, "tb322fc-a830-stop")) {
        *value = 0;
        return true;
    }
    if (PE_parse_boot_argn(name, value, sizeof(*value))) {
        return true;
    }
    if (!strcmp(name, "tb322fc-a830-trace")) {
        *value = gTraceEnabled;
        return true;
    }
    if (gRunLevel >= 2 && !strcmp(name, "tb322fc-a830-status")) {
        *value = 2;
        return true;
    }
    return false;
}

int socRead(void *context, uint32_t offset, uint32_t *value)
{
    const Adreno830Window smem = TB322FC_GPU_WINDOW_SMEM;
    if ((offset & 3) || uint64_t(offset) + 4 > smem.bytes) {
        return 1;
    }
    *value = *reinterpret_cast<volatile const uint32_t *>(static_cast<volatile uint8_t *>(context) + offset);
    return 0;
}

uint32_t measuredSocId(uint32_t *found)
{
    *found = 0;
    const Adreno830Window smem = TB322FC_GPU_WINDOW_SMEM;
    IODeviceMemory *memory = IODeviceMemory::withRange(smem.phys, smem.bytes);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) {
        memory->release();
    }
    if (!map) {
        return TB322FC_GPU_SOC_ID;
    }
    Sm8750SocInfoIo io = {reinterpret_cast<void *>(map->getVirtualAddress()), socRead};
    Sm8750SocInfo info = {};
    const Sm8750SocInfoStatus status = Sm8750SocInfoRead(&io, &info);
    map->release();
    if (status != Sm8750SocInfoOk) {
        return TB322FC_GPU_SOC_ID;
    }
    *found = info.id;
    for (uint32_t id : kSocIds) {
        if (info.id == id) {
            return id;
        }
    }
    return TB322FC_GPU_SOC_ID;
}

bool containsTag(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) {
        return false;
    }
    const size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        if (strncmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

}  // namespace

extern "C" void boot_progress_gpu_rows(const char (*rows)[Adreno830StatusRowBytes], unsigned count)
{
    if (!rows || !count) {
        return;
    }
    const char *row3 = (count > 3) ? rows[3] : "";
    if (strncmp(gLastRow0, rows[0], sizeof(gLastRow0)) == 0 &&
        strncmp(gLastRow3, row3, sizeof(gLastRow3)) == 0) {
        return;
    }
    strlcpy(gLastRow0, rows[0], sizeof(gLastRow0));
    strlcpy(gLastRow3, row3, sizeof(gLastRow3));
    printf("TB322FC A830: %s\n", rows[0]);
    if (count > 1 && (containsTag(rows[0], "FAIL") || containsTag(rows[0], "RUN"))) {
        for (unsigned i = 1; i < count && i < 4; ++i) {
            if (rows[i][0]) {
                printf("TB322FC A830:   %s\n", rows[i]);
            }
        }
    }
}

extern "C" void boot_progress_gpu_event(const char *line)
{
    if (!line || !line[0]) {
        return;
    }
    if (__atomic_fetch_add(&gEventLogged, 1u, __ATOMIC_RELAXED) < 160u) {
        printf("TB322FC A830: gpu %s\n", line);
    }
}

extern "C" void boot_progress_trace(const char *line)
{
    if (!line || !line[0] || !__atomic_load_n(&gTraceEnabled, __ATOMIC_RELAXED)) {
        return;
    }
    printf("TB322FC A830: t %s\n", line);
}

extern "C" int boot_progress_trace_enabled(void)
{
    return __atomic_load_n(&gTraceEnabled, __ATOMIC_RELAXED) ? 1 : 0;
}

extern "C" uint32_t adreno830_board_hang_ms(void)
{
    return __atomic_load_n(&gHangMs, __ATOMIC_RELAXED);
}

extern "C" bool adreno830_qualification_log_ready(void)
{
    return false;
}

/* Single strong SM8750 cross-driver synchronization words (shared by A830, Power/ADSP, Wifi, UsbHost, BT). */
extern "C" {
volatile uint32_t sm8750_scm_owner = 0;
volatile uint32_t piano_wcn_rails_state = 0;
volatile uint32_t piano_wcn_pmu_owner = 0;
volatile uint32_t piano_mm_votes_owner = 0;
volatile uint32_t piano_mm_votes[32] = {};
PianoSpmiWords piano_spmi_words = {};
void piano_a830_llcc_island4_run(bool) {}
void piano_a830_llcc_audit_wait(bool) {}
bool piano_a830_llcc_island_ready(void) { return false; }
}

namespace {
PIANO_SCM_KERNEL_LOCK(gTb322fcScmLock, PianoScmTagA830, "Tb322fcA830");
}  // namespace

extern "C" void adreno830_board_scm_hold(int take)
{
    if (take) {
        piano_scm_kernel_take(&gTb322fcScmLock);
    } else {
        piano_scm_kernel_give(&gTb322fcScmLock);
    }
}

extern "C" IOReturn tb322fc_a830_board_start(unsigned level)
{
    static uint32_t started = 0;
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL)) {
        return kIOReturnBusy;
    }
    gRunLevel = level;

    uint32_t trace = 0;
    if (PE_parse_boot_argn("tb322fc-a830-trace", &trace, sizeof(trace))) {
        __atomic_store_n(&gTraceEnabled, trace ? 1u : 0u, __ATOMIC_RELEASE);
    }
    uint32_t hangMs = 0;
    if (PE_parse_boot_argn("tb322fc-a830-hang-ms", &hangMs, sizeof(hangMs))) {
        if (hangMs >= 1000u && hangMs <= 60000u) {
            __atomic_store_n(&gHangMs, hangMs, __ATOMIC_RELEASE);
        }
    }

    fillBoard(&gBoard);
    uint32_t smemId = 0;
    gBoard.soc_id = measuredSocId(&smemId);
    Adreno830ParseKnobs(&gBoard, bootArgument, nullptr);

    printf("TB322FC A830: soc smem=%u board=%u (DT %s) pool=%u MiB ram=%llu MiB fw=%llu/%llu/%llu/%llu\n",
           smemId, gBoard.soc_id, TB322FC_GPU_SOC_IDS_TEXT, gBoard.pool_mib,
           (unsigned long long)(max_mem >> 20),
           (unsigned long long)gBoard.gmu_fw.length,
           (unsigned long long)gBoard.sqe_fw.length,
           (unsigned long long)gBoard.aqe_fw.length,
           (unsigned long long)gBoard.zap_fw.length);
    printf("TB322FC A830: knobs stop=%d status=%u profile=%u trace=%u irq=%u dcvs=%u va=%u maxlevel=%u\n",
           int(gBoard.knobs.stop), gBoard.knobs.status, gBoard.knobs.profile, gBoard.knobs.trace,
           gBoard.knobs.irq, gBoard.knobs.dcvs, gBoard.knobs.va, gBoard.knobs.maxlevel);

    const IOReturn rc = adreno830_start(&gBoard);
    printf("TB322FC A830: adreno830_start returned %#x\n", rc);
    return rc;
}
