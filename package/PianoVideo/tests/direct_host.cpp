// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Direct output (VideoDirect.h): the layout predicate against CoreVideo's measured layouts, the leaf retargeting walked as
// the SMMU would, and the slot choice.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../../include direct_host.cpp -o /tmp/direct_host && /tmp/direct_host
#include <cstdio>
#include <cstring>
#include <vector>
#include "VideoDirect.h"
#include "VideoDecodeControls.h"
using namespace pianovideo;
using namespace pianovideo::session;
static unsigned failures = 0;
#define CHECK(x)                                                                                                                           \
  do {                                                                                                                                     \
    if (!(x)) {                                                                                                                            \
      std::printf("FAIL line %u: %s\n", __LINE__, #x);                                                                                     \
      ++failures;                                                                                                                          \
    }                                                                                                                                      \
  } while (0)

static DirectSurface surface(uint64_t size, uint64_t p0, uint64_t s0, uint64_t p1, uint64_t s1)
{
  DirectSurface s;
  s.size = size; s.offset[0] = p0; s.stride[0] = s0; s.offset[1] = p1; s.stride[1] = s1;
  return s;
}

static void attributeTests()
{
  // The VPU's stride alignment and scanline count (VideoGeometry.h) as CoreVideo attributes.
  for (uint32_t depth : {8u, 10u})
    for (uint32_t h : {240u, 256u, 720u, 1080u, 1088u, 2160u}) {
      const DirectAttributes a = directAttributes(h, depth);
      HevcGeometry g;
      CHECK(g.configure(3840 >= h * 16 / 9 ? ((h * 16 / 9 + 1) & ~1u) : 3840, h, depth));
      CHECK(a.planeAlignment == 4096 && a.bytesPerRowAlignment == (depth == 10 ? 256u : 128u));
      CHECK(h + a.extendedPixelsBottom == g.scanlines && g.stride % a.bytesPerRowAlignment == 0);
      // Plane 0 of height + extension rows is a 4 KiB multiple, so PlaneAlignment 4096 adds nothing between the planes.
      CHECK((uint64_t(g.stride) * g.scanlines) % 4096 == 0 && g.uvOffset == g.stride * g.scanlines);
    }
  AvcGeometry avc;
  CHECK(avc.configure(1920, 1080) && 1080 + directAttributes(1080, 8).extendedPixelsBottom == avc.scanlines && avc.stride % 128 == 0);
}

static void planTests()
{
  // Layouts printed by CoreVideo (a CVPixelBufferPool with these attributes on a Mac) for the sizes below.
  HevcGeometry k4;
  CHECK(k4.configure(3840, 2160, 10) && k4.stride == 7680 && k4.scanlines == 2176 && k4.raw == 25067520);
  // 3840x2160 x420, row alignment 256, plane alignment 4096, 16 extended rows: the VPU's layout.
  DirectPlan p = directPlan(surface(25073536, 4096, 7680, 16715776, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(!p.refused && p.offset == 4096 && p.pages == 6120 && uint64_t(p.pages) * 4096 == k4.raw);
  // The same with plane alignment 16384: one more whole frame in the allocation, still only the slot's 6120.
  p = directPlan(surface(25090816, 16384, 7680, 16728064, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(!p.refused && p.offset == 16384 && p.pages == 6120);
  // Today's attributes (64 / 256, no extension): plane 0 at 512.
  p = directPlan(surface(24891904, 512, 7680, 16589312, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(p.refused && !std::strcmp(p.refused, "plane-0-not-on-4KiB") && !p.pages);
  // Page-aligned but without the extended rows: UV 16 rows early.
  p = directPlan(surface(24909376, 16384, 7680, 16613376, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(p.refused && !std::strcmp(p.refused, "uv-offset"));
  // A different row length, a short allocation, a partial last frame.
  CHECK(directPlan(surface(25073536, 4096, 7744, 16715776, 7744), k4.stride, k4.scanlines, k4.raw).refused);
  CHECK(directPlan(surface(25073536, 4096, 7680, 16715776, 7744), k4.stride, k4.scanlines, k4.raw).refused);
  p = directPlan(surface(4096 + 25067520 - 1, 4096, 7680, 16715776, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(p.refused && !std::strcmp(p.refused, "short"));
  // 3840x2160 420v (row alignment 128): plane 1 at 3840 x 2176 after plane 0.
  HevcGeometry k4n;
  CHECK(k4n.configure(3840, 2160, 8) && k4n.stride == 3840 && k4n.raw == 12533760);
  p = directPlan(surface(4096 + 12533760 + 2048, 4096, 3840, 4096 + 8355840, 3840), k4n.stride, k4n.scanlines, k4n.raw);
  CHECK(!p.refused && p.pages == 3060);
  // 1920x1080: P010 and NV12, AVC NV12.
  HevcGeometry hd;
  CHECK(hd.configure(1920, 1080, 10) && hd.stride == 3840 && hd.scanlines == 1088);
  p = directPlan(surface(4096 + 6266880, 4096, 3840, 4096 + 4177920, 3840), hd.stride, hd.scanlines, hd.raw);
  CHECK(!p.refused && p.pages == hd.raw / 4096);
  AvcGeometry avc;
  CHECK(avc.configure(1920, 1080) && avc.stride == 1920 && avc.scanlines == 1088 && avc.raw == 3133440);
  p = directPlan(surface(4096 + 3133440, 4096, 1920, 4096 + 2088960, 1920), avc.stride, avc.scanlines, avc.raw);
  CHECK(!p.refused && p.pages == 765);
  // The tablet's known 1080p 420v layout of today (plane 0 at 512): copied.
  CHECK(directPlan(surface(3114784, 512, 1920, 2074112, 1920), avc.stride, avc.scanlines, avc.raw).refused);
  // Nonsense geometry never plans.
  CHECK(directPlan(surface(1 << 26, 4096, 7680, 4096 + 7680 * 2160, 7680), 7680, 2160, 24883200).refused);   // scanlines not 32
  CHECK(directPlan(surface(1 << 26, 4096, 0, 4096, 0), 0, 2176, 25067520).refused);
}

static void retargetTests()
{
  Layout layout;
  CHECK(layout.initHevc(3840, 2176, 10));
  const uint32_t arenaBytes = layout.arenaBytes();
  const unsigned tablePages = vsmmu::sessionTablePages(arenaBytes);
  CHECK(tablePages);
  std::vector<uint64_t> words(tablePages * 512), pages(arenaBytes / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = 0x900000000ull + 4096ull * i;
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = 0x8d0000000ull + 4096ull * i;
  vsmmu::Tables tables{words.data(), 0x8e0000000ull, tablePages};
  CHECK(vsmmu::build(tables, uc.data(), unsigned(uc.size()), 0x8e1000000ull));
  CHECK(buildArena(tables, layout, pages.data(), arenaBytes));
  const std::vector<uint64_t> pristine = words;
  const Buffer &slot = *layout.find(Raw, 3), &dpb = *layout.find(Dpb, 4), &next = *layout.find(Raw, 4);
  const unsigned slotPages = (slot.capacity + 4095) / 4096;
  CHECK(slotPages == 6120);
  // A destination: scattered XNU frames (a surface is not contiguous), shorter than the slot by two frames.
  std::vector<uint64_t> foreign(slotPages - 2);
  for (unsigned i = 0; i < foreign.size(); ++i) foreign[i] = 0xa00000000ull + 4096ull * ((i * 7919u) % 100003u);
  unsigned first = 0, leaves = 0;
  CHECK(retargetRaw(tables, layout, slot, pages.data(), foreign.data(), unsigned(foreign.size()), &first, &leaves));
  CHECK(leaves == slotPages && first == vsmmu::kTablePages * 512 + slot.off / 4096);
  for (unsigned i = 0; i < slotPages; ++i)
    CHECK(vsmmu::walk(tables, slot.iova() + 4096 * i) == (i < foreign.size() ? foreign[i] : pages[slot.off / 4096 + i]));
  // Only this slot's leaves changed: its guard is still invalid, the neighbours still name the arena.
  CHECK(!vsmmu::walk(tables, slot.iova() + ((slot.capacity + 16383) & ~16383u)));
  CHECK(vsmmu::walk(tables, dpb.iova()) == pages[dpb.off / 4096] && vsmmu::walk(tables, next.iova()) == pages[next.off / 4096]);
  unsigned changed = 0;
  for (unsigned i = 0; i < words.size(); ++i) changed += words[i] != pristine[i];
  CHECK(changed == foreign.size());
  // Restore: the table is the session's own again, bit for bit.
  CHECK(retargetRaw(tables, layout, slot, pages.data(), nullptr, 0));
  CHECK(words == pristine);
  // Refusals change nothing: a frame outside XNU's RAM, an unaligned one, too many, not a RAW slot, no list.
  std::vector<uint64_t> bad = foreign;
  bad[100] = 0x80000000ull;
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), bad.data(), unsigned(bad.size())) && words == pristine);
  bad = foreign; bad[5] |= 0x800;
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), bad.data(), unsigned(bad.size())) && words == pristine);
  bad = foreign; bad[0] = kXnuDramEnd;
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), bad.data(), unsigned(bad.size())) && words == pristine);
  std::vector<uint64_t> many(slotPages + 1, 0xa00000000ull);
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), many.data(), unsigned(many.size())) && words == pristine);
  CHECK(!retargetRaw(tables, layout, dpb, pages.data(), foreign.data(), 16) && words == pristine);
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), nullptr, 16) && words == pristine);
  CHECK(!retargetRaw(tables, layout, slot, nullptr, foreign.data(), 16) && words == pristine);
  // A whole slot, then another destination over it, then the arena slot's neighbour: independent.
  std::vector<uint64_t> full(slotPages), other(slotPages);
  for (unsigned i = 0; i < slotPages; ++i) { full[i] = 0xb00000000ull + 4096ull * i; other[i] = 0xb80000000ull + 4096ull * (slotPages - i); }
  CHECK(retargetRaw(tables, layout, slot, pages.data(), full.data(), slotPages));
  CHECK(retargetRaw(tables, layout, next, pages.data(), other.data(), slotPages));
  CHECK(vsmmu::walk(tables, slot.iova() + slot.capacity - 1) == full[slotPages - 1] + 4095);
  CHECK(vsmmu::walk(tables, next.iova()) == other[0]);
  CHECK(retargetRaw(tables, layout, slot, pages.data(), other.data(), slotPages) && vsmmu::walk(tables, slot.iova()) == other[0]);
  CHECK(retargetRaw(tables, layout, slot, pages.data(), nullptr, 0) && retargetRaw(tables, layout, next, pages.data(), nullptr, 0));
  CHECK(words == pristine);
}

static void secondRetargetTest()
{
  Layout layout;
  CHECK(layout.initHevc(3840,2176,10,8) && layout.setBase(kSecondArenaBase));
  layout.apertureBytes = kDualSessionBytes;
  std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages * 512), pages(kDualSessionBytes / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = 0x900000000ull + 4096ull * i;
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = 0x8d0000000ull + 4096ull * i;
  vsmmu::Tables tables{words.data(),0x8e0000000ull,vsmmu::kMaxSessionTablePages};
  CHECK(vsmmu::build(tables,uc.data(),uc.size(),0x8e1000000ull));
  CHECK(buildArena(tables,layout,pages.data(),kWideReservationBytes));
  const std::vector<uint64_t> pristine = words;
  const Buffer &slot = *layout.find(Raw,0);
  const unsigned count = slot.capacity / 4096;
  std::vector<uint64_t> foreign(count,0xa00000000ull);
  unsigned first = 0, leaves = 0;
  CHECK(retargetRaw(tables,layout,slot,pages.data(),foreign.data(),count,&first,&leaves));
  CHECK(first == vsmmu::kTablePages * 512 + (kDualSessionBytes + slot.off) / 4096 && leaves == count);
  CHECK(vsmmu::walk(tables,slot.iova()) == foreign[0]);
  CHECK(retargetRaw(tables,layout,slot,pages.data(),nullptr,0) && words == pristine);
}

static void slotTests()
{
  DirectSlots s;
  bool busy[DirectSlots::Max] = {};
  // Slot 0 is the arena's: with two slots the only destination slot is 1.
  CHECK(s.choose(0x11, 2, busy) == 1);
  s.identity[1] = 0x11;
  CHECK(s.choose(0x11, 2, busy) == 1 && s.choose(0x22, 2, busy) == 1);   // one slot: the newcomer replaces
  CHECK(s.choose(0, 8, busy) == -1 && s.choose(0x11, DirectSlots::Max + 1, busy) == -1);
  // Eight slots (the Aerial's N): unused slots first, then the destination that is already installed.
  s = DirectSlots{};
  for (uint64_t key = 1; key <= 7; ++key) {
    const int slot = s.choose(key, 8, busy);
    CHECK(slot >= 1 && slot <= 7 && !s.identity[slot]);
    s.identity[slot] = key;
  }
  for (uint64_t key = 1; key <= 7; ++key) {
    const int slot = s.choose(key, 8, busy);
    CHECK(slot >= 1 && s.identity[slot] == key);
  }
  // An eighth destination takes the least recently used one (key 1 was touched first in the second round).
  int victim = s.choose(99, 8, busy);
  CHECK(victim >= 1 && s.identity[victim] == 1);
  s.identity[victim] = 99;
  // A busy slot (queued or lent) is never chosen, even for its own destination; with all busy there is none.
  int home = -1;
  for (int i = 1; i < 8; ++i) if (s.identity[i] == 5) home = i;
  busy[home] = true;
  const int moved = s.choose(5, 8, busy);
  CHECK(moved >= 1 && moved != home);
  for (bool &b : busy) b = true;
  CHECK(s.choose(5, 8, busy) == -1);
}

static void syncTraceTests()
{
  struct Hardware {
    uint64_t addresses[2] = {};
    unsigned writes=0, logs=0;
    uint32_t status=0;
    void wr(uint64_t addr,uint32_t value){CHECK(writes<2 && value==0xffffffffu);addresses[writes++]=addr;}
    uint32_t rd(uint64_t){return status;}
    void delayUs(unsigned){}
    void note(const char *,...){++logs;}
  };
  for(bool quiet:{true,false}) for(bool fail:{false,true}){
    Hardware hw;
    WriteLog log{};
    Ops<Hardware> ops(hw,log);
    ops.traceSmmu=true;
    hw.status=fail;
    decodeQuiet=quiet;
    const uint32_t bank=0x10000;
    CHECK(vsmmu::tlbSync(ops,bank,frameLogging())==!fail);
    CHECK(hw.writes==2 && hw.addresses[0]==kSmmu+bank+vsmmu::kTlbiAll && hw.addresses[1]==kSmmu+bank+vsmmu::kTlbSync);
    CHECK(ops.smmuStores==2 && log.logged==2 && ops.polls==1 && ops.timeouts==unsigned(fail));
    CHECK(hw.logs==(quiet?unsigned(fail):5u));
  }
  decodeQuiet=1;
}
int main()
{
  syncTraceTests();
  attributeTests();
  planTests();
  retargetTests();
  secondRetargetTest();
  slotTests();
  if (failures) {
    std::printf("direct_host: %u check(s) failed\n", failures);
    return 1;
  }
  std::printf("direct_host: attributes, plan, retarget and slots ok\n");
  return 0;
}
