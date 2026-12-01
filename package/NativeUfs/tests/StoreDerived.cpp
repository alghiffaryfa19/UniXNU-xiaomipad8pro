// SPDX-License-Identifier: BSD-2-Clause-Patent
// Args governance 2026-12-01 (per-unit values off the command line): the Data store is DERIVED from the GPT by
// its name (the compiled default macos_data, the Linux root=PARTLABEL rule; duplicate names refuse, no guessing)
// and the window from partition end minus the log reserve minus the seed's window (storeWindowFirst). This test
// runs the production RootLayout parser over the two units' REAL GPT captures:
//   pad1: out/persistent/gpt-head.bin + gpt-tail.bin — the offline capture still names the store
//     partition linux_data (the same LBAs the unit later renamed macos_data): the installed window 90734586
//     must fall at its end, and the derived macos_data must refuse on this capture (the partition is absent).
//   pad2: out/persistent/<unit-2>/gpt-head.bin + gpt-tail.bin + store-header.bin — macos_data and
//     shared_data are present and unique; the window 37713919; the captured store header is SHNGDATA bound
//     (kBound) to exactly that window.
// Paths: PIANO_UFS_GPT_PAD1 / PIANO_UFS_GPT_PAD2, default the main checkout's out/persistent (a builder's
// machine carries no captures: such a host skips a missing unit, a present capture must pass).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <cstdlib>
#include <string>
#include <vector>

namespace fs = std::filesystem;
static std::string envDir(const char *name, const char *fallback) {
    if (const char *v = getenv(name)) return v;
    return fallback;   // repo-relative default; set the variable to point at a capture folder
}

constexpr int kIOReturnSuccess = 0;
struct SHA256_CTX {};
void SHA256_Init(SHA256_CTX *) { assert(false); }
void SHA256_Update(SHA256_CTX *, const void *, size_t) { assert(false); }
void SHA256_Final(uint8_t *, SHA256_CTX *) { assert(false); }
#include "../RootDiagnostics.h"
UfsRootDiagnostics gRootDiagnostic;
void rootStage(const char *) {}
alignas(4096) static uint8_t scratch[8192];

// The disk: the capture's head blocks (from LBA 0) and tail blocks (the disk's last LBAs), one unit at a time.
static std::vector<uint8_t> head, tail;
static uint64_t tailFirst;
static int hostRead4k(uint32_t lun, uint64_t lba, uint32_t count, void *out) {
    assert(lun == 0);
    auto *to = static_cast<uint8_t *>(out);
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t at = lba + i;
        const uint8_t *src = nullptr;
        if (at * 4096ULL + 4096ULL <= head.size()) src = head.data() + at * 4096ULL;
        else if (at >= tailFirst && (at - tailFirst) * 4096ULL + 4096ULL <= tail.size()) src = tail.data() + (at - tailFirst) * 4096ULL;
        else return 1;
        memcpy(to + i * 4096ULL, src, 4096);
    }
    return kIOReturnSuccess;
}
#include "../RootLayout.h"

static void put32Le(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}

static bool loadCapture(const std::string &dir) {
    head.clear();
    tail.clear();
    const fs::path p(dir);
    if (!fs::is_directory(p)) return false;
    auto read = [](const fs::path &f, std::vector<uint8_t> &into) {
        const auto bytes = fs::file_size(f);
        into.resize(bytes);
        FILE *fp = fopen(f.c_str(), "rb");
        assert(fp);
        assert(fread(into.data(), 1, bytes, fp) == bytes);
        fclose(fp);
    };
    read(p / "gpt-head.bin", head);
    read(p / "gpt-tail.bin", tail);
    assert(head.size() >= 2 * 4096ULL && memcmp(head.data() + 4096, "EFI PART", 8) == 0);
    const uint64_t backup = le64(head.data() + 4096 + 32);
    assert(tail.size() % 4096ULL == 0);
    tailFirst = backup + 1 - tail.size() / 4096ULL;   // the capture's dd wrote it at the disk's last LBAs
    return true;
}

// Re-seal after an entry mutation: the array CRC (header byte 88) and the header CRC (byte 16, itself zeroed).
static void reseal() {
    uint8_t *h = head.data() + 4096;
    const uint32_t count = le32(h + 80);
    const uint64_t entriesLba = le64(h + 72);
    assert(entriesLba + (count * 128 + 4095) / 4096 <= head.size() / 4096ULL);   // the entries live in the head capture
    uint32_t crc = 0;
    for (unsigned block = 0; block < (count * 128 + 4095) / 4096; ++block)
        crc = rootCrc32(head.data() + (entriesLba + block) * 4096ULL, 4096, false, crc);
    put32Le(h + 88, crc);
    put32Le(h + 16, rootCrc32(h, 92, true));
}

static uint8_t *entryAt(unsigned index) {
    const uint64_t entriesLba = le64(head.data() + 4096 + 72);
    return head.data() + (entriesLba + index / 32) * 4096ULL + 128 * (index % 32);
}

static int findEntry(const char *name) {
    const uint8_t *h = head.data() + 4096;
    const uint32_t count = le32(h + 80);
    const uint64_t entriesLba = le64(h + 72);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = head.data() + (entriesLba + i / 32) * 4096ULL + 128 * (i % 32);
        if (rootEntryUsed(entry) && gptNameMatches(entry, name, strlen(name))) return int(i);
    }
    return -1;
}

// Rename a GPT entry (UTF-16LE at byte 56), optionally adopting another entry's 16-byte type GUID, then re-seal.
static void renameEntry(unsigned index, const char *name, const uint8_t *typeFrom = nullptr) {
    assert(index != unsigned(-1));   // the callers check findEntry first (a capture variant without the entry skips)
    uint8_t *entry = entryAt(index);
    if (typeFrom) memcpy(entry, typeFrom, 16);
    memset(entry + 56, 0, 72);
    for (size_t i = 0; name[i]; ++i) entry[56 + 2 * i] = uint8_t(name[i]);
    reseal();
}

static int failures = 0;
#define CHECK(cond)                                                                            \
    do {                                                                                       \
        if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures = 1; } \
    } while (0)

static void unit(const char *tag, const std::string &dir, bool pad2) {
    printf("%s (%s):\n", tag, dir.c_str());
    if (!loadCapture(dir)) {
        printf("  skip: no captures (PIANO_UFS_GPT_%s)\n", pad2 ? "PAD2" : "PAD1");
        return;
    }
    gScratch = scratch;
    RootLayout layout;
    const char *why = "";
    const uint64_t backup = le64(head.data() + 4096 + 32);
    const unsigned mi = storePartitionIndex("macos_data");
    if (pad2 && findEntry("linux_rootfs") < 0) {
        // the pad2 kit's post-downgrade capture (PIANO_UFS_GPT_PAD2 at .../20261130-pad2/gpt-303/.../gpt, sda:
        // one giant userdata): neither linux_rootfs nor macos_data and no unique ESP — the pool boot refuses
        // before the store resolution, exactly the no-guessing behavior the derivation wants. Prove the refusal.
        memset(&layout, 0, sizeof layout);
        CHECK(!findRootLayout(&layout, &why, "macos_data", nullptr, true, backup));
        CHECK(strstr(why, "data-store-part") != nullptr || strstr(why, "unique ESP") != nullptr);
        printf("  (no linux_rootfs in this capture: the pool boot refuses: %s)\n", why);
        printf("  ok\n");
        return;
    }
    if (pad2) {
        CHECK(findRootLayout(&layout, &why, "macos_data", nullptr, true, backup));
        const GptPartition part = layout.storePart[mi];
        CHECK(part.first == 37711872 && part.blocks == 67375104);
        CHECK(layout.sharedPart.first == 138641408 && layout.sharedPart.blocks == 67110912);
        // the derived window is the installed one (the ESP record esp-pad2.json's store.first_lba)
        CHECK(storeWindowFirst(part, 262144, 67110913) == 37713919);
        // and the captured store header is SHNGDATA, kBound, bound to exactly that window
        FILE *fp = fopen((fs::path(dir) / "store-header.bin").c_str(), "rb");
        if (!fp) {
            CHECK(false);
            printf("  FAIL: store-header.bin missing\n");
        } else {
            uint8_t headerBuf[4096];
            CHECK(fread(headerBuf, 1, sizeof headerBuf, fp) == sizeof headerBuf);
            fclose(fp);
            CHECK(memcmp(headerBuf, "SHNGDATA", 8) == 0);
            CHECK(memcmp(headerBuf + 64, "SHNGEXT1", 8) == 0);
            CHECK((le32(headerBuf + 72) & 2) == 2);          // kBound
            CHECK(le64(headerBuf + 88) == 37713919);         // the binding is the derived window
        }
        // a duplicate macos_data refuses the root layout (no guessing)
        const int rootfs = findEntry("linux_rootfs");
        const std::vector<uint8_t> keepHead(head);
        renameEntry(unsigned(rootfs), "macos_data");
        memset(&layout, 0, sizeof layout);
        CHECK(!findRootLayout(&layout, &why, "macos_data", nullptr, true, backup));
        CHECK(strstr(why, "ambiguous") != nullptr);
        head = keepHead;
        // a duplicate shared_data refuses as well (the name with the existing entry's type)
        const int shared = findEntry("shared_data");
        if (shared >= 0) {
            renameEntry(unsigned(rootfs), "shared_data", entryAt(unsigned(shared)));
            memset(&layout, 0, sizeof layout);
            CHECK(!findRootLayout(&layout, &why, "macos_data", nullptr, true, backup));
            if (!strstr(why, "shared_data")) printf("  (duplicate shared_data refused as: %s)\n", why);
            CHECK(strstr(why, "shared_data") != nullptr);
            head = keepHead;
        }
    } else {
        // the capture predates pad1's rename: macos_data is absent, the derived store refuses
        CHECK(!findRootLayout(&layout, &why, "macos_data", nullptr, true, backup));
        CHECK(strstr(why, "data-store-part") != nullptr);
        // the partition the unit renamed to macos_data (linux_data here) holds the installed window:
        // its end minus the reserve minus the seed's 128 GiB window is exactly data-store-lba's 90734586
        const GptPartition legacy = layout.storePart[storePartitionIndex("linux_data")];
        CHECK(legacy.first == 71789568 && legacy.blocks == 52762619);
        CHECK(storeWindowFirst(legacy, 262144, 33555457) == 90734586);
        // shared_data is absent from this capture: the derived shared window stays off (the explicit arg's
        // absent-partition path only warns; the effective result is the same: no shared device)
        CHECK(layout.sharedPart.blocks == 0);
    }
    printf("  ok\n");
}

int main() {
    printf("StoreDerived: the store and shared windows derived from the units' real GPT captures\n");
    unit("pad1", envDir("PIANO_UFS_GPT_PAD1", "out/persistent"), false);
    unit("pad2", envDir("PIANO_UFS_GPT_PAD2", "out/persistent/pad2"), true);
    if (!failures) printf("StoreDerived: ok\n");
    return failures;
}
