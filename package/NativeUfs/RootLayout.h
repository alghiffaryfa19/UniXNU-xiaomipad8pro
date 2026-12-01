// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Shared production parser. Requires hostRead4k, SHA256, diagnostics and C memory primitives.
// ---- LUN 0 GPT and the root-image manifest -------------------------------------------------
struct RootWindow {
  char name[32];
  uint64_t offset;   // bytes from the start of the userdata partition
  uint64_t size;     // bytes
  uint8_t sha256[32];
};

struct GptPartition {
  uint64_t first, blocks;
};

static constexpr const char *kStorePartitionNames[] = { "linux_rootfs", "linux_data", "macos_data" };
static constexpr unsigned kStorePartitions = sizeof (kStorePartitionNames) / sizeof (*kStorePartitionNames);

struct RootLayout {
  uint64_t userdataFirst, userdataLast;   // 4096-byte LBAs on LUN 0
  uint64_t espFirst, espBlocks;           // the unique EFI System Partition on LUN 0, if present
  GptPartition sharedPart;
  GptPartition storePart[kStorePartitions];
  uint64_t imageBytes;                    // size of the flashed root image from the manifest (0 when none)
  uint64_t gptEntriesLba;                 // GPT facts recorded for the persistent store's before/after comparison
  uint32_t gptHeaderCrc, gptEntriesCrc, gptEntryCount;
  uint64_t alternateLba, alternateEntriesLba;
  uint32_t alternateHeaderCrc;
  uint32_t windows;
  RootWindow window[4];
  uint32_t objects;                       // version 2: data the kernel reads itself (policy tables, firmware)
  RootWindow object[4];
  uint32_t manifestStatus;                // 0 ok, 1 no manifest magic, 2 bad version/count, 3 hash, 4 bounds, 5 names, 6 overlap, 7 attributes
  uint32_t magic0, magic1;                // first 8 bytes of the partition's first block
  uint32_t ext4Magic;                     // 16 bits at byte 1080 of the partition (0xef53 on Linux ext4)
  uint32_t ext4Blocks;                    // s_blocks_count_lo at byte 1028
};

// UniXNU-piano: allocated in NativeUfs::start (k27 links native kexts into gaps of the kernel collection, where a 128 KiB
// __bss does not fit).
static uint8_t *gScratch;

// UniXNU-piano: the GPT name of the root partition (at most 31 characters, as make-root-manifest.py's window names).
#ifdef UFS_ROOT_PARTITION
static char gRootPartition[32] = UFS_ROOT_PARTITION;
#else
static char gRootPartition[32] = "userdata";
#endif

// Explicit partition names must be complete, lower-case GPT labels of 1 to 31 characters.
static bool rootPartitionNameValid (const char *name)
{
  size_t n = 0;
  for (; name[n]; ++n) {
    char c = name[n];
    if (n >= 31 || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
  }
  return n > 0;
}

// Args governance 2026-12-01 (per-unit values): the store partition is DERIVED by its GPT name (the compiled
// default "macos_data", as Linux's root=PARTLABEL) and the window binding from the derived window itself; an
// explicit data-store-part / data-store-lba still wins (the override). pool-only therefore accepts the derived
// binding: bindLba 0 means "the window native_ufs_store_open computes", and the store must still be bound to
// exactly that window in its SHNGDATA header (PersistOverlay.h's ResumeOnly refuses an unbound store).
static bool poolBootArgumentsValid (unsigned rootMode, unsigned probe, bool hasRoot, const char *store,
                                    uint64_t bindLba, unsigned persist)
{
  return rootMode == 1 && !probe && !hasRoot && bindLba <= UINT32_MAX && persist == 2 && store &&
         (!strcmp (store, "macos_data") || !strcmp (store, "linux_data"));
}

static bool sharedPartitionNameValid (const char *name)
{
  return !strcmp (name, "shared_data");
}

static bool partitionRolesValid (const char *root, const char *store, bool persist)
{
  if (!root) return store && (!strcmp (store, "macos_data") || !strcmp (store, "linux_data"));
  if (!strcmp (root, "macos_data")) return false;
  if (store && !strcmp (store, "macos_data")) return !strcmp (root, "macos_root");
  if (!strcmp (root, "macos_root")) return !store && !persist;
  return true;
}

static unsigned storePartitionIndex (const char *name)
{
  for (unsigned i = 0; i < kStorePartitions; ++i)
    if (!strcmp (name, kStorePartitionNames[i])) return i;
  return kStorePartitions;
}

// The Data store window's first absolute 4096-byte LBA: the end of the store partition minus the log reserve
// and the window itself (native_ufs_store_open). Shared here so the host tests derive the same number the
// kernel does (the derivation's proof: pad1 90734586, pad2 37713919 from the real GPT captures).
static uint64_t storeWindowFirst (GptPartition part, uint64_t reserveBlocks, uint64_t blocks)
{
  return part.first + part.blocks - reserveBlocks - blocks;
}

static bool resolveStorePartition (const char *root, const char *name, const GptPartition *parts,
                                   GptPartition rootPart, uint64_t rootBlocks, GptPartition *part,
                                   uint64_t *imageBlocks, const char **why)
{
  if (!partitionRolesValid (root, name, true)) {
    *why = root ? "macos_root and macos_data must be paired for persistence" : "pool-only requires macos_data or linux_data";
    return false;
  }
  if (!name || (root && !strcmp (name, root))) {
    *part = rootPart;
    *imageBlocks = rootBlocks;
    return true;
  }
  const unsigned i = storePartitionIndex (name);
  if (i == kStorePartitions) {
    *why = "data-store-part: unsupported partition name";
    return false;
  }
  if (!parts[i].blocks) {
    *why = "data-store-part: missing, ambiguous or ESP";
    return false;
  }
  *part = parts[i];
  *imageBlocks = 0;
  return true;
}

static uint32_t le32 (const uint8_t *at)
{
  return uint32_t (at[0]) | (uint32_t (at[1]) << 8) | (uint32_t (at[2]) << 16) | (uint32_t (at[3]) << 24);
}

static uint64_t le64 (const uint8_t *at)
{
  return uint64_t (le32 (at)) | (uint64_t (le32 (at + 4)) << 32);
}

// GPT uses the reflected IEEE CRC32 polynomial. The header CRC field is zero
// during its own checksum; array CRC covers exactly count * entrySize bytes.
static uint32_t rootCrc32 (const uint8_t *data, size_t bytes, bool header = false, uint32_t prior = 0)
{
  uint32_t crc = ~prior;
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= header && i >= 16 && i < 20 ? 0 : data[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
  }
  return ~crc;
}

static bool rootEntryUsed (const uint8_t *entry)
{
  uint8_t used = 0;
  for (unsigned i = 0; i < 16; ++i) used |= entry[i];
  return used != 0;
}

static bool gptNameMatches (const uint8_t *entry, const char *name, size_t length)
{
  if (!length || length > 36) return false;
  for (size_t c = 0; c < length; ++c)
    if (entry[56 + 2 * c] != static_cast<uint8_t> (name[c]) || entry[57 + 2 * c]) return false;
  return length == 36 || !(entry[56 + 2 * length] | entry[57 + 2 * length]);
}

// Strict layouts confirm the alternate header and array against the primary before exposing any writable extent.
static bool checkAlternateGpt (RootLayout *layout, uint64_t backup, uint64_t first, uint64_t last,
                               const uint8_t *diskGuid, uint32_t blocks)
{
  rootStage ("alternate GPT");
  if (hostRead4k (0, backup, 1, gScratch) != kIOReturnSuccess) return false;
  const uint32_t bytes = le32 (gScratch + 12);
  const uint64_t entries = le64 (gScratch + 72);
  if (memcmp (gScratch, "EFI PART", 8) || le32 (gScratch + 8) != 0x00010000 ||
      bytes < 92 || bytes > 4096 || le32 (gScratch + 20) ||
      rootCrc32 (gScratch, bytes, true) != le32 (gScratch + 16) ||
      le64 (gScratch + 24) != backup || le64 (gScratch + 32) != 1 ||
      le64 (gScratch + 40) != first || le64 (gScratch + 48) != last ||
      memcmp (gScratch + 56, diskGuid, 16) || entries <= last || entries > backup - blocks ||
      le32 (gScratch + 80) != layout->gptEntryCount || le32 (gScratch + 84) != 128 ||
      le32 (gScratch + 88) != layout->gptEntriesCrc) return false;
  layout->alternateLba = backup;
  layout->alternateEntriesLba = entries;
  layout->alternateHeaderCrc = le32 (gScratch + 16);
  return hostRead4k (0, entries, blocks, gScratch) == kIOReturnSuccess &&
         rootCrc32 (gScratch, layout->gptEntryCount * 128) == layout->gptEntriesCrc;
}

// A null root requests only GPT geometry. The raw image is consulted only for named roots.
static bool findRootLayout (RootLayout *layout, const char **why, const char *requiredStore = nullptr,
                            const char *wanted = gRootPartition, bool shared = false, uint64_t lunLast = 0)
{
  rootStage ("GPT header");
  bzero (layout, sizeof (*layout));
  if (hostRead4k (0, 1, 1, gScratch) != kIOReturnSuccess) {
    *why = "GPT header read";
    return false;
  }
  if (le32 (gScratch) != 0x20494645U || le32 (gScratch + 4) != 0x54524150U || le32 (gScratch + 84) != 128) {
    *why = "GPT header";
    return false;
  }
  uint32_t headerBytes = le32 (gScratch + 12);
  if (le32 (gScratch + 8) != 0x00010000 || headerBytes < 92 || headerBytes > 4096 ||
      le32 (gScratch + 20) || le64 (gScratch + 24) != 1 ||
      rootCrc32 (gScratch, headerBytes, true) != le32 (gScratch + 16)) {
    *why = "GPT header CRC/revision";
    return false;
  }
  uint64_t backup = le64 (gScratch + 32), first = le64 (gScratch + 40), last = le64 (gScratch + 48);
  uint8_t diskGuid[16];
  memcpy (diskGuid, gScratch + 56, sizeof diskGuid);
  uint32_t entriesCrc = le32 (gScratch + 88);
  uint64_t entriesLba = le64 (gScratch + 72);
  uint32_t count = le32 (gScratch + 80);
  layout->gptHeaderCrc = le32 (gScratch + 16);
  layout->gptEntriesCrc = entriesCrc;
  layout->gptEntriesLba = entriesLba;
  layout->gptEntryCount = count;
  if (entriesLba < 2 || entriesLba > 64 || !count || count > 128) {
    *why = "GPT geometry";
    return false;
  }
  uint32_t blocks = (count * 128 + 4095) / 4096;
  // This path uses READ(10), so reject geometry beyond its actual LBA range.
  if (first < entriesLba + blocks || last < first || backup <= last || backup > UINT32_MAX ||
      backup - last <= blocks || (lunLast && backup != lunLast)) {
    *why = "GPT usable range";
    return false;
  }
  rootStage ("GPT entries");
  if (hostRead4k (0, entriesLba, blocks, gScratch) != kIOReturnSuccess) {
    *why = "GPT entries read";
    return false;
  }
  if (rootCrc32 (gScratch, count * 128) != entriesCrc) {
    *why = "GPT entries CRC";
    return false;
  }
  // UniXNU-piano: the board names its root partition (UFS_ROOT_PARTITION, linux_rootfs); native-ufs-root-part=NAME picks another
  // (gRootPartition, set in NativeUfs::start: the 27.3 line's root image on linux_data). The name is compared with its NUL, so a
  // partition whose name merely starts with it does not match.
  const size_t wantedBytes = wanted ? strlen (wanted) : 0;
  constexpr uint8_t espType[] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                                 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
  constexpr uint8_t hfsType[] = {0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xaa, 0x11,
                                 0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac};
  constexpr uint8_t basicType[] = {0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
                                   0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7};
  bool found = false, espAmbiguous = false, storeAmbiguous[kStorePartitions] = {};
  for (uint32_t index = 0; index < count; index++) {
    const uint8_t *entry = gScratch + index * 128;
    if (!rootEntryUsed (entry)) continue;
    uint64_t entryFirst = le64 (entry + 32), entryLast = le64 (entry + 40);
    if (entryFirst < first || entryLast < entryFirst || entryLast > last) {
      *why = "GPT partition bounds";
      return false;
    }
    for (uint32_t prior = 0; prior < index; ++prior) {
      const uint8_t *other = gScratch + prior * 128;
      if (rootEntryUsed (other) && entryFirst <= le64 (other + 40) && le64 (other + 32) <= entryLast) {
        *why = "GPT partition overlap";
        return false;
      }
    }
    const bool isEsp = !memcmp (entry, espType, sizeof espType);
    if (isEsp) {
      espAmbiguous |= (!wanted && index < 33) || layout->espBlocks != 0;
      layout->espFirst = entryFirst;
      layout->espBlocks = entryLast - entryFirst + 1;
    }
    for (unsigned i = 0; i < kStorePartitions; ++i) {
      const char *name = kStorePartitionNames[i];
      if (!gptNameMatches (entry, name, strlen (name))) continue;
      storeAmbiguous[i] |= isEsp || (!wanted && index < 33) || layout->storePart[i].blocks != 0;
      layout->storePart[i] = { entryFirst, entryLast - entryFirst + 1 };
    }
    if (shared && gptNameMatches (entry, "shared_data", sizeof ("shared_data") - 1)) {
      if (index < 33 || layout->sharedPart.blocks || (wanted && sharedPartitionNameValid (wanted)) ||
          (memcmp (entry, hfsType, sizeof hfsType) && memcmp (entry, basicType, sizeof basicType))) {
        *why = "invalid or duplicate shared_data partition";
        return false;
      }
      layout->sharedPart = { entryFirst, entryLast - entryFirst + 1 };
    }
    if (wanted && gptNameMatches (entry, wanted, wantedBytes)) {
      if (isEsp) {
        *why = "root partition is an ESP";
        return false;
      }
      if (found) {
        *why = "duplicate root partition";
        return false;
      }
      layout->userdataFirst = le64 (entry + 32);
      layout->userdataLast = le64 (entry + 40);
      found = true;
    }
  }
  if (espAmbiguous) layout->espFirst = layout->espBlocks = 0;
  for (unsigned i = 0; i < kStorePartitions; ++i)
    if (storeAmbiguous[i]) layout->storePart[i] = {};
  if (wanted && !found) {
    *why = "no matching root partition";
    return false;
  }
  if (!wanted && !layout->espBlocks) {
    *why = "pool-only requires a unique ESP";
    return false;
  }
  if (requiredStore || !wanted) {
    GptPartition part{};
    uint64_t imageBlocks = 0;
    if (!resolveStorePartition (wanted, requiredStore, layout->storePart,
                                {layout->userdataFirst, wanted ? layout->userdataLast - layout->userdataFirst + 1 : 0},
                                0, &part, &imageBlocks, why)) return false;
  }
  if ((!wanted || layout->sharedPart.blocks) && !checkAlternateGpt (layout, backup, first, last, diskGuid, blocks)) {
    *why = "alternate GPT mismatch or CRC";
    return false;
  }
  if (!wanted) return true;
  gRootDiagnostic.first = layout->userdataFirst;
  gRootDiagnostic.last = layout->userdataLast;
  rootStage ("root manifest");
  // First block of the partition: manifest if the root image was flashed, ext4 otherwise.
  if (hostRead4k (0, layout->userdataFirst, 1, gScratch) != kIOReturnSuccess) {
    *why = "userdata first block read";
    return false;
  }
  layout->magic0 = le32 (gScratch);
  layout->magic1 = le32 (gScratch + 4);
  layout->ext4Magic = uint32_t (gScratch[1080]) | (uint32_t (gScratch[1081]) << 8);
  layout->ext4Blocks = le32 (gScratch + 1028);
  layout->manifestStatus = 1;
  if (layout->magic0 == 0x474e4853U && layout->magic1 == 0x544f4f52U) {        // "SHNGROOT"
    uint32_t version = le32 (gScratch + 8), n = le32 (gScratch + 12);
    uint64_t imageBytes = le64 (gScratch + 16);
    layout->manifestStatus = 2;
    // Version 1 holds windows only. Version 2 adds data objects (flags 3, 4096-byte blocks), which are read
    // by the kernel and never published as block devices; a version 1 parser refuses such a manifest.
    if ((version == 1 && n && n <= 4) || (version == 2 && n && n <= 8)) {
      SHA256_CTX context;
      uint8_t digest[32];
      SHA256_Init (&context);
      SHA256_Update (&context, gScratch, 4064);
      SHA256_Final (digest, &context);
      layout->manifestStatus = 3;
      if (memcmp (digest, gScratch + 4064, 32) == 0) {
        uint64_t partitionBytes = (layout->userdataLast - layout->userdataFirst + 1) * 4096ULL;
        layout->manifestStatus = 4;
        bool bounds = imageBytes >= 4096 && !(imageBytes & 4095) && imageBytes <= partitionBytes;
        for (uint32_t index = 0; index < n && bounds; index++) {
          const uint8_t *entry = gScratch + 24 + 128 * index;
          uint64_t offset = le64 (entry + 32), size = le64 (entry + 40);
          const bool isWindow = le32 (entry + 48) == 512 && le32 (entry + 52) == 1;
          const bool isObject = version == 2 && le32 (entry + 48) == 4096 && le32 (entry + 52) == 3;
          if ((offset & 4095) || offset < 4096 || (isWindow && (size & 511)) || !size || offset >= imageBytes ||
              size > imageBytes - offset || ((size + 4095) & ~4095ULL) > imageBytes - offset) {
            bounds = false;
            break;
          }
          if ((!isWindow && !isObject) || (isWindow && layout->windows == 4) || (isObject && layout->objects == 4)) {
            layout->manifestStatus = 7; bounds = false; break;
          }
          unsigned length = 0;
          while (length < 32 && entry[length] >= 0x20 && entry[length] <= 0x7e) ++length;
          if (!length || length == 32 || entry[length] != 0) {
            layout->manifestStatus = 5; bounds = false; break;
          }
          for (uint32_t prior = 0; prior < layout->windows + layout->objects; ++prior) {
            const RootWindow &other = prior < layout->windows ? layout->window[prior] : layout->object[prior - layout->windows];
            if (!strcmp (reinterpret_cast<const char *> (entry), other.name)) {
              layout->manifestStatus = 5; bounds = false; break;
            }
            // Include the final sector padding that a physical 4K read fetches.
            if (offset < other.offset + ((other.size + 4095) & ~4095ULL) &&
                other.offset < offset + ((size + 4095) & ~4095ULL)) {
              layout->manifestStatus = 6; bounds = false; break;
            }
          }
          if (!bounds) break;
          RootWindow &slot = isWindow ? layout->window[layout->windows++] : layout->object[layout->objects++];
          memcpy (slot.name, entry, 32);
          slot.name[31] = 0;
          slot.offset = offset;
          slot.size = size;
          memcpy (slot.sha256, entry + 56, 32);
        }
        if (bounds && !layout->windows) {
          layout->manifestStatus = 7;
          bounds = false;
        }
        if (bounds) {
          layout->imageBytes = imageBytes;
          layout->manifestStatus = 0;
        } else {
          layout->windows = layout->objects = 0;
        }
      }
    }
  }
  gRootDiagnostic.magic0 = layout->magic0;
  gRootDiagnostic.magic1 = layout->magic1;
  gRootDiagnostic.manifest = layout->manifestStatus;
  gRootDiagnostic.windows = layout->windows;
  return true;
}
