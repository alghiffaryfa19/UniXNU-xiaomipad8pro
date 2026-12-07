// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <FatVolume.h>
#include <string.h>

// Byte reader scoped to a validated GPT ESP. READ(10) takes 4 KiB LBAs; the
// FAT reader uses the BPB's (possibly smaller) logical sectors within them.
struct StartupDiskEsp {
  static constexpr size_t blockBytes = 4096;
  static constexpr size_t configLimit = 65536;
  static constexpr char configPath[] = "EFI/UniXNU/unixnu.toml";
  using ReadBlocks = int (*)(uint32_t, uint64_t, uint32_t, void *);

  FatVolume volume;
  uint64_t first, blocks, cachedLba;
  ReadBlocks readBlocks;
  uint32_t readsLeft;
  uint8_t cache[blockBytes];

  static bool validRange(uint64_t first, uint64_t blocks) {
    return first >= 2 && first <= UINT32_MAX && blocks && blocks - 1 <= UINT32_MAX - first;
  }

  static bool validPath(const char *path) {
    for (const char *part = path; *part;) {
      const char *end = part;
      for (; *end && *end != '/'; ++end)
        if (static_cast<uint8_t>(*end) < 32 || static_cast<uint8_t>(*end) >= 127 || *end == '\\') return false;
      const auto length = static_cast<size_t>(end - part);
      if (!length || length > 255 || (length == 1 && part[0] == '.') ||
          (length == 2 && part[0] == '.' && part[1] == '.')) return false;
      if (!*end) return true;
      part = end + 1;
    }
    return false;
  }

  int mount(uint64_t espFirst, uint64_t espBlocks, ReadBlocks read) {
    if (!validRange(espFirst, espBlocks) || !read) return FatRange;
    first = espFirst;
    blocks = espBlocks;
    readBlocks = read;
    cachedLba = UINT64_MAX;
    // Bound device traffic from directory/file chain validation. A contiguous
    // 4 GiB FAT file with 4 KiB clusters needs at most 1025 FAT blocks.
    readsLeft = 4096;
    return fat_mount(&volume, blocks * blockBytes, readBytes, this);
  }

  int open(const char *path, bool config, FatFile *file) {
    int status = fat_open_checked(&volume, path, file);
    if (status != FatOk || file->directory) return status;
    if (config && file->size > configLimit) return FatRange;
    return fat_validate_file(&volume, file);
  }

  int readConfig(const FatFile &file, void *out) {
    if (file.size > configLimit) return FatRange;
    return fat_read(&volume, &file, 0, out, file.size);
  }

private:
  static int readBytes(void *context, uint64_t offset, void *dest, size_t count) {
    auto &esp = *static_cast<StartupDiskEsp *>(context);
    const uint64_t size = esp.blocks * blockBytes;
    if (offset > size || count > size - offset) return -1;
    auto *out = static_cast<uint8_t *>(dest);
    while (count) {
      const uint64_t lba = esp.first + offset / blockBytes;
      const size_t within = offset % blockBytes;
      if (esp.cachedLba != lba) {
        esp.cachedLba = UINT64_MAX;
        if (!esp.readsLeft || !esp.readBlocks(0, lba, 1, esp.cache)) return -1;
        --esp.readsLeft;
        esp.cachedLba = lba;
      }
      const size_t available = blockBytes - within;
      const size_t take = count < available ? count : available;
      memcpy(out, esp.cache + within, take);
      out += take;
      offset += take;
      count -= take;
    }
    return 0;
  }
};
