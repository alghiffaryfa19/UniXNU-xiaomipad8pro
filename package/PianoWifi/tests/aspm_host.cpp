// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the run-time ASPM L1 switch (WifiAspm.h): the order of the writes on both ends, the status half never written
// back, the capability gate, the read-back and the undo when the endpoint stops answering, the turn's decision, the root-only
// clear at level 8's end, and the LTSSM sampling.
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. aspm_host.cpp -o /tmp/aspm_host && /tmp/aspm_host
#include <cstdio>
#include <cstring>
#include <vector>
#include "WifiAspm.h"

using namespace pianowifi;

static int failures;
#define CHECK(x)                                                         \
  do {                                                                   \
    if (!(x)) {                                                          \
      ++failures;                                                        \
      std::printf("aspm_host: FAILED %s (line %d)\n", #x, __LINE__);     \
    }                                                                    \
  } while (0)

constexpr uint32_t kRootExp = 0x70, kEpExp = 0x70, kEpId = 0x110e17cbu;

struct Write {
  char who;   // 'r' root port, 'e' endpoint
  uint32_t off, value;
};

struct Fake {
  uint32_t root[1024] = {}, ep[1024] = {};
  std::vector<Write> writes;
  bool epGoneAfterEnable = false;   // the endpoint stops answering once its L1 enable is written
  bool epGone = false;
  bool epIgnoresCtl = false;        // the endpoint's LNKCTL write does not take
};

static uint32_t rootRead(void *c, uint32_t off) { return static_cast<Fake *>(c)->root[off / 4]; }
static void rootWrite(void *c, uint32_t off, uint32_t v)
{
  Fake &f = *static_cast<Fake *>(c);
  f.writes.push_back({'r', off, v});
  // the status half is write-1-to-clear: a 1 written there would clear the bits it covers
  f.root[off / 4] = (f.root[off / 4] & ~(v & 0xc0000000u) & 0xffff0000u) | (v & 0xffffu);
}
static uint32_t epRead(void *c, uint32_t off)
{
  Fake &f = *static_cast<Fake *>(c);
  return f.epGone ? 0xffffffffu : f.ep[off / 4];
}
static void epWrite(void *c, uint32_t off, uint32_t v)
{
  Fake &f = *static_cast<Fake *>(c);
  f.writes.push_back({'e', off, v});
  if (f.epGone) return;
  if (off == kEpExp + kAspmLinkCtl && f.epIgnoresCtl) return;
  f.ep[off / 4] = (f.ep[off / 4] & ~(v & 0xc0000000u) & 0xffff0000u) | (v & 0xffffu);
  if (off == kEpExp + kAspmLinkCtl && (v & kAspmCtlL1) && f.epGoneAfterEnable) f.epGone = true;
}

static void setup(Fake &f, bool rootL1 = true, bool epL1 = true)
{
  f.ep[0] = kEpId;
  // LNKCAP: Gen3 x2, ASPM support L0s+L1 (or L0s only); LNKCTL: common clock (bit 6), status with both W1C bits set
  f.root[(kRootExp + kAspmLinkCap) / 4] = 0x00000023u | (rootL1 ? 3u : 1u) << 10;
  f.ep[(kEpExp + kAspmLinkCap) / 4] = 0x00000023u | (epL1 ? 3u : 1u) << 10;
  f.root[(kRootExp + kAspmLinkCtl) / 4] = 0xc0220040u;
  f.ep[(kEpExp + kAspmLinkCtl) / 4] = 0xc0220040u;
}

static AspmIo io(Fake &f) { return {&f, rootRead, rootWrite, epRead, epWrite}; }

static void enableThenDisable()
{
  Fake f;
  setup(f);
  AspmState s;
  CHECK(aspmDue(s, true));
  CHECK(aspmApply(s, io(f), kRootExp, kEpExp, kEpId, true) == kAspmOn);
  CHECK(s.applied == 1 && s.changes == 1 && !s.blocked);
  // the root port first, then the endpoint; L1 only (bit 1), L0s (bit 0) never; the other control bits kept; status half 0
  CHECK(f.writes.size() == 2);
  CHECK(f.writes[0].who == 'r' && f.writes[0].off == kRootExp + kAspmLinkCtl && f.writes[0].value == 0x0042u);
  CHECK(f.writes[1].who == 'e' && f.writes[1].off == kEpExp + kAspmLinkCtl && f.writes[1].value == 0x0042u);
  CHECK((f.root[(kRootExp + kAspmLinkCtl) / 4] & 0xc0000000u) == 0xc0000000u);   // W1C status untouched
  CHECK(s.rootCtl == 0x0042u && s.endpointCtl == 0x0042u);
  CHECK(!aspmDue(s, true));   // met: nothing more to do
  f.writes.clear();
  CHECK(aspmDue(s, false));
  CHECK(aspmApply(s, io(f), kRootExp, kEpExp, kEpId, false) == kAspmOff);
  // the endpoint first, then the root port
  CHECK(f.writes.size() == 2);
  CHECK(f.writes[0].who == 'e' && f.writes[0].value == 0x0040u);
  CHECK(f.writes[1].who == 'r' && f.writes[1].value == 0x0040u);
  CHECK(s.applied == 0 && s.changes == 2);
  CHECK(!aspmDue(s, false));
}

static void unsupportedIsRefusedOnce()
{
  for (int side = 0; side < 2; ++side) {
    Fake f;
    setup(f, side != 0, side == 0);
    AspmState s;
    CHECK(aspmDue(s, true));
    CHECK(aspmApply(s, io(f), kRootExp, kEpExp, kEpId, true) == kAspmUnsupported);
    CHECK(f.writes.empty());
    CHECK(s.applied == 0 && s.refused);
    CHECK(!aspmDue(s, true));    // not retried every turn
    CHECK(!aspmDue(s, false));   // withdrawn: refused cleared, nothing to undo
    CHECK(!s.refused);
    CHECK(aspmDue(s, true));     // asked again: tried again
  }
}

static void endpointLostAfterEnable()
{
  Fake f;
  setup(f);
  f.epGoneAfterEnable = true;
  AspmState s;
  CHECK(aspmApply(s, io(f), kRootExp, kEpExp, kEpId, true) == kAspmFailed);
  CHECK(s.blocked && s.applied == 0 && s.failures == 1);
  // root on, endpoint on (it then vanished), the root port's half undone; nothing more written to a gone endpoint
  CHECK(f.writes.size() == 3);
  CHECK(f.writes[2].who == 'r' && (f.writes[2].value & kAspmCtlMask) == 0);
  CHECK((f.root[(kRootExp + kAspmLinkCtl) / 4] & kAspmCtlMask) == 0);
  CHECK(!aspmDue(s, true));   // blocked for the boot
  CHECK(!aspmDue(s, false));
  aspmNewPass(s);
  CHECK(!aspmDue(s, true));   // even after a new pass
}

static void endpointWriteDoesNotTake()
{
  Fake f;
  setup(f);
  f.epIgnoresCtl = true;
  AspmState s;
  CHECK(aspmApply(s, io(f), kRootExp, kEpExp, kEpId, true) == kAspmFailed);
  CHECK(s.blocked && s.applied == 0);
  // undo: the endpoint (it answers) first, then the root port
  CHECK(f.writes.size() == 4);
  CHECK(f.writes[2].who == 'e' && (f.writes[2].value & kAspmCtlMask) == 0);
  CHECK(f.writes[3].who == 'r' && (f.writes[3].value & kAspmCtlMask) == 0);
  CHECK((f.root[(kRootExp + kAspmLinkCtl) / 4] & kAspmCtlMask) == 0);
}

static void noLink()
{
  Fake f;
  setup(f);
  AspmState s;
  CHECK(aspmApply(s, io(f), 0, kEpExp, kEpId, true) == kAspmNoLink);
  CHECK(f.writes.empty() && s.refused);
  Fake g;
  setup(g);
  g.epGone = true;
  AspmState t;
  CHECK(aspmApply(t, io(g), kRootExp, kEpExp, kEpId, true) == kAspmNoLink);
  CHECK(g.writes.empty() && t.applied == 0);
  // on, then the endpoint vanishes, then off is asked: only the root port is written
  Fake h;
  setup(h);
  AspmState u;
  CHECK(aspmApply(u, io(h), kRootExp, kEpExp, kEpId, true) == kAspmOn);
  h.writes.clear();
  h.epGone = true;
  CHECK(aspmApply(u, io(h), kRootExp, kEpExp, kEpId, false) == kAspmNoLink);
  CHECK(h.writes.size() == 1 && h.writes[0].who == 'r' && (h.writes[0].value & kAspmCtlMask) == 0);
  CHECK(u.applied == 0 && !u.refused);
}

static void rootOffAtEnd()
{
  Fake f;
  setup(f);
  AspmState s;
  aspmRootOff(s, io(f), kRootExp);   // nothing applied: nothing written
  CHECK(f.writes.empty());
  CHECK(aspmApply(s, io(f), kRootExp, kEpExp, kEpId, true) == kAspmOn);
  f.writes.clear();
  aspmRootOff(s, io(f), kRootExp);
  CHECK(f.writes.size() == 1 && f.writes[0].who == 'r' && f.writes[0].value == 0x0040u);
  CHECK(s.applied == 0);
  aspmNewPass(s);
  CHECK(aspmDue(s, true));   // the next pass enables again
}

static void sampling()
{
  AspmState s;
  aspmSample(s, 0x00000014u);
  aspmSample(s, 0xabcd0014u);
  aspmSample(s, 0x00000011u);
  aspmSample(s, 0x00000012u);
  aspmSample(s, 0x00000054u);   // bits above 5:0 ignored: 0x14
  CHECK(s.samples == 5 && s.l1 == 3 && s.l0 == 1 && s.other == 1);
  CHECK(std::strcmp(aspmOutcomeName(kAspmOn), "on") == 0 && std::strcmp(aspmOutcomeName(99), "none") == 0);
}

static void offIsInert()
{
  // the default: never asked, never applied: no turn is due, so the driver writes and reads nothing
  AspmState s;
  for (int i = 0; i < 1000; ++i) CHECK(!aspmDue(s, false));
  CHECK(s.changes == 0 && s.samples == 0);
}

int main()
{
  enableThenDisable();
  unsupportedIsRefusedOnce();
  endpointLostAfterEnable();
  endpointWriteDoesNotTake();
  noLink();
  rootOffAtEnd();
  sampling();
  offIsInert();
  if (failures) {
    std::printf("aspm_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("aspm_host: all checks passed\n");
  return 0;
}
