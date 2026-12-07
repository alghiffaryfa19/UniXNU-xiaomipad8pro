// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

struct StoreWindow {
  uint64_t first, blocks;

  static constexpr bool canOpen (unsigned mode) { return mode == 1 || mode == 2; }
  static constexpr bool canWrite (unsigned mode) { return mode == 2; }
  bool contains (uint64_t rel, uint64_t count) const {
    return count && rel < blocks && count <= blocks - rel;
  }

  bool overlaps (uint64_t otherFirst, uint64_t otherBlocks) const {
    return blocks && otherBlocks && (first <= otherFirst ? otherFirst - first < blocks : first - otherFirst < otherBlocks);
  }
};
