// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB322FC (SM8750P) WCN7861 "Peach" firmware loader over UFS modem_a/modem_b FAT32.
// Matches Lenovo TB322FC firmware files in image/peach and image by exact size + SHA-256
// (from firmware-tb322fc-prc.json), with clean filename fallback and directory diagnostics.
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>

extern "C" {
#include "FatVolume.h"
#include "WifiFirmware.h"
}
#include "WifiSha256.h"

extern "C" int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern "C" int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);

namespace {

constexpr const char *const kPartitions[] = {"modem_a", "modem_b"};
constexpr const char *const kDirectories[] = {"image/peach", "image"};

struct RolePin {
    const char *logical;     /* Name PianoWifi.cpp requests */
    uint32_t size;           /* Exact TB322FC stock size in bytes */
    uint8_t sha256[32];      /* Exact TB322FC stock SHA-256 */
    const char *fallbacks[4];
};

constexpr RolePin kPins[] = {
    {
        "amss20.bin",
        6959168u,
        {0x84, 0x8a, 0x2f, 0x04, 0x9c, 0xcf, 0xcd, 0xf4, 0x83, 0x1a, 0x39, 0x83, 0xb1, 0x9e, 0x29, 0x56,
         0x83, 0x0d, 0x09, 0x4c, 0xf6, 0x2c, 0x0e, 0x25, 0x7f, 0x5d, 0xed, 0x4e, 0xd3, 0x11, 0x20, 0xc1},
        {"amss20.bin", "amss.bin", nullptr, nullptr},
    },
    {
        "bd_p81.elf",
        125420u,
        {0xc6, 0xf8, 0x61, 0x55, 0x0a, 0x71, 0x13, 0x35, 0xe6, 0x82, 0xdf, 0x1c, 0x8b, 0xe4, 0xa0, 0x38,
         0x4b, 0xa3, 0x61, 0xd5, 0x60, 0x22, 0x5c, 0x06, 0xda, 0x23, 0xe3, 0x2d, 0xe0, 0x14, 0xa1, 0x9e},
        {"board.bin", "bdwlan.e45", "bdwlan.elf", "bd_p81.elf"},
    },
    {
        "regdb_xiaomi.bin",
        24278u,
        {0x84, 0xb5, 0x5a, 0x56, 0x91, 0xd0, 0x2b, 0x78, 0xb9, 0x6f, 0xac, 0xe9, 0x0b, 0x2b, 0xa6, 0x97,
         0x18, 0xa2, 0xe6, 0x17, 0x43, 0x4f, 0xfb, 0x88, 0x8a, 0x49, 0x43, 0xb9, 0xd2, 0xad, 0xa5, 0xa5},
        {"regdb.bin", "regdb_lenovo.bin", "regdb_xiaomi.bin", nullptr},
    },
    {
        "phy_ucode20.elf",
        290816u,
        {0x09, 0x2f, 0x97, 0xc9, 0x6c, 0xec, 0x23, 0x89, 0x2f, 0x32, 0xd5, 0xf0, 0xdb, 0x08, 0x58, 0xba,
         0x49, 0x31, 0x2c, 0x05, 0x92, 0xf3, 0x5b, 0xb2, 0xe6, 0x02, 0x99, 0xe3, 0x00, 0x55, 0xd4, 0x52},
        {"phy_ucode20.elf", "m3.bin", nullptr, nullptr},
    },
    {
        "aux_ucode20.elf",
        61440u,
        {0x7b, 0x9b, 0xbb, 0x9b, 0xb6, 0xd1, 0xdf, 0x0f, 0xb3, 0x9d, 0x80, 0x67, 0xd9, 0x82, 0x9f, 0x5e,
         0xc0, 0x96, 0xf0, 0x6c, 0x9a, 0xf9, 0xd7, 0xd6, 0xe2, 0xe6, 0xd2, 0x8b, 0x19, 0x4f, 0x12, 0x06},
        {"aux_ucode20.elf", "aux_ucode.bin", nullptr, nullptr},
    },
    {
        "qdss_trace_config_v2.cfg",
        6237u,
        {0x94, 0x25, 0x19, 0x04, 0x52, 0x5f, 0x36, 0xf6, 0x90, 0x92, 0xdb, 0x8a, 0xbd, 0xe1, 0xf5, 0x19,
         0x8b, 0xd3, 0x2c, 0x8c, 0x5f, 0xa4, 0x82, 0x44, 0x8e, 0x70, 0x76, 0xe0, 0xe3, 0xbc, 0x0e, 0xab},
        {"qdss_trace_config_v2.cfg", "qdss_trace_config.bin", nullptr, nullptr},
    },
};

constexpr unsigned kPinCount = sizeof(kPins) / sizeof(kPins[0]);

struct ResolvedRole {
    bool found;
    bool shaMatched;
    FatFile file;
    const char *directory;
    char actualName[96];
};

struct PartitionCtx {
    uint32_t lun;
    uint64_t first;
    uint64_t cached;
    uint8_t block[4096];
};

PartitionCtx *gPart = nullptr;
FatVolume *gVolume = nullptr;
const char *gPartitionName = nullptr;
ResolvedRole gRoles[kPinCount] = {};

int partitionRead(void *context, uint64_t offset, void *to, size_t length)
{
    PartitionCtx *p = static_cast<PartitionCtx *>(context);
    uint8_t *out = static_cast<uint8_t *>(to);
    while (length) {
        const uint64_t lba = offset / 4096u;
        const size_t within = (size_t)(offset % 4096u);
        if (!within && length >= 4096u) {
            const uint32_t n = (length / 4096u > 256u) ? 256u : (uint32_t)(length / 4096u);
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) {
                return EIO;
            }
            out += (size_t)n * 4096u;
            offset += (uint64_t)n * 4096u;
            length -= (size_t)n * 4096u;
            continue;
        }
        if (p->cached != lba) {
            p->cached = UINT64_MAX;
            if (!native_ufs_part_read(p->lun, p->first + lba, 1u, p->block)) {
                return EIO;
            }
            p->cached = lba;
        }
        const size_t take = (4096u - within < length) ? (4096u - within) : length;
        memcpy(out, p->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8); }
uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool readFatNextCluster(FatVolume *v, uint32_t cluster, uint32_t *nextOut)
{
    const uint32_t entrySize = v->fat32 ? 4u : 2u;
    const uint64_t byteOff = v->fat_offset + (uint64_t)cluster * entrySize;
    uint8_t buf[4] = {};
    if (v->read(v->context, byteOff, buf, entrySize) != 0) {
        return false;
    }
    const uint32_t val = v->fat32 ? (rd32(buf) & 0x0fffffffu) : rd16(buf);
    const uint32_t eoc = v->fat32 ? 0x0ffffff8u : 0xfff8u;
    if (val >= eoc || val < 2u || val >= v->clusters + 2u) {
        *nextOut = 0;
        return true;
    }
    *nextOut = val;
    return true;
}

bool verifyFileSha256(FatVolume *v, const FatFile &file, const uint8_t expected[32])
{
    constexpr size_t kChunk = 65536u;
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(kChunk));
    if (!buf) {
        return false;
    }
    pianowifi::Sha256 h;
    uint64_t done = 0;
    bool ok = true;
    while (done < file.size) {
        const size_t take = ((file.size - done) < kChunk) ? (size_t)(file.size - done) : kChunk;
        if (fat_read(v, &file, done, buf, take) != FatOk) {
            ok = false;
            break;
        }
        pianowifi::sha256Update(h, buf, take);
        done += take;
    }
    IOFreeData(buf, kChunk);
    if (!ok) {
        return false;
    }
    uint8_t digest[32];
    pianowifi::sha256Final(h, digest);
    return memcmp(digest, expected, 32) == 0;
}

void formatShortName(const uint8_t ent[32], char out[16])
{
    size_t n = 0;
    for (int i = 0; i < 8 && ent[i] != ' '; ++i) {
        out[n++] = (char)ent[i];
    }
    if (ent[8] != ' ') {
        out[n++] = '.';
        for (int i = 8; i < 11 && ent[i] != ' '; ++i) {
            out[n++] = (char)ent[i];
        }
    }
    out[n] = 0;
}

void scanDirectoryForPins(FatVolume *v, const char *dirPath, bool logEntries)
{
    FatFile dir = {};
    if (fat_open(v, dirPath, &dir) != FatOk || !dir.directory || dir.first_cluster < 2u) {
        return;
    }
    const uint32_t clBytes = v->cluster_bytes;
    if (!clBytes || clBytes > 65536u) {
        return;
    }
    uint8_t *clusterBuf = static_cast<uint8_t *>(IOMallocData(clBytes));
    if (!clusterBuf) {
        return;
    }

    char lfn[260] = {};
    bool haveLfn = false;
    uint32_t cl = dir.first_cluster;
    unsigned logged = 0;
    for (unsigned step = 0; step < 512u && cl >= 2u; ++step) {
        const uint64_t off = v->data_offset + (uint64_t)(cl - 2u) * clBytes;
        if (v->read(v->context, off, clusterBuf, clBytes) != 0) {
            break;
        }
        bool done = false;
        for (uint32_t pos = 0; pos + 32u <= clBytes; pos += 32u) {
            const uint8_t *e = clusterBuf + pos;
            if (e[0] == 0x00u) {
                done = true;
                break;
            }
            if (e[0] == 0xe5u) {
                haveLfn = false;
                lfn[0] = 0;
                continue;
            }
            if (e[11] == 0x0fu) {
                /* Long filename entry (13 UTF-16LE chars per entry, seq 1..20). */
                const unsigned seq = e[0] & 0x1fu;
                if (e[0] & 0x40u) {
                    memset(lfn, 0, sizeof(lfn));
                    haveLfn = true;
                }
                if (haveLfn && seq >= 1u && seq <= 20u) {
                    static const uint8_t kPos[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
                    const unsigned base = (seq - 1u) * 13u;
                    for (unsigned k = 0; k < 13u && base + k < sizeof(lfn) - 1u; ++k) {
                        const uint16_t ch = rd16(e + kPos[k]);
                        if (ch == 0x0000u || ch == 0xffffu) {
                            lfn[base + k] = 0;
                            break;
                        }
                        lfn[base + k] = (ch < 0x80u) ? (char)ch : '?';
                    }
                }
                continue;
            }
            if (e[11] & 0x18u) {
                /* Volume label or subdirectory */
                haveLfn = false;
                lfn[0] = 0;
                continue;
            }

            char shortName[16];
            formatShortName(e, shortName);
            const char *name = (haveLfn && lfn[0]) ? lfn : shortName;
            const uint32_t fsize = rd32(e + 28);
            const uint32_t fcl = (uint32_t)rd16(e + 26) | ((uint32_t)rd16(e + 20) << 16);

            if (logEntries && logged < 32u) {
                IOLog("TB322FC WifiFw:   %s/%s (%u B)\n", dirPath, name, fsize);
                logged++;
            }

            FatFile cand = {fcl, fsize, 0};
            for (unsigned r = 0; r < kPinCount; ++r) {
                if (gRoles[r].found && gRoles[r].shaMatched) {
                    continue;
                }
                if (fsize == kPins[r].size && verifyFileSha256(v, cand, kPins[r].sha256)) {
                    gRoles[r].found = true;
                    gRoles[r].shaMatched = true;
                    gRoles[r].file = cand;
                    gRoles[r].directory = dirPath;
                    strlcpy(gRoles[r].actualName, name, sizeof(gRoles[r].actualName));
                }
            }
            haveLfn = false;
            lfn[0] = 0;
        }
        if (done) {
            break;
        }
        uint32_t nextCl = 0;
        if (!readFatNextCluster(v, cl, &nextCl)) {
            break;
        }
        cl = nextCl;
    }
    IOFreeData(clusterBuf, clBytes);
}

void resolveAllRoles(FatVolume *v)
{
    memset(gRoles, 0, sizeof(gRoles));
    for (unsigned d = 0; d < sizeof(kDirectories) / sizeof(kDirectories[0]); ++d) {
        scanDirectoryForPins(v, kDirectories[d], false);
    }

    /* Filename fallback for any role not matched by SHA-256 (e.g. different OEM build). */
    bool anyMissing = false;
    for (unsigned r = 0; r < kPinCount; ++r) {
        if (!gRoles[r].found) {
            for (unsigned d = 0; d < sizeof(kDirectories) / sizeof(kDirectories[0]) && !gRoles[r].found; ++d) {
                for (unsigned f = 0; f < 4u && kPins[r].fallbacks[f] && !gRoles[r].found; ++f) {
                    char path[96];
                    snprintf(path, sizeof(path), "%s/%s", kDirectories[d], kPins[r].fallbacks[f]);
                    FatFile ff = {};
                    if (fat_open(v, path, &ff) == FatOk && !ff.directory) {
                        gRoles[r].found = true;
                        gRoles[r].shaMatched = false;
                        gRoles[r].file = ff;
                        gRoles[r].directory = kDirectories[d];
                        strlcpy(gRoles[r].actualName, kPins[r].fallbacks[f], sizeof(gRoles[r].actualName));
                    }
                }
            }
        }
        if (gRoles[r].found) {
            IOLog("TB322FC WifiFw: %s -> %s/%s (%u B, %s)\n",
                  kPins[r].logical, gRoles[r].directory, gRoles[r].actualName, gRoles[r].file.size,
                  gRoles[r].shaMatched ? "sha256-ok" : "name-fallback");
        } else {
            IOLog("TB322FC WifiFw: %s NOT FOUND on %s\n", kPins[r].logical, gPartitionName);
            anyMissing = true;
        }
    }
    if (anyMissing) {
        IOLog("TB322FC WifiFw: listing image/peach for diagnostics:\n");
        scanDirectoryForPins(v, "image/peach", true);
    }
}

int findFile(const char *name, FatFile *out, const char **dirOut)
{
    if (!gVolume || !name) {
        return PianoWifiFwNoPartition;
    }
    for (unsigned r = 0; r < kPinCount; ++r) {
        if (strcmp(name, kPins[r].logical) == 0 && gRoles[r].found) {
            if (out) *out = gRoles[r].file;
            if (dirOut) *dirOut = gRoles[r].directory;
            return PianoWifiFwOk;
        }
    }
    for (unsigned d = 0; d < sizeof(kDirectories) / sizeof(kDirectories[0]); ++d) {
        char path[96];
        snprintf(path, sizeof(path), "%s/%s", kDirectories[d], name);
        FatFile ff = {};
        if (fat_open(gVolume, path, &ff) == FatOk && !ff.directory) {
            if (out) *out = ff;
            if (dirOut) *dirOut = kDirectories[d];
            return PianoWifiFwOk;
        }
    }
    return PianoWifiFwNotFound;
}

}  // namespace

extern "C" int piano_wifi_firmware_open(const char **partition)
{
    if (gVolume) {
        if (partition) *partition = gPartitionName;
        return PianoWifiFwOk;
    }
    PartitionCtx *p = IOMallocType(PartitionCtx);
    FatVolume *v = IOMallocType(FatVolume);
    if (!p || !v) {
        if (p) IOFreeType(p, PartitionCtx);
        if (v) IOFreeType(v, FatVolume);
        return PianoWifiFwNoMemory;
    }

    int rc = PianoWifiFwNoPartition;
    for (unsigned i = 0; i < sizeof(kPartitions) / sizeof(kPartitions[0]) && rc; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(kPartitions[i], &p->lun, &p->first, &blocks)) {
            rc = PianoWifiFwNotReady;
            continue;
        }
        p->cached = UINT64_MAX;
        rc = fat_mount(v, blocks * 4096u, partitionRead, p) ? PianoWifiFwNotFat : PianoWifiFwOk;
        if (!rc) {
            gPartitionName = kPartitions[i];
            IOLog("TB322FC WifiFw: mounted %s (LUN %u, %llu blocks of 4 KiB)\n",
                  kPartitions[i], p->lun, (unsigned long long)blocks);
        }
    }
    if (rc) {
        IOFreeType(p, PartitionCtx);
        IOFreeType(v, FatVolume);
        return rc;
    }
    gPart = p;
    gVolume = v;
    resolveAllRoles(gVolume);
    if (partition) *partition = gPartitionName;
    return PianoWifiFwOk;
}

extern "C" int piano_wifi_firmware_stat(const char *name, uint32_t *bytes, const char **directory)
{
    FatFile file = {};
    const int rc = findFile(name, &file, directory);
    if (rc) {
        return rc;
    }
    if (bytes) *bytes = file.size;
    return PianoWifiFwOk;
}

extern "C" int piano_wifi_firmware_read(const char *name, uint64_t offset, void *to, size_t length)
{
    if (!to) {
        return PianoWifiFwNoPartition;
    }
    FatFile file = {};
    const int rc = findFile(name, &file, nullptr);
    if (rc) {
        return rc;
    }
    if (offset > file.size || length > file.size - offset) {
        return PianoWifiFwRange;
    }
    return fat_read(gVolume, &file, offset, to, length) ? PianoWifiFwReadError : PianoWifiFwOk;
}

extern "C" void piano_wifi_firmware_close(void)
{
    if (gVolume) IOFreeType(gVolume, FatVolume);
    if (gPart) IOFreeType(gPart, PartitionCtx);
    gVolume = nullptr;
    gPart = nullptr;
    gPartitionName = nullptr;
    memset(gRoles, 0, sizeof(gRoles));
}
