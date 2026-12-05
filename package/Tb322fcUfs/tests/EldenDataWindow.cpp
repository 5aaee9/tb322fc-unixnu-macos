// SPDX-License-Identifier: BSD-2-Clause-Patent
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/sha.h>
#include "../EldenDataWindow.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <vector>

namespace {

static void put32(uint8_t *p, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (i * 8));
}

static void put64(uint8_t *p, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (i * 8));
}

static void write10(uint8_t (&cdb)[10], uint32_t lba, uint16_t blocks, uint8_t flags = 0x08) {
  std::memset(cdb, 0, sizeof(cdb));
  cdb[0] = 0x2a;
  cdb[1] = flags;
  for (unsigned i = 0; i < 4; ++i) cdb[2 + i] = static_cast<uint8_t>(lba >> (24 - 8 * i));
  cdb[7] = static_cast<uint8_t>(blocks >> 8);
  cdb[8] = static_cast<uint8_t>(blocks);
}

static uint64_t overlayWindowBlocks(uint64_t pages) {
  return 1 + ((pages + 32767ULL) / 32768ULL) + pages;
}

static void hostSha256(const void *data, size_t bytes, uint8_t out[32]) {
  SHA256(static_cast<const unsigned char *>(data), bytes, out);
}

// Sparse 4K-block LUN 0 fixture modeling Dual-GPT + SHNGROOT for arbitrary capacities (256 GB / 512 GB / 1 TB).
struct DiskFixture {
  uint64_t lunLastLba = 0;
  uint64_t firstUsable = 0;
  uint64_t lastUsable = 0;
  uint64_t priEntriesLba = 2;
  uint64_t bakEntriesLba = 0;
  uint32_t entryCount = 128;
  uint32_t entryBlocks = 4;
  uint64_t userdataFirst = 0;
  uint64_t userdataLast = 0;
  uint64_t imageBytes = 0;
  uint32_t manifestVersion = 2;
  bool failRead = false;
  uint64_t failLba = UINT64_MAX;

  std::array<uint8_t, 4096> priHdr{};
  std::array<uint8_t, 4096> bakHdr{};
  std::vector<uint8_t> priEntries;
  std::vector<uint8_t> bakEntries;
  std::array<uint8_t, 4096> manifest{};
  EldenStoreIdentitySpec spec{};

  void setEntry(std::vector<uint8_t> &arr, uint32_t index, uint8_t typeTag, uint8_t uniqTag,
                uint64_t first, uint64_t last, const char *name) {
    uint8_t *e = arr.data() + size_t(index) * kEldenGptEntrySize;
    std::memset(e, 0, kEldenGptEntrySize);
    e[0] = typeTag;
    e[15] = 0x55;
    e[16] = uniqTag;
    e[31] = 0xaa;
    put64(e + 32, first);
    put64(e + 40, last);
    const size_t n = std::strlen(name);
    for (size_t i = 0; i < n && i < 35; ++i) e[56 + 2 * i] = static_cast<uint8_t>(name[i]);
  }

  void build(uint64_t lastLba, uint64_t udFirst, uint64_t udLast, uint64_t imgBytes,
             uint32_t count, uint64_t bakEntLba, uint8_t guidSeed, uint32_t ver = 2) {
    lunLastLba = lastLba;
    userdataFirst = udFirst;
    userdataLast = udLast;
    imageBytes = imgBytes;
    entryCount = count;
    entryBlocks = (count * kEldenGptEntrySize + 4095U) / 4096U;
    priEntriesLba = 2;
    bakEntriesLba = bakEntLba;
    firstUsable = 6;
    lastUsable = udLast;
    manifestVersion = ver;
    failRead = false;
    failLba = UINT64_MAX;

    priEntries.assign(size_t(entryBlocks) * 4096U, 0);
    // Realistic Android LUN 0 partitions before userdata (never overlapping userdata).
    setEntry(priEntries, 0, 1, 1, 6, 37, "ssd");
    setEntry(priEntries, 1, 2, 2, 38, 8229, "persist");
    setEntry(priEntries, 2, 3, 3, 8230, 16421, "misc");
    setEntry(priEntries, 3, 4, 4, 16422, udFirst - 1, "super");
    setEntry(priEntries, 15, 5, 16, udFirst, udLast, "userdata");
    bakEntries = priEntries;

    priHdr.fill(0);
    std::memcpy(priHdr.data(), "EFI PART", 8);
    put32(priHdr.data() + 8, 0x00010000U);
    put32(priHdr.data() + 12, kEldenGptHeaderSize);
    put64(priHdr.data() + 24, 1);
    put64(priHdr.data() + 32, lunLastLba);
    put64(priHdr.data() + 40, firstUsable);
    put64(priHdr.data() + 48, lastUsable);
    for (unsigned i = 0; i < 16; ++i) priHdr[56 + i] = static_cast<uint8_t>(guidSeed + i * 7);
    put64(priHdr.data() + 72, priEntriesLba);
    put32(priHdr.data() + 80, entryCount);
    put32(priHdr.data() + 84, kEldenGptEntrySize);

    bakHdr = priHdr;
    put64(bakHdr.data() + 24, lunLastLba);
    put64(bakHdr.data() + 32, 1);
    put64(bakHdr.data() + 72, bakEntriesLba);

    manifest.fill(0);
    std::memcpy(manifest.data(), "SHNGROOT", 8);
    put32(manifest.data() + 8, manifestVersion);
    put32(manifest.data() + 12, manifestVersion == 2 ? 4 : 2);
    put64(manifest.data() + 16, imageBytes);
    auto setWin = [&](unsigned idx, const char *name, uint64_t off, uint64_t sz, uint32_t bs, uint32_t flags) {
      uint8_t *e = manifest.data() + 24 + idx * 128;
      std::strcpy(reinterpret_cast<char *>(e), name);
      put64(e + 32, off);
      put64(e + 40, sz);
      put32(e + 48, bs);
      put32(e + 52, flags);
    };
    setWin(0, "OS", 4096, 8192, 512, 1);
    setWin(1, "SystemOS", 16384, 8192, 512, 1);
    if (manifestVersion == 2) {
      setWin(2, "OS.vroot", 28672, 4096, 4096, 3);
      setWin(3, "SystemOS.vroot", 32768, 4096, 4096, 3);
    }

    rehash();
  }

  void rehash(bool syncSpec = true) {
    const uint32_t priEntCrc = eldenCrc32(priEntries.data(), entryCount * kEldenGptEntrySize);
    const uint32_t bakEntCrc = eldenCrc32(bakEntries.data(), entryCount * kEldenGptEntrySize);
    put32(priHdr.data() + 88, priEntCrc);
    put32(priHdr.data() + 16, eldenCrc32(priHdr.data(), kEldenGptHeaderSize, true));
    put32(bakHdr.data() + 88, bakEntCrc);
    put32(bakHdr.data() + 16, eldenCrc32(bakHdr.data(), kEldenGptHeaderSize, true));
    hostSha256(manifest.data(), 4064, manifest.data() + 4064);
    if (syncSpec) {
      spec = {
          0,
          lunLastLba,
          userdataFirst,
          userdataLast,
          imageBytes,
          priEntriesLba,
          eldenLe32(priHdr.data() + 16),
          priEntCrc,
          entryCount,
          "userdata",
      };
    }
  }

  bool read(uint8_t lun, uint64_t lba, uint32_t blocks, void *dst) const {
    if (failRead || lun != 0 || lba == failLba) return false;
    if (lba == 1 && blocks == 1) {
      std::memcpy(dst, priHdr.data(), 4096);
      return true;
    }
    if (lba == lunLastLba && blocks == 1) {
      std::memcpy(dst, bakHdr.data(), 4096);
      return true;
    }
    if (lba == priEntriesLba && blocks == entryBlocks) {
      std::memcpy(dst, priEntries.data(), size_t(blocks) * 4096U);
      return true;
    }
    if (lba == bakEntriesLba && blocks == entryBlocks) {
      std::memcpy(dst, bakEntries.data(), size_t(blocks) * 4096U);
      return true;
    }
    if (lba == userdataFirst && blocks == 1) {
      std::memcpy(dst, manifest.data(), 4096);
      return true;
    }
    return false;
  }

  bool verify(const char **why = nullptr) const {
    std::vector<uint8_t> scratch(kEldenVerifyScratchBytes, 0);
    return eldenVerifyStoreIdentity(
        spec,
        [this](uint8_t lun, uint64_t lba, uint32_t blocks, void *dst) { return read(lun, lba, blocks, dst); },
        hostSha256, scratch.data(), scratch.size(), why);
  }
};

static void testWriteGate(uint64_t winFirst, uint64_t winBlocks) {
  const uint64_t winEnd = winFirst + winBlocks;
  uint8_t cdb[10] = {};

  // First block in window: accepted only when open, LUN 0, FUA 0x08, direction 1, exact byte length.
  write10(cdb, static_cast<uint32_t>(winFirst), 1);
  assert(eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  assert(!eldenDataWriteCommand(false, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 1, cdb, 10, 1, 4096));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 8192));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 2, 4096));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 0, 4096));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 6, 1, 4096));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, nullptr, 10, 1, 4096));
  assert(!eldenDataWriteCommand(true, winFirst, 0, 0, cdb, 10, 1, 4096));

  // Multi-block inside window.
  write10(cdb, static_cast<uint32_t>(winFirst + 7), 16);
  assert(eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 16 * 4096));

  // Last block in window: accepted for 1 block, rejected for 2 blocks (straddling upper edge).
  write10(cdb, static_cast<uint32_t>(winEnd - 1), 1);
  assert(eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  write10(cdb, static_cast<uint32_t>(winEnd - 1), 2);
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 8192));

  // Just past upper edge & just before lower edge (and straddling lower edge): rejected.
  write10(cdb, static_cast<uint32_t>(winEnd), 1);
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  write10(cdb, static_cast<uint32_t>(winFirst - 1), 1);
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  write10(cdb, static_cast<uint32_t>(winFirst - 1), 2);
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 8192));

  // Zero blocks in CDB: rejected.
  write10(cdb, static_cast<uint32_t>(winFirst), 0);
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 0));

  // Non-FUA flags (0x00, DPO 0x10, DPO+FUA 0x18), non-zero cdb[6]/cdb[9], disallowed opcodes: rejected.
  for (uint8_t badFlags : {uint8_t(0x00), uint8_t(0x10), uint8_t(0x18), uint8_t(0x04)}) {
    write10(cdb, static_cast<uint32_t>(winFirst), 1, badFlags);
    assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  }
  write10(cdb, static_cast<uint32_t>(winFirst), 1);
  cdb[6] = 1;
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  write10(cdb, static_cast<uint32_t>(winFirst), 1);
  cdb[9] = 1;
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  for (uint8_t badOp : {uint8_t(0x42), uint8_t(0x2e), uint8_t(0x8a), uint8_t(0x3b)}) {
    write10(cdb, static_cast<uint32_t>(winFirst), 1);
    cdb[0] = badOp;
    assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 4096));
  }

  // SYNCHRONIZE CACHE(10) (0x35): accepted only when open, LUN 0, all remaining bytes 0, direction 0, bytes 0.
  std::memset(cdb, 0, sizeof(cdb));
  cdb[0] = 0x35;
  assert(eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 0, 0));
  assert(!eldenDataWriteCommand(false, winFirst, winBlocks, 0, cdb, 10, 0, 0));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 1, cdb, 10, 0, 0));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 1, 0));
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 0, 4096));
  cdb[1] = 2;
  assert(!eldenDataWriteCommand(true, winFirst, winBlocks, 0, cdb, 10, 0, 0));
}

}  // namespace

int main() {
  // 0. IEEE 802.3 CRC32 standard test vector.
  assert(eldenCrc32(reinterpret_cast<const uint8_t *>("123456789"), 9) == 0xcbf43926U);

  // 1. reference 1 TB layout: MUST compute bit-exact first == 10017666, blocks == 238820473.
  {
    constexpr uint64_t k1TbLunLast = 248838143ULL;
    constexpr uint64_t k1TbUdFirst = 5972392ULL;
    constexpr uint64_t k1TbUdLast = 248838138ULL;  // userdataEnd = 248838139
    constexpr uint64_t k1TbRootBytes = 16256073728ULL;
    constexpr uint64_t k1TbDataPages = 911ULL * 1024 * 1024 / 4;
    const uint64_t reqBlocks = overlayWindowBlocks(k1TbDataPages);
    assert(reqBlocks == 238820473ULL);

    EldenDataWindow win{};
    const char *why = nullptr;
    assert(eldenComputeDataWindow(k1TbUdFirst, k1TbUdLast, k1TbRootBytes, 0, reqBlocks, &win, &why));
    assert(!win.verified);
    assert(win.first == 10017666ULL);
    assert(win.blocks == 238820473ULL);
    assert(win.first + win.blocks == 248838139ULL);

    // Test both 128-entry full 4-block array and 32-entry Qualcomm 4-sector backup reservation at LBA 248838139.
    for (uint32_t count : {128U, 32U}) {
      DiskFixture disk;
      disk.build(k1TbLunLast, k1TbUdFirst, k1TbUdLast, k1TbRootBytes, count, 248838139ULL, 0x11, 2);
      assert(disk.verify(&why));
    }
    win.verified = true;
    assert(eldenDataWindowMatches(win, 10017666ULL, 238820473ULL));
    assert(!eldenDataWindowMatches(win, 10017665ULL, 238820474ULL));
    assert(!eldenDataWindowMatches(win, 10017666ULL, 238820474ULL));
    testWriteGate(win.first, win.blocks);
  }

  // 2. 256 GB TB322FC layout (with both log-reserve=0 and default log-reserve=1024 MiB).
  {
    constexpr uint64_t k256GbLunLast = 60900000ULL;
    constexpr uint64_t k256GbUdFirst = 5972392ULL;
    constexpr uint64_t k256GbUdLast = 60899995ULL;
    constexpr uint64_t k256GbRootBytes = 16ULL * 1024 * 1024 * 1024;  // 16 GiB = 4,194,304 blocks
    constexpr uint64_t k256GbDataPages = 180ULL * 1024 * 1024 / 4;
    const uint64_t reqBlocks = overlayWindowBlocks(k256GbDataPages);

    DiskFixture disk;
    disk.build(k256GbLunLast, k256GbUdFirst, k256GbUdLast, k256GbRootBytes, 128, k256GbLunLast - 4, 0x22, 2);
    const char *why = nullptr;
    assert(disk.verify(&why));

    EldenDataWindow win0{};
    assert(eldenComputeDataWindow(k256GbUdFirst, k256GbUdLast, k256GbRootBytes, 0, reqBlocks, &win0, &why));
    assert(win0.first == (k256GbUdLast + 1) - reqBlocks);
    assert(win0.first + win0.blocks == k256GbUdLast + 1);
    assert(win0.first >= k256GbUdFirst + (k256GbRootBytes / 4096) + kEldenDataRootGuardBlocks);
    testWriteGate(win0.first, win0.blocks);

    // Reject old hardcoded 1 TB LBA 10017666 on a 256 GB unit (lies inside SHNGROOT on this 256 GB unit!).
    uint8_t cdb[10] = {};
    write10(cdb, 10017666U, 1);
    assert(!eldenDataWriteCommand(true, win0.first, win0.blocks, 0, cdb, 10, 1, 4096));

    // Default 1024 MiB reserve (262144 blocks).
    constexpr uint64_t kReserve1GiB = 1024ULL * 256;
    EldenDataWindow winR{};
    assert(eldenComputeDataWindow(k256GbUdFirst, k256GbUdLast, k256GbRootBytes, kReserve1GiB, reqBlocks, &winR, &why));
    assert(winR.first == (k256GbUdLast + 1) - kReserve1GiB - reqBlocks);
    assert(winR.first + winR.blocks == k256GbUdLast + 1 - kReserve1GiB);
    testWriteGate(winR.first, winR.blocks);
  }

  // 3. 512 GB TB322FC layout (with standard sgdisk backup entries at lunLast - entryBlocks and SHNGROOT v1).
  {
    constexpr uint64_t k512GbLunLast = 123400000ULL;
    constexpr uint64_t k512GbUdFirst = 5972392ULL;
    constexpr uint64_t k512GbUdLast = 123399998ULL;
    constexpr uint64_t k512GbRootBytes = 16ULL * 1024 * 1024 * 1024;
    constexpr uint64_t k512GbDataPages = 420ULL * 1024 * 1024 / 4;
    const uint64_t reqBlocks = overlayWindowBlocks(k512GbDataPages);

    DiskFixture disk;
    disk.build(k512GbLunLast, k512GbUdFirst, k512GbUdLast, k512GbRootBytes, 32, k512GbLunLast - 1, 0x33, 1);
    const char *why = nullptr;
    assert(disk.verify(&why));

    EldenDataWindow win{};
    assert(eldenComputeDataWindow(k512GbUdFirst, k512GbUdLast, k512GbRootBytes, 0, reqBlocks, &win, &why));
    assert(win.first == (k512GbUdLast + 1) - reqBlocks);
    assert(win.first + win.blocks == k512GbUdLast + 1);
    testWriteGate(win.first, win.blocks);
  }

  // Helper to mutate a valid 512 GB fixture and assert eldenVerifyStoreIdentity rejects it.
  auto expectReject = [](const std::function<void(DiskFixture &)> &mutate, bool rehash = false, bool syncSpec = false) {
    DiskFixture disk;
    disk.build(123400000ULL, 5972392ULL, 123399995ULL, 16ULL * 1024 * 1024 * 1024, 128, 123399996ULL, 0x44, 2);
    assert(disk.verify());
    mutate(disk);
    if (rehash) disk.rehash(syncSpec);
    const char *why = nullptr;
    assert(!disk.verify(&why));
    assert(why && *why);
  };

  // 4. Corrupted primary GPT CRC, signature, revision, HeaderSize != 92, primary entries CRC.
  expectReject([](DiskFixture &d) { d.priHdr[16] ^= 1; });
  expectReject([](DiskFixture &d) { d.priHdr[0] ^= 1; });
  expectReject([](DiskFixture &d) { put32(d.priHdr.data() + 12, 96); }, true, true);
  expectReject([](DiskFixture &d) { put32(d.priHdr.data() + 20, 1); }, true, true);
  expectReject([](DiskFixture &d) { put32(d.priHdr.data() + 8, 0x00020000U); }, true, true);
  expectReject([](DiskFixture &d) { d.priEntries[16] ^= 1; });
  expectReject([](DiskFixture &d) { d.spec.headerCrc ^= 1; });

  // 5. Primary / backup GPT mismatches & backup corruption.
  expectReject([](DiskFixture &d) { d.bakHdr[16] ^= 1; });
  expectReject([](DiskFixture &d) { d.bakHdr[0] ^= 1; });
  expectReject([](DiskFixture &d) { put32(d.bakHdr.data() + 12, 96); }, true, true);
  expectReject([](DiskFixture &d) { put64(d.priHdr.data() + 32, d.lunLastLba - 1); }, true, true);
  expectReject([](DiskFixture &d) { put64(d.bakHdr.data() + 24, d.lunLastLba - 1); }, true, true);
  expectReject([](DiskFixture &d) { put64(d.bakHdr.data() + 32, 2); }, true, true);
  expectReject([](DiskFixture &d) { d.bakHdr[56] ^= 0x80; }, true, true);  // DiskGUID mismatch
  expectReject([](DiskFixture &d) { put64(d.bakHdr.data() + 40, d.firstUsable + 1); }, true, true);
  expectReject([](DiskFixture &d) { put64(d.bakHdr.data() + 48, d.lastUsable - 1); }, true, true);
  expectReject([](DiskFixture &d) { put32(d.bakHdr.data() + 80, 64); }, true, true);
  expectReject([](DiskFixture &d) { d.bakEntries[16] ^= 1; });  // Corrupted backup entry array CRC
  expectReject([](DiskFixture &d) { d.bakEntries[16] ^= 1; }, true, true);  // Backup array CRC != Primary array CRC
  expectReject([](DiskFixture &d) { put64(d.bakHdr.data() + 72, d.lastUsable); }, true, true);  // Backup entries overlap LastUsableLBA
  expectReject([](DiskFixture &d) { d.spec.rootLun = 4; });  // Non-LUN-0 refused
  expectReject([](DiskFixture &d) { d.spec.lunLastLba = UINT32_MAX; });  // Sentinel capacity refused
  expectReject([](DiskFixture &d) { d.failLba = d.lunLastLba; });  // Backup read error

  // 6. Partition entry & SHNGROOT magic/checksum rejections.
  expectReject([](DiskFixture &d) { d.spec.userdataFirst += 1; });
  expectReject([](DiskFixture &d) { d.spec.userdataLast -= 1; });
  expectReject([](DiskFixture &d) {
    // Rename userdata -> otherdata so userdata is missing.
    d.setEntry(d.priEntries, 15, 5, 16, d.userdataFirst, d.userdataLast, "otherdata");
    d.bakEntries = d.priEntries;
  }, true, true);
  expectReject([](DiskFixture &d) {
    // Duplicate userdata partition.
    d.setEntry(d.priEntries, 16, 5, 17, d.userdataFirst, d.userdataLast, "userdata");
    d.bakEntries = d.priEntries;
  }, true, true);
  expectReject([](DiskFixture &d) {
    // Overlapping partitions (super overlaps userdata).
    d.setEntry(d.priEntries, 3, 4, 4, 16422, d.userdataFirst, "super");
    d.bakEntries = d.priEntries;
  }, true, true);
  expectReject([](DiskFixture &d) {
    // Missing SHNGROOT magic (stock Android ext4 superblock instead).
    d.manifest.fill(0);
    d.manifest[1080] = 0x53;
    d.manifest[1081] = 0xef;
  });
  expectReject([](DiskFixture &d) { d.manifest[0] ^= 1; });
  expectReject([](DiskFixture &d) { d.manifest[4064] ^= 1; });  // Bad SHNGROOT SHA-256 checksum
  expectReject([](DiskFixture &d) { put64(d.manifest.data() + 16, d.imageBytes + 4096); }, true, false);  // imageBytes mismatch
  expectReject([](DiskFixture &d) { put32(d.manifest.data() + 8, 3); }, true, true);  // Bad SHNGROOT version
  expectReject([](DiskFixture &d) { d.failLba = d.userdataFirst; });  // SHNGROOT read error

  // 7. Overlapping SHNGROOT guard band & window boundary checks.
  {
    constexpr uint64_t udFirst = 5972392ULL;
    constexpr uint64_t udLast = 60899995ULL;
    constexpr uint64_t imgBytes = 16ULL * 1024 * 1024 * 1024;  // 4,194,304 blocks
    constexpr uint64_t imgBlocks = imgBytes / 4096;
    constexpr uint64_t partition = udLast - udFirst + 1;
    const uint64_t maxBlocks = partition - imgBlocks - kEldenDataRootGuardBlocks;

    EldenDataWindow win{};
    const char *why = nullptr;
    // Exact 4 MiB guard band boundary: accepted.
    assert(eldenComputeDataWindow(udFirst, udLast, imgBytes, 0, maxBlocks, &win, &why));
    assert(win.first == udFirst + imgBlocks + kEldenDataRootGuardBlocks);
    assert(win.first + win.blocks == udLast + 1);

    // 1 block into the 4 MiB guard band: rejected.
    assert(!eldenComputeDataWindow(udFirst, udLast, imgBytes, 0, maxBlocks + 1, &win, &why));
    assert(std::strcmp(why, "overlaps the root image") == 0);

    // Reserve pushes tail into the 4 MiB guard band: rejected.
    assert(!eldenComputeDataWindow(udFirst, udLast, imgBytes, 1, maxBlocks, &win, &why));
    assert(std::strcmp(why, "overlaps the root image") == 0);
    assert(eldenComputeDataWindow(udFirst, udLast, imgBytes, 1, maxBlocks - 1, &win, &why));
    assert(win.first == udFirst + imgBlocks + kEldenDataRootGuardBlocks);
    assert(win.first + win.blocks == udLast);

    // Zero size, reserve >= partition, blocks > partition - reserve, unaligned imageBytes, bad partition bounds.
    assert(!eldenComputeDataWindow(udFirst, udLast, imgBytes, 0, 0, &win, &why));
    assert(!eldenComputeDataWindow(udFirst, udLast, imgBytes, partition, 1, &win, &why));
    assert(!eldenComputeDataWindow(udFirst, udLast, imgBytes, 0, partition + 1, &win, &why));
    assert(!eldenComputeDataWindow(udFirst, udLast, imgBytes + 1, 0, 1, &win, &why));
    assert(!eldenComputeDataWindow(udFirst, udLast, 0, 0, 1, &win, &why));
    assert(!eldenComputeDataWindow(udLast, udFirst, imgBytes, 0, 1, &win, &why));
    assert(!eldenComputeDataWindow(udFirst, 0xffffffffULL, imgBytes, 0, 1, &win, &why));
  }

  puts("PASS: multi-unit Dual-GPT + SHNGROOT verification (1TB reference bit-exact, 256GB, 512GB), guard band, and runtime SCSI WRITE(10) gate");
}
