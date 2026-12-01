// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuSmmu.h"
#include "../include/PianoDpDisplay.h"

namespace pianodpu::dp {

constexpr unsigned kDmaPage = 4096;
constexpr unsigned kSlotCount = pianodpd::kBufferSlots;
constexpr uint32_t kSlotBase = 0x20000000, kSlotSize = 64u << 20;
constexpr unsigned kSlotPages = kSlotSize / kDmaPage, kMaxPages = kSlotPages - 2;
constexpr unsigned kDmaTables = kSlotCount * (kSlotSize >> 21);
constexpr uint32_t kDmaTableBytes = kDmaTables * kDmaPage;
constexpr uint32_t slotIova(unsigned slot) { return kSlotBase + slot * kSlotSize + kDmaPage; }
constexpr bool externalIova(uint64_t va) { return va >= kSlotBase && va < kSlotBase + kSlotCount * kSlotSize; }
static_assert(smmu::windowIova(smmu::kSlots + smmu::kCursorSlots) + kDmaPage <= kSlotBase);
static_assert(kSlotBase + kSlotCount * kSlotSize + kDmaPage <= 0x40000000u);
static_assert(!(kSlotBase & ((1u << 21) - 1)) && !(kSlotSize & ((1u << 21) - 1)));

// PianoDpu owns both the root and the optional DP leaf storage for the boot.
// The flip transaction lock protects all calls and the live bank.
class DmaArena {
 public:
  bool ready() const { return leaves != nullptr; }
  bool owns(unsigned slot) const { return slot < kSlotCount && spans[slot].pages; }

  // Called during the regular primary B1b table construction, before the
  // root is published. Once installed, these L2 descriptors stay linked.
  template <class Clean>
  bool reserve(const smmu::Tables &primary, uint64_t *cpu, uint64_t pa, Clean clean)
  {
    if (ready() || !primary.cpu || !cpu || (pa & (kDmaPage - 1)) ||
        pa < kXnuDramBase || pa > kXnuDramEnd - kDmaTableBytes ||
        (pa < primary.pa + smmu::kTableBytes && primary.pa < pa + kDmaTableBytes))
      return false;
    auto *root = primary.page(smmu::kL2Page) + (kSlotBase >> 21);
    for (unsigned i = 0; i < kDmaTables; ++i)
      if (root[i]) return false;
    for (unsigned i = 0; i < kSlotCount * kSlotPages; ++i) cpu[i] = 0;
    clean(cpu, kDmaTableBytes);
    for (unsigned i = 0; i < kDmaTables; ++i) root[i] = smmu::tableDesc(pa + i * kDmaPage);
    clean(root, kDmaTables * sizeof(*root));
    leaves = cpu;
    return true;
  }

  template <class Io>
  bool map(unsigned slot, const uint64_t *pages, unsigned count, const smmu::BankPlan &bank, uint16_t asid, Io &io)
  {
    if (!ready() || slot >= kSlotCount || owns(slot) || !pages || !count || count > kMaxPages) return false;
    for (unsigned i = 0; i < count; ++i)
      if ((pages[i] & (kDmaPage - 1)) || pages[i] < kXnuDramBase || pages[i] > kXnuDramEnd - kDmaPage)
        return false;
    // The first and last PTE in every reservation are permanently invalid.
    auto *pte = first(slot);
    spans[slot].pages = count;
    for (unsigned i = 0; i < count; ++i) pte[i] = smmu::pageDesc(bank.stage, pages[i], false);
    io.clean(pte, count * sizeof(*pte));
    // On timeout the slot still owns the pin until a synchronized detach.
    return smmu::invalidateLeaves(io, bank, asid, slotIova(slot), count);
  }

  template <class Io>
  bool retire(bool fetchRetired, const smmu::BankPlan &bank, uint16_t asid, Io &io)
  {
    if (!fetchRetired) return false;
    for (unsigned slot = 0; slot < kSlotCount; ++slot) {
      auto &span = spans[slot];
      if (!span.pages) continue;
      auto *pte = first(slot);
      if (!span.cleared) {
        for (unsigned i = 0; i < span.pages; ++i) pte[i] = 0;
        io.clean(pte, span.pages * sizeof(*pte));
        span.cleared = true;
      }
      if (!smmu::invalidateLeaves(io, bank, asid, slotIova(slot), span.pages)) return false;
      span = {};
    }
    return true;
  }

 private:
  struct Span { unsigned pages = 0; bool cleared = false; };
  Span spans[kSlotCount];
  uint64_t *leaves = nullptr;
  uint64_t *first(unsigned slot) const { return leaves + size_t(slot) * kSlotPages + 1; }
};

}  // namespace pianodpu::dp
