// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../StartupDiskEsp.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>
#include "../RootDiagnostics.h"
#include "../StoreWindow.h"

namespace {
constexpr uint64_t kStart = 1024;
constexpr uint32_t kBlock = StartupDiskEsp::blockBytes;
using Block = std::array<uint8_t, kBlock>;
using Image = std::map<uint64_t, Block>;
Image disk;
uint64_t espBlocks, omit = UINT64_MAX;
std::vector<uint64_t> reads;

int readEsp(uint32_t lun, uint64_t lba, uint32_t count, void *out) {
    assert(lun == 0 && count == 1 && lba >= kStart && lba - kStart < espBlocks);
    reads.push_back(lba);
    if (lba == omit) return 0;
    const auto it = disk.find(lba);
    if (it == disk.end()) memset(out, 0, kBlock);
    else memcpy(out, it->second.data(), kBlock);
    return 1;
}

int hostRead4k(uint32_t lun, uint64_t lba, uint32_t count, void *out) {
    assert(lun == 0);
    auto *to = static_cast<uint8_t *>(out);
    for (unsigned i = 0; i < count; ++i) {
        reads.push_back(lba + i);
        const auto it = disk.find(lba + i);
        if (it == disk.end()) return 1;
        memcpy(to + i * kBlock, it->second.data(), kBlock);
    }
    return 0;
}

constexpr int kIOReturnSuccess = 0;
struct SHA256_CTX {};
void SHA256_Init(SHA256_CTX *) { assert(false); }
void SHA256_Update(SHA256_CTX *, const void *, size_t) { assert(false); }
void SHA256_Final(uint8_t *, SHA256_CTX *) { assert(false); }
UfsRootDiagnostics gRootDiagnostic;
void rootStage(const char *) {}
#include "../RootLayout.h"

void put16(uint8_t *p, uint16_t x) {
    p[0] = uint8_t(x);
    p[1] = uint8_t(x >> 8);
}

void put32(uint8_t *p, uint32_t x) {
    put16(p, uint16_t(x));
    put16(p + 2, uint16_t(x >> 16));
}

void put64(uint8_t *p, uint64_t x) {
    put32(p, uint32_t(x));
    put32(p + 4, uint32_t(x >> 32));
}

uint8_t *entryAt(unsigned index) {
    return disk[2 + index / 32].data() + 128 * (index % 32);
}

void gptEntry(unsigned index, const char *name, uint64_t first, uint64_t last, bool esp) {
    static constexpr uint8_t type[] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                                        0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
    auto *p = entryAt(index);
    memset(p, 0, 128);
    if (esp) memcpy(p, type, sizeof type);
    else p[0] = 0xa2;
    p[16] = uint8_t(index + 1);
    put64(p + 32, first);
    put64(p + 40, last);
    for (size_t i = 0; name[i]; ++i) p[56 + 2 * i] = uint8_t(name[i]);
}

void sealGpt() {
    auto *p = disk[1].data();
    uint32_t crc = 0;
    for (unsigned block = 0; block < le32(p + 80) / 32; ++block)
        crc = rootCrc32(disk[2 + block].data(), 4096, false, crc);
    put32(p + 88, crc);
    put32(p + 16, rootCrc32(p, 92, true));
}

void gpt();

void checkPoolAndShared() {
    constexpr uint64_t last = 124'552'191, esp = 90'139'648;
    constexpr uint64_t store = 90'401'792, shared = 49'769'472, binding = 90'734'586;
    constexpr uint8_t hfs[] = {0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xaa, 0x11,
                               0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac};
    constexpr uint8_t basic[] = {0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
                                 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7};
    const std::vector<uint64_t> gptReads{1, 2, 3, last, last - 4, last - 3};
    auto sealMirror = [&] {
        sealGpt();
        disk[last] = disk[1];
        auto *backup = disk[last].data();
        put64(backup + 24, last);
        put64(backup + 32, 1);
        put64(backup + 72, last - 4);
        put32(backup + 16, rootCrc32(backup, 92, true));
        disk[last - 4] = disk[2];
        disk[last - 3] = disk[3];
        reads.clear();
    };
    auto layoutOf = [&](const char *storeName) {
        gpt();
        memset(disk[2].data(), 0, kBlock);
        put64(disk[1].data() + 32, last);
        put64(disk[1].data() + 48, last - 5);
        put32(disk[1].data() + 80, 64);
        gptEntry(32, "super", 224'256, 3'632'127, false);
        gptEntry(33, "userdata", 3'632'128, 28'797'951, false);
        gptEntry(34, "linux_rootfs", 28'797'952, shared - 1, false);
        gptEntry(35, storeName, store, last - 5, false);
        gptEntry(36, "esp", esp, store - 1, true);
        gptEntry(37, "shared_data", shared, esp - 1, false);
        memcpy(entryAt(37), hfs, sizeof hfs);
        sealMirror();
    };
    assert(poolBootArgumentsValid(1, 0, false, "macos_data", binding, 2));
    assert(poolBootArgumentsValid(1, 0, false, "linux_data", binding, 2));
    assert(!poolBootArgumentsValid(0, 0, false, "macos_data", binding, 2));
    assert(!poolBootArgumentsValid(1, 10, false, "macos_data", binding, 2));
    assert(!poolBootArgumentsValid(1, 0, true, "macos_data", binding, 2));
    // Args governance 2026-12-01: bindLba 0 is the derived window binding (the store's header must still be
    // bound to exactly the derived window; ResumeOnly refuses an unbound store), so it is valid now.
    assert(poolBootArgumentsValid(1, 0, false, "macos_data", 0, 2));
    assert(!poolBootArgumentsValid(1, 0, false, "macos_data", UINT64_MAX, 2));
    for (const unsigned mode : {0u, 1u, 3u})
        assert(!poolBootArgumentsValid(1, 0, false, "macos_data", binding, mode));
    for (const char *name : {"", "linux_rootfs", "userdata", "shared_data", "esp", "macos_root"})
        assert(!poolBootArgumentsValid(1, 0, false, name, binding, 2));
    assert(!poolBootArgumentsValid(1, 0, false, nullptr, binding, 2));
    assert(sharedPartitionNameValid("shared_data"));
    for (const char *name : {"", "userdata", "linux_rootfs", "macos_root", "macos_data", "linux_data", "esp", "super", "shared_data2"})
        assert(!sharedPartitionNameValid(name));

    std::array<uint8_t, 8192> scratch{};
    gScratch = scratch.data();
    RootLayout layout;
    const char *why = "";
    auto scan = [&](const char *name, const char *root = nullptr) {
        return findRootLayout(&layout, &why, name, root, true, last);
    };
    layoutOf("macos_data");
    assert(scan("macos_data") && reads == gptReads);
    assert(!layout.windows && !layout.objects && !layout.imageBytes && !layout.userdataFirst);
    assert(layout.espFirst == esp && layout.espBlocks == 262'144);
    const auto data = layout.storePart[storePartitionIndex("macos_data")];
    assert(data.first == store && data.blocks == last - 4 - store);
    const StoreWindow window{layout.sharedPart.first, layout.sharedPart.blocks};
    assert(window.first == shared && window.blocks == esp - shared);
    assert(window.contains(0, window.blocks) && window.contains(window.blocks - 1, 1));
    assert(!window.contains(0, 0) && !window.contains(window.blocks, 1) && !window.contains(window.blocks - 1, 2) &&
           !window.contains(UINT64_MAX, 1) && !window.contains(0, UINT64_MAX));
    assert(!window.overlaps(esp, 1) && window.overlaps(esp - 1, 2));
    memcpy(entryAt(37), basic, sizeof basic);
    sealMirror();
    assert(scan("macos_data") && reads == gptReads);
    assert(!scan("macos_data", "shared_data"));

    layoutOf("linux_data");
    gptEntry(33, "userdata", 3'632'128, 56'060'927, false);
    gptEntry(34, "linux_rootfs", 56'060'928, 71'527'423, false);
    gptEntry(35, "linux_data", 71'789'568, last - 5, false);
    gptEntry(36, "esp", 71'527'424, 71'789'567, true);
    memset(entryAt(37), 0, 128);
    sealMirror();
    assert(scan("linux_data") && !layout.sharedPart.blocks && reads == gptReads);
    assert(layout.storePart[storePartitionIndex("linux_data")].first == 71'789'568);
    assert(!scan("macos_data"));

    for (unsigned index : {32u, 34u, 35u, 36u}) {
        layoutOf("macos_data");
        put64(entryAt(37) + 32, le64(entryAt(index) + 32));
        put64(entryAt(37) + 40, le64(entryAt(index) + 40));
        sealMirror();
        assert(!scan("macos_data") && !strcmp(why, "GPT partition overlap"));
    }
    layoutOf("macos_data");
    gptEntry(37, "shared_data", shared, esp - 1, false);  // wrong type
    sealMirror();
    assert(!scan("macos_data"));
    layoutOf("macos_data");
    gptEntry(0, "shared_data", 6, 7, false);    // even an allowed type cannot expose a protected entry
    memcpy(entryAt(0), hfs, sizeof hfs);
    memset(entryAt(37), 0, 128);
    sealMirror();
    assert(!scan("macos_data"));
    for (const char *duplicate : {"shared_data", "macos_data", "esp"}) {
        layoutOf("macos_data");
        gptEntry(38, duplicate, 100, 101, !strcmp(duplicate, "esp"));
        if (!strcmp(duplicate, "shared_data")) memcpy(entryAt(38), hfs, sizeof hfs);
        sealMirror();
        assert(!scan("macos_data"));
    }
    layoutOf("macos_data");
    memset(entryAt(36), 0, 128);
    sealMirror();
    assert(!scan("macos_data"));
    layoutOf("macos_data");
    disk[last - 3][0] ^= 1;
    assert(!scan("macos_data") && reads == gptReads);
    sealMirror();
    assert(!findRootLayout(&layout, &why, "macos_data", nullptr, true, last - 1));
}

void gpt() {
    disk.clear();
    reads.clear();
    auto *p = disk[1].data();
    memcpy(p, "EFI PART", 8);
    put32(p + 8, 0x00010000);
    put32(p + 12, 92);
    put64(p + 24, 1);
    put64(p + 32, 500'010);
    put64(p + 40, 6);
    put64(p + 48, 500'000);
    put64(p + 72, 2);
    put32(p + 80, 32);
    put32(p + 84, 128);
    gptEntry(0, "esp", kStart, 99'999, true);
    gptEntry(1, "linux_data", 200'000, 300'000, false);
    gptEntry(2, "linux_rootfs", 400'000, 499'999, false);
    disk[400'000] = {};
    sealGpt();
}

void checkGpt() {
    std::array<uint8_t, 4096> scratch{};
    gScratch = scratch.data();
    strcpy(gRootPartition, "linux_rootfs");
    RootLayout layout;
    const char *why = "";
    gpt();
    assert(findRootLayout(&layout, &why));
    assert(layout.espFirst == kStart && layout.espBlocks == 100'000 - kStart);
    const unsigned legacyData = storePartitionIndex("linux_data");
    assert(layout.storePart[legacyData].first == 200'000 && layout.storePart[legacyData].blocks == 100'001);

    gptEntry(3, "second esp", 100'000, 100'001, true);
    sealGpt();
    assert(findRootLayout(&layout, &why) && !layout.espBlocks);

    gpt();
    gptEntry(3, "linux_data", 100'000, 100'001, false);
    sealGpt();
    assert(findRootLayout(&layout, &why) && !layout.storePart[legacyData].blocks && layout.espBlocks);

    gpt();
    gptEntry(0, "linux_data", kStart, 99'999, true);
    memset(disk[2].data() + 128, 0, 128);
    sealGpt();
    assert(findRootLayout(&layout, &why) && !layout.storePart[legacyData].blocks && layout.espBlocks);

    gpt();
    gptEntry(0, "esp", kStart, 200'000, true);
    sealGpt();
    assert(!findRootLayout(&layout, &why) && reads == std::vector<uint64_t>({1, 2}));

    gpt();
    disk[2][0] ^= 1;
    assert(!findRootLayout(&layout, &why) && reads == std::vector<uint64_t>({1, 2}));

    gpt();
    put64(disk[1].data() + 72, UINT64_MAX);
    sealGpt();
    assert(!findRootLayout(&layout, &why) && reads == std::vector<uint64_t>{1});

    gpt();
    put32(disk[1].data() + 84, 136);
    sealGpt();
    assert(!findRootLayout(&layout, &why) && reads == std::vector<uint64_t>{1});
}

void checkPartitionNames() {
    std::array<uint8_t, 4096> scratch{};
    gScratch = scratch.data();
    RootLayout layout;
    GptPartition part{};
    uint64_t imageBlocks = 0;
    const char *why = "";
    auto select = [&](const char *name) {
        return resolveStorePartition(gRootPartition, name, layout.storePart,
                                     {layout.userdataFirst, layout.userdataLast - layout.userdataFirst + 1},
                                     42, &part, &imageBlocks, &why);
    };
    strcpy(gRootPartition, "linux_rootfs");
    gpt();
    assert(findRootLayout(&layout, &why));
    assert(select(nullptr) && part.first == 400'000 && imageBlocks == 42);
    assert(select("linux_rootfs") && part.first == 400'000 && imageBlocks == 42);
    assert(select("linux_data") && part.first == 200'000 && imageBlocks == 0);
    assert(!select("macos_data"));
    strcpy(gRootPartition, "linux_data");
    disk[200'000] = {};
    assert(findRootLayout(&layout, &why));
    assert(select(nullptr) && part.first == 200'000 && imageBlocks == 42);
    assert(select("linux_rootfs") && part.first == 400'000 && imageBlocks == 0);

    auto triple = [] {
        gpt();
        gptEntry(3, "macos_data", 310'000, 380'000, false);
        gptEntry(4, "macos_root", 100'010, 199'999, false);
        disk[100'010] = {};
        put16(disk[400'000].data() + 1080, 0xef53); // Ubuntu ext4 remains on linux_rootfs.
        sealGpt();
    };
    strcpy(gRootPartition, "macos_root");
    triple();
    assert(findRootLayout(&layout, &why, "macos_data"));
    assert(reads == std::vector<uint64_t>({1, 2, 100'010}));
    assert(layout.userdataFirst == 100'010 && layout.ext4Magic != 0xef53);
    assert(select("macos_data") && part.first == 310'000 && part.blocks == 70'001 && imageBlocks == 0);
    for (const char *wrong : {"", "linux_data", "linux_rootfs", "macos_root", "macos_datax", "userdata", "esp"})
        assert(!select(wrong));
    assert(!select(nullptr));
    assert(partitionRolesValid("macos_root", nullptr, false));
    assert(!partitionRolesValid("macos_data", nullptr, false));
    assert(!rootPartitionNameValid("") && !rootPartitionNameValid("macos-root") &&
           !rootPartitionNameValid("macos_root_name_that_is_too_long"));
    assert(rootPartitionNameValid("macos_root") && rootPartitionNameValid("macos_data"));

    for (const char *wrong : {"macos_root_old", "Macos_root"}) {
        triple();
        gptEntry(4, wrong, 100'010, 199'999, false);
        sealGpt();
        assert(!findRootLayout(&layout, &why) && reads == std::vector<uint64_t>({1, 2}));
    }
    for (bool duplicate : {false, true}) {
        triple();
        gptEntry(duplicate ? 5 : 4, "macos_root", 380'001, 390'000, !duplicate);
        sealGpt();
        assert(!findRootLayout(&layout, &why) && reads == std::vector<uint64_t>({1, 2}));
    }
    for (unsigned fault = 0; fault < 4; ++fault) {
        triple();
        if (fault == 0) memset(disk[2].data() + 3 * 128, 0, 128);
        if (fault == 1) gptEntry(3, "macos_data2", 310'000, 380'000, false);
        if (fault == 2) gptEntry(3, "macos_data", 310'000, 380'000, true);
        if (fault == 3) gptEntry(5, "macos_data", 380'001, 390'000, false);
        sealGpt();
        assert(!findRootLayout(&layout, &why, "macos_data") && !select("macos_data"));
        assert(reads == std::vector<uint64_t>({1, 2}));
    }
}

struct FatFixture {
    uint32_t sectorBytes;
    static constexpr uint32_t kFatSectors = 513, kReserved = 32, kClusters = 65530;
    static constexpr uint32_t kDataStart = kReserved + 2 * kFatSectors;
    static constexpr uint32_t kEoc = 0x0fffffff;

    uint8_t *at(uint64_t offset) { return disk[kStart + offset / kBlock].data() + offset % kBlock; }
    uint8_t *cluster(unsigned n) { return at(uint64_t(kDataStart + n - 2) * sectorBytes); }
    void link(unsigned from, uint32_t to, unsigned fat = 0) {
        put32(at(uint64_t(kReserved + fat * kFatSectors) * sectorBytes + from * 4), to);
    }
    void dirent(uint8_t *p, const char *name, unsigned n, uint32_t size) {
        memcpy(p, name, 11);
        p[11] = size ? 0x20 : 0x10;
        put16(p + 26, uint16_t(n));
        put32(p + 28, size);
    }
    void longName(uint8_t *p, const char *name, const char *shortName) {
        static constexpr uint8_t slots[] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
        uint8_t checksum = 0;
        for (unsigned i = 0; i < 11; ++i) checksum = uint8_t((checksum >> 1) + ((checksum & 1) << 7) + shortName[i]);
        p[0] = 0x41;
        p[11] = 0x0f;
        p[13] = checksum;
        const size_t n = strlen(name);
        for (unsigned i = 0; i < 13; ++i) put16(p + slots[i], i <= n ? uint8_t(name[i]) : 0xffff);
    }
    void reset() {
        disk.clear();
        reads.clear();
        omit = UINT64_MAX;
        const uint32_t sectors = kDataStart + kClusters;
        espBlocks = (uint64_t(sectors) * sectorBytes + kBlock - 1) / kBlock;
        auto *bp = at(0);
        put16(bp + 11, uint16_t(sectorBytes));
        bp[13] = 1;
        put16(bp + 14, kReserved);
        bp[16] = 2;
        put32(bp + 32, sectors);
        put32(bp + 36, kFatSectors);
        put32(bp + 44, 2);
        put16(bp + 510, 0xaa55);
        for (unsigned fat = 0; fat < 2; ++fat) {
            for (unsigned c : {2, 3, 4, 13}) link(c, kEoc, fat);
            link(5, 13, fat);
        }
        dirent(cluster(2), "EFI        ", 3, 0);
        dirent(cluster(3), "UNIXNU     ", 4, 0);
        longName(cluster(4), "unixnu.toml", "UNIXNU~1TOM");
        dirent(cluster(4) + 32, "UNIXNU~1TOM", 5, sectorBytes + 6);
        memset(cluster(5), ' ', sectorBytes);
        memcpy(cluster(5), "version = 1", 11);
        memcpy(cluster(13), "\n#end\n", 6);
    }
};

int openConfig(StartupDiskEsp &esp, FatFile &file) {
    const int status = esp.mount(kStart, espBlocks, readEsp);
    if (status != FatOk) return status;
    return esp.open(StartupDiskEsp::configPath, true, &file);
}

void checkFat(unsigned bps) {
    FatFixture fat{bps};
    StartupDiskEsp esp;
    FatFile config;
    fat.reset();
    assert(openConfig(esp, config) == FatOk && config.size == bps + 6);
    std::vector<char> bytes(config.size);
    assert(esp.readConfig(config, bytes.data()) == FatOk);
    assert(!memcmp(bytes.data(), "version = 1", 11) && !memcmp(bytes.data() + bps, "\n#end\n", 6));

    put16(fat.at(0) + 40, 0x81);
    fat.link(5, 5);
    assert(openConfig(esp, config) == FatOk);                  // only FAT 1 is active
    put16(fat.at(0) + 40, 0x82);
    assert(openConfig(esp, config) == FatNotFat);

    for (uint32_t bad : {0U, 1U, 5U, FatFixture::kClusters + 2, 0x0ffffff7U, FatFixture::kEoc}) {
        fat.reset();
        fat.link(5, bad);
        assert(openConfig(esp, config) == FatDamaged);
    }
    fat.reset();
    fat.link(13, 5);                                          // late cycle after all declared bytes
    assert(openConfig(esp, config) == FatDamaged);
    assert(esp.open(StartupDiskEsp::configPath, false, &config) == FatDamaged);
    fat.reset();
    fat.link(3, 3);                                          // even a first-cluster directory hit is refused
    assert(openConfig(esp, config) == FatDamaged);
    fat.reset();
    memcpy(fat.cluster(4) + 64, fat.cluster(4), 64);
    assert(openConfig(esp, config) == FatDamaged);             // duplicate names do not establish a target
    fat.reset();
    fat.cluster(4)[12] = 1;
    assert(openConfig(esp, config) == FatNotFound);            // malformed LFN cannot supply unixnu.toml
    fat.reset();
    --espBlocks;
    assert(openConfig(esp, config) == FatNotFat);
    fat.reset();
    put32(fat.cluster(4) + 32 + 28, StartupDiskEsp::configLimit + 1);
    assert(openConfig(esp, config) == FatRange);
    fat.reset();
    omit = kStart + uint64_t(FatFixture::kDataStart + 13 - 2) * bps / kBlock;
    assert(openConfig(esp, config) == FatOk && esp.readConfig(config, bytes.data()) == FatReadError);
    fat.reset();
    assert(esp.mount(UINT64_MAX, 1, readEsp) == FatRange && esp.mount(UINT32_MAX, 2, readEsp) == FatRange);
    assert(esp.mount(kStart, UINT64_MAX, readEsp) == FatRange && reads.empty());

    for (const char *path : {"", "/", "EFI/../linux_data", "EFI//unixnu.toml", "EFI/./file", "EFI/file/", "EFI/a\\b", "EFI/\x1f"})
        assert(!StartupDiskEsp::validPath(path));
    assert(StartupDiskEsp::validPath(StartupDiskEsp::configPath));
}

void fuzzFat() {
    FatFixture fat{512};
    fat.reset();
    const Image original = disk;
    std::mt19937 random(0xe501);
    for (unsigned n = 0; n < 4000; ++n) {
        disk = original;
        reads.clear();
        auto block = disk.begin();
        std::advance(block, random() % disk.size());
        for (unsigned i = 0, flips = 1 + random() % 8; i < flips; ++i)
            block->second[random() % kBlock] ^= uint8_t(random());
        StartupDiskEsp esp;
        FatFile config;
        if (openConfig(esp, config) == FatOk && !config.directory && config.size) {
            std::vector<uint8_t> content(config.size);
            assert(config.size <= StartupDiskEsp::configLimit);
            const int status = esp.readConfig(config, content.data());
            assert(status == FatOk || status == FatReadError || status == FatDamaged);
        }
        assert(!reads.empty() && reads.size() <= 4096);
    }
}
} // namespace

int main() {
    checkGpt();
    checkPartitionNames();
    checkPoolAndShared();
    checkFat(512);
    checkFat(4096);
    fuzzFat();
    puts("PASS legacy GPT/ESP, pool-only and shared_data validation, FAT32 geometry, LFN, truncated/cyclic chains and 4,000 mutations");
}
