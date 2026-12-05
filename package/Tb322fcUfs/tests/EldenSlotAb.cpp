// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../EldenSlotAb.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

static void put32(uint8_t *p, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (i * 8));
}

static void put64(uint8_t *p, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (i * 8));
}

struct Lun4GptFixture {
  uint64_t entriesLba = 2;
  uint32_t entryCount = 64;
  uint32_t entrySize = 128;
  bool failHeader = false;
  bool badSignature = false;
  mutable unsigned reads = 0;

  std::array<uint8_t, 4096> hdr{};
  std::vector<uint8_t> entries;

  void reset(uint32_t count = 64, uint64_t entLba = 2) {
    entriesLba = entLba;
    entryCount = count;
    entrySize = 128;
    failHeader = false;
    badSignature = false;
    reads = 0;
    const uint32_t blocks = (count * entrySize + 4095u) / 4096u;
    entries.assign(size_t(blocks) * 4096u, 0);
    hdr.fill(0);
    std::memcpy(hdr.data(), "EFI PART", 8);
    put32(hdr.data() + 8, 0x00010000u);
    put32(hdr.data() + 12, 92u);
    put64(hdr.data() + 72, entriesLba);
    put32(hdr.data() + 80, entryCount);
    put32(hdr.data() + 84, entrySize);
  }

  void setEntry(uint32_t index, uint64_t first, uint64_t last, uint64_t attrs, const char *name) {
    assert(index < entryCount);
    uint8_t *e = entries.data() + size_t(index) * entrySize;
    std::memset(e, 0, entrySize);
    e[0] = 0x11;
    e[16] = static_cast<uint8_t>(index + 1);
    put64(e + 32, first);
    put64(e + 40, last);
    put64(e + 48, attrs);
    const size_t n = std::strlen(name);
    for (size_t i = 0; i < n && i < 36; ++i) e[56 + 2 * i] = static_cast<uint8_t>(name[i]);
  }

  bool read4k(uint8_t lun, uint64_t lba, uint32_t blocks, void *dst) const {
    ++reads;
    if (lun != kEldenAbGptLun || blocks != 1u) return false;
    if (lba == 1u) {
      if (failHeader) return false;
      std::memcpy(dst, hdr.data(), 4096u);
      if (badSignature) static_cast<uint8_t *>(dst)[0] = 'X';
      return true;
    }
    if (lba >= entriesLba) {
      const uint64_t rel = lba - entriesLba;
      const uint64_t totalBlocks = entries.size() / 4096u;
      if (rel < totalBlocks) {
        std::memcpy(dst, entries.data() + size_t(rel) * 4096u, 4096u);
        return true;
      }
    }
    return false;
  }
};

struct PartEntry {
  uint32_t lun;
  uint64_t first;
  uint64_t blocks;
};

static void testSlotDetection() {
  uint8_t scratch[4096];
  Lun4GptFixture gpt;

  // Verify Qualcomm bit 50 == entry[54] & 0x04 bit-exact equivalence.
  constexpr uint64_t kAttrActive = (1ULL << 50) | (3ULL << 48) | (1ULL << 54);
  constexpr uint64_t kAttrInactive = (2ULL << 48) | (1ULL << 54);
  static_assert(((kAttrActive >> 48) & 0xffu) == 0x47u);
  static_assert((((kAttrActive >> 48) & 0xffu) & kEldenAbSlotActiveBit) == kEldenAbSlotActiveBit);
  static_assert((((kAttrInactive >> 48) & 0xffu) & kEldenAbSlotActiveBit) == 0u);

  // 1. Slot _a active, slot _b inactive -> 'a'.
  gpt.reset();
  gpt.setEntry(0, 100, 200, kAttrActive, "boot_a");
  gpt.setEntry(1, 300, 400, kAttrInactive, "boot_b");
  assert(eldenDetectActiveSlotFromGpt(
             [&](uint8_t lun, uint64_t lba, uint32_t blks, void *dst) { return gpt.read4k(lun, lba, blks, dst); },
             scratch) == 'a');

  // 2. Slot _b active, slot _a inactive -> 'b'.
  gpt.reset();
  gpt.setEntry(0, 100, 200, kAttrInactive, "boot_a");
  gpt.setEntry(1, 300, 400, kAttrActive, "boot_b");
  assert(eldenDetectActiveSlotFromGpt(
             [&](uint8_t lun, uint64_t lba, uint32_t blks, void *dst) { return gpt.read4k(lun, lba, blks, dst); },
             scratch) == 'b');

  // 3. boot_a and boot_b split across different 4 KiB GPT entry blocks (entry 3 vs entry 45).
  gpt.reset(96, 2);
  gpt.setEntry(3, 100, 200, 0ULL, "boot_a");
  gpt.setEntry(45, 300, 400, (1ULL << 50), "boot_b");
  assert(eldenDetectActiveSlotFromGpt(
             [&](uint8_t lun, uint64_t lba, uint32_t blks, void *dst) { return gpt.read4k(lun, lba, blks, dst); },
             scratch) == 'b');

  // 4. Both active -> safely defaults to 'a'.
  gpt.reset();
  gpt.setEntry(0, 100, 200, kAttrActive, "boot_a");
  gpt.setEntry(1, 300, 400, kAttrActive, "boot_b");
  assert(eldenDetectActiveSlotFromGpt(
             [&](uint8_t lun, uint64_t lba, uint32_t blks, void *dst) { return gpt.read4k(lun, lba, blks, dst); },
             scratch) == 'a');

  // 5. Neither active -> safely defaults to 'a'.
  gpt.reset();
  gpt.setEntry(0, 100, 200, kAttrInactive, "boot_a");
  gpt.setEntry(1, 300, 400, kAttrInactive, "boot_b");
  assert(eldenDetectActiveSlotFromGpt(
             [&](uint8_t lun, uint64_t lba, uint32_t blks, void *dst) { return gpt.read4k(lun, lba, blks, dst); },
             scratch) == 'a');

  // 6. Unreadable / bad signature LUN 4 GPT -> safely defaults to 'a'.
  gpt.reset();
  gpt.setEntry(1, 300, 400, kAttrActive, "boot_b");
  gpt.failHeader = true;
  assert(eldenDetectActiveSlotFromGpt(
             [&](uint8_t lun, uint64_t lba, uint32_t blks, void *dst) { return gpt.read4k(lun, lba, blks, dst); },
             scratch) == 'a');
  gpt.failHeader = false;
  gpt.badSignature = true;
  assert(eldenDetectActiveSlotFromGpt(
             [&](uint8_t lun, uint64_t lba, uint32_t blks, void *dst) { return gpt.read4k(lun, lba, blks, dst); },
             scratch) == 'a');
}

static void testAbLookupAndFallback() {
  std::map<std::string, PartEntry> table = {
      {"modem_a", {4u, 1000u, 8192u}},
      {"modem_b", {4u, 90000u, 8192u}},
      {"bluetooth_a", {4u, 20000u, 2048u}},
      {"bluetooth_b", {4u, 110000u, 2048u}},
  };
  std::vector<std::string> probeOrder;
  auto finder = [&](const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) -> int {
    probeOrder.emplace_back(name);
    auto it = table.find(name);
    if (it == table.end()) return 0;
    *lun = it->second.lun;
    *first = it->second.first;
    *blocks = it->second.blocks;
    return 1;
  };

  uint32_t lun = 0;
  uint64_t first = 0, blocks = 0;
  char chosen = 0;

  // 1. Active slot _a picks modem_a first without touching modem_b.
  probeOrder.clear();
  assert(eldenFindAbPartition("modem", 'a', finder, &lun, &first, &blocks, &chosen) == 1);
  assert(chosen == 'a' && lun == 4u && first == 1000u && blocks == 8192u);
  assert(probeOrder.size() == 1u && probeOrder[0] == "modem_a");

  // 2. Active slot _b picks modem_b first without touching modem_a.
  probeOrder.clear();
  assert(eldenFindAbPartition("modem", 'b', finder, &lun, &first, &blocks, &chosen) == 1);
  assert(chosen == 'b' && lun == 4u && first == 90000u && blocks == 8192u);
  assert(probeOrder.size() == 1u && probeOrder[0] == "modem_b");

  // 3. Fallback _b -> _a when modem_b is absent.
  table.erase("modem_b");
  probeOrder.clear();
  assert(eldenFindAbPartition("modem", 'b', finder, &lun, &first, &blocks, &chosen) == 1);
  assert(chosen == 'a' && lun == 4u && first == 1000u && blocks == 8192u);
  assert(probeOrder.size() == 2u && probeOrder[0] == "modem_b" && probeOrder[1] == "modem_a");

  // 4. Fallback _a -> _b when bluetooth_a is absent.
  table.erase("bluetooth_a");
  probeOrder.clear();
  assert(eldenFindAbPartition("bluetooth", 'a', finder, &lun, &first, &blocks, &chosen) == 1);
  assert(chosen == 'b' && lun == 4u && first == 110000u && blocks == 2048u);
  assert(probeOrder.size() == 2u && probeOrder[0] == "bluetooth_a" && probeOrder[1] == "bluetooth_b");

  // 5. Missing both slots -> returns 0 after probing both in active-first order.
  probeOrder.clear();
  assert(eldenFindAbPartition("dsp", 'b', finder, &lun, &first, &blocks, &chosen) == 0);
  assert(probeOrder.size() == 2u && probeOrder[0] == "dsp_b" && probeOrder[1] == "dsp_a");

  // 6. Invalid / oversized inputs rejected safely.
  assert(eldenFindAbPartition(nullptr, 'a', finder, &lun, &first, &blocks) == 0);
  assert(eldenFindAbPartition("", 'a', finder, &lun, &first, &blocks) == 0);
  assert(eldenFindAbPartition("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 'a', finder, &lun, &first, &blocks) == 0);
}

}  // namespace

int main() {
  testSlotDetection();
  testAbLookupAndFallback();
  std::puts("EldenSlotAb: PASS (slot _a, slot _b, cross-block GPT, tie/corrupt fallback, A/B lookup + fallback)");
  return 0;
}
