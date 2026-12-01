// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpuDpDma.h"
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
using namespace pianodpu;
using namespace pianodpu::dp;
constexpr uint64_t rootPa = kXnuDramBase + 0x100000;
constexpr uint64_t leavesPa = kXnuDramBase + 0x200000;
constexpr uint64_t guardPa = kXnuDramBase + 0x300000;
constexpr uint64_t framePa = kXnuDramBase + 0x400000;
constexpr uint32_t cb = 0x23000;
constexpr uint16_t asid = 0xa420;
unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

struct Fixture {
  std::vector<uint64_t> root = std::vector<uint64_t>(smmu::kTableBytes / 8);
  std::vector<uint64_t> leaves = std::vector<uint64_t>(kDmaTableBytes / 8, UINT64_MAX);
  smmu::BankPlan bank;
  smmu::Tables primary;
  DmaArena arena;
  std::vector<uint64_t> primarySnapshot;
  unsigned cleans = 0, writes = 0, syncs = 0, delayed = 0;
  uint32_t tlbiBase = 0;
  unsigned tlbiPages = 0, pending = 0;
  bool barrierSeen = false, timeout = false;

  explicit Fixture(smmu::Stage stage)
  {
    bank.stage = stage;
    bank.cb = cb;
    primary = {root.data(), rootPa, stage};
    auto clean = [](const void *, size_t) {};
    smmu::buildTables(primary, clean);
    const char *why = nullptr;
    for (unsigned slot = 0; slot < smmu::kSlots; ++slot) {
      const uint64_t panel[] = {framePa + slot * 4096};
      CHECK(smmu::mapSlot(primary, slot, panel, 1, guardPa, clean, &why));
    }
    const auto old = root;
    CHECK(!arena.reserve(primary, leaves.data(), rootPa, clean));
    CHECK(!arena.reserve(primary, leaves.data(), leavesPa + 1, clean));
    CHECK(!arena.reserve(primary, leaves.data(), kXnuDramEnd - 4096, clean));
    auto &l2 = primary.page(smmu::kL2Page)[kSlotBase >> 21];
    l2 = 1;
    CHECK(!arena.reserve(primary, leaves.data(), leavesPa, clean) && l2 == 1);
    l2 = 0;
    CHECK(root == old);
    unsigned allCleans = 0;
    CHECK(arena.reserve(primary, leaves.data(), leavesPa, [&](const void *p, size_t n) {
      if (!allCleans++) CHECK(p == leaves.data() && n == kDmaTableBytes && l2 == 0);
      else CHECK(p == &l2 && n == kDmaTables * sizeof(uint64_t) && l2 == smmu::tableDesc(leavesPa));
    }));
    CHECK(allCleans == 2 && !arena.reserve(primary, leaves.data(), leavesPa, clean));
    const unsigned edge = (kSlotBase >> 21) + 512;
    for (unsigned i = 0; i < old.size(); ++i) {
      const uint64_t expected = i >= edge && i < edge + kDmaTables ?
                                smmu::tableDesc(leavesPa + uint64_t(i - edge) * 4096) : old[i];
      CHECK(root[i] == expected);
    }
    for (auto pte : leaves) CHECK(pte == 0);
    primarySnapshot = root;
  }

  Walk lookup(uint32_t iova) const
  {
    SmmuBank b{};
    b.tcr = smmu::kTcrS1;
    b.ttbr0lo = uint32_t(rootPa);
    b.ttbr0hi = uint32_t(rootPa >> 32);
    return walk(b, iova, [&](uint64_t pa) -> uint64_t {
      if (pa >= rootPa && pa - rootPa < smmu::kTableBytes) return root[(pa - rootPa) / 8];
      if (pa >= leavesPa && pa - leavesPa < kDmaTableBytes) return leaves[(pa - leavesPa) / 8];
      CHECK(false);
      return 0;
    });
  }

  void expect(unsigned slot, unsigned pages)
  {
    CHECK(pending == 0 && !barrierSeen);
    tlbiBase = slotIova(slot);
    tlbiPages = pages;
  }
  void clean(const void *p, size_t bytes)
  {
    const auto *pte = static_cast<const uint64_t *>(p);
    CHECK(!pending && root == primarySnapshot);
    CHECK(pte == leaves.data() + (tlbiBase - kSlotBase) / kDmaPage && bytes == tlbiPages * sizeof(uint64_t));
    ++cleans;
  }
  void wr64(uint32_t reg, uint64_t value)
  {
    const bool s1 = bank.stage == smmu::Stage::s1;
    CHECK(reg == cb + (s1 ? smmu::kTlbival : smmu::kTlbiipas2l));
    CHECK(value == ((s1 ? uint64_t(asid) << 48 : 0) | ((tlbiBase >> 12) + pending)));
    CHECK(!barrierSeen && pending++ < tlbiPages);
    ++writes;
  }
  void barrier()
  {
    CHECK(pending == tlbiPages && root == primarySnapshot);
    barrierSeen = true;
  }
  void wr(uint32_t reg, uint32_t value)
  {
    CHECK(barrierSeen && reg == cb + smmu::kTlbSync && value == UINT32_MAX);
    barrierSeen = false;
    pending = 0;
    ++syncs;
  }
  uint32_t rd(uint32_t reg)
  {
    CHECK(reg == cb + smmu::kTlbStatus);
    return timeout;
  }
  void delayUs(unsigned us) { CHECK(us == 1); ++delayed; }
};

void boundaries(smmu::Stage stage)
{
  Fixture f(stage);
  std::vector<uint64_t> pages(kMaxPages, framePa);
  CHECK(!f.arena.map(kSlotCount, pages.data(), 1, f.bank, asid, f));
  CHECK(!f.arena.map(0, nullptr, 1, f.bank, asid, f));
  CHECK(!f.arena.map(0, pages.data(), 0, f.bank, asid, f));
  CHECK(!f.arena.map(0, pages.data(), kMaxPages + 1, f.bank, asid, f));
  for (const uint64_t bad : {framePa + 1, uint64_t(kXnuDramBase - 4096), uint64_t(kXnuDramEnd)}) {
    pages.back() = bad;
    CHECK(!f.arena.map(0, pages.data(), kMaxPages, f.bank, asid, f));
  }
  CHECK(!f.arena.owns(0) && !f.cleans && !f.writes && !f.syncs);
  pages.back() = framePa + 0x1000;
  f.expect(0, kMaxPages);
  CHECK(f.arena.map(0, pages.data(), unsigned(pages.size()), f.bank, asid, f));
  CHECK(!f.arena.map(0, pages.data(), 1, f.bank, asid, f));
  CHECK(!f.lookup(slotIova(0) - 1).ok);
  CHECK(f.lookup(slotIova(0)).pa == framePa);
  CHECK(f.lookup(slotIova(0) + (kMaxPages - 1) * kDmaPage).pa == pages.back());
  CHECK(!f.lookup(slotIova(0) + kMaxPages * kDmaPage).ok);
  CHECK(!f.lookup(slotIova(1) - 1).ok);
  const auto ptes = f.leaves;
  CHECK(!f.arena.retire(false, f.bank, asid, f) && f.arena.owns(0));
  CHECK(f.leaves == ptes && f.syncs == 1);
  f.timeout = true;
  CHECK(!f.arena.retire(true, f.bank, asid, f) && f.arena.owns(0));
  CHECK(!f.lookup(slotIova(0)).ok && f.delayed == 5000 && f.cleans == 2);
  CHECK(!f.arena.map(0, pages.data(), 1, f.bank, asid, f));
  f.timeout = false;
  CHECK(f.arena.retire(true, f.bank, asid, f) && !f.arena.owns(0));
  CHECK(f.cleans == 2 && f.syncs == 3 && f.root == f.primarySnapshot);
  CHECK(f.lookup(kSplash).pa == kSplash);
  for (unsigned i = 0; i < smmu::kSlots; ++i) {
    CHECK(f.lookup(smmu::slotIova(i)).pa == framePa + i * 4096);
    CHECK(f.lookup(smmu::slotIova(i) + kDmaPage).pa == guardPa);
  }

  // A failed publish also keeps the span until a synchronized cleanup, even
  // when the attempt never reached any fetch pipe.
  f.expect(1, 1);
  f.timeout = true;
  CHECK(!f.arena.map(1, pages.data(), 1, f.bank, asid, f) && f.arena.owns(1));
  CHECK(f.lookup(slotIova(1)).pa == framePa);
  CHECK(!smmu::descWritable(stage, f.leaves[kSlotPages + 1]));
  CHECK(!f.lookup(slotIova(1) + kDmaPage).ok);
  f.timeout = false;
  CHECK(f.arena.retire(true, f.bank, asid, f) && !f.arena.owns(1));
  CHECK(!f.lookup(slotIova(1)).ok && f.root == f.primarySnapshot);
}
}  // namespace

int main()
{
  boundaries(smmu::Stage::s1);
  boundaries(smmu::Stage::s2);
  std::printf("PianoDpu shared MDSS SMMU: %u checks, 0 failures\n", checks);
}
