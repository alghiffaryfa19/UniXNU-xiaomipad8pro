// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of package/include/PianoBootGuardSdam.h against a model of one SPMI channel pair
// (observer + owner) on a 256-byte SDAM:
//   - readByte never touches the owner channel and returns exact byte 0x4A
//   - clear is refused before any owner store when writes are disabled, byte is foreign,
//     byte is already 0x00, or APID is not EE 0's
//   - clear over every ours byte (0x50..0x5F) writes 0x00 to byte 0x4A only and verifies readback
//   - denied write, dropped write, corrupt readback, and unreadable observer are reported
#include <cstdio>
#include "../../include/PianoBootGuardSdam.h"

static int fails, checks;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++fails; std::printf("FAIL %d: ", __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

namespace pbg = pianobootguard;
namespace ps = pianospmi;

struct Model {
  uint8_t sdam[256];
  uint32_t obsStatus = 0, obsR0 = 0, obsR1 = 0;
  uint32_t chnStatus = 0, chnW0 = 0, chnW1 = 0;
  unsigned ownerStores = 0, ownerWrites = 0;
  int failObsReads = 0;
  bool denyWrite = false, dropWrite = false, corruptReadBack = false;
  unsigned writesDone = 0;

  Model() { for (int i = 0; i < 256; ++i) sdam[i] = uint8_t(i * 5 + 11); sdam[0x4A] = 0; }

  void obsCommand(uint32_t v)
  {
    const unsigned op = v >> 27, reg = (v >> 4) & 0xff, n = (v & 7) + 1;
    obsR0 = obsR1 = 0;
    if (op != ps::kOpExtReadL || reg + n > 256) { obsStatus = ps::kDone | ps::kFailure; return; }
    if (failObsReads > 0) { --failObsReads; obsStatus = ps::kDone | ps::kFailure; return; }
    for (unsigned b = 0; b < n; ++b) {
      uint8_t x = sdam[reg + b];
      if (corruptReadBack && writesDone && reg + b == 0x4A) x ^= 0x01;
      (b < 4 ? obsR0 : obsR1) |= uint32_t(x) << (8 * (b & 3));
    }
    obsStatus = ps::kDone;
  }
  void chnCommand(uint32_t v)
  {
    const unsigned op = v >> 27, reg = (v >> 4) & 0xff, n = (v & 7) + 1;
    ++ownerWrites;
    if (op != ps::kOpExtWriteL || reg + n > 256) { chnStatus = ps::kDone | ps::kFailure; return; }
    if (denyWrite) { chnStatus = ps::kDone | ps::kDenied; return; }
    if (!dropWrite)
      for (unsigned b = 0; b < n; ++b) sdam[reg + b] = uint8_t((b < 4 ? chnW0 : chnW1) >> (8 * (b & 3)));
    ++writesDone;
    chnStatus = ps::kDone;
  }
};

struct Bound {
  Model &m;
  uint32_t obsRd(uint32_t off) { return off == ps::kStatus ? m.obsStatus : off == ps::kRdata0 ? m.obsR0 : off == ps::kRdata1 ? m.obsR1 : 0; }
  void obsWr(uint32_t off, uint32_t v) { if (off == ps::kCmd) m.obsCommand(v); }
  uint32_t chnRd(uint32_t off) { return off == ps::kStatus ? m.chnStatus : 0; }
  void chnWr(uint32_t off, uint32_t v)
  {
    ++m.ownerStores;
    if (off == ps::kWdata0) m.chnW0 = v;
    else if (off == ps::kWdata1) m.chnW1 = v;
    else if (off == ps::kCmd) m.chnCommand(v);
  }
};

static pbg::Outcome doClear(Model &m, bool owner = true, bool allow = true)
{
  Bound b{m};
  return pbg::clear([&](uint32_t o) { return b.obsRd(o); }, [&](uint32_t o, uint32_t v) { b.obsWr(o, v); },
                    [&](uint32_t o) { return b.chnRd(o); }, [&](uint32_t o, uint32_t v) { b.chnWr(o, v); },
                    [](unsigned) {}, owner, allow);
}

static bool othersKept(const Model &m, const Model &ref)
{
  for (int i = 0; i < 256; ++i)
    if (i != 0x4A && m.sdam[i] != ref.sdam[i]) return false;
  return true;
}

int main()
{
  // Read-only survey read
  {
    Model m;
    Bound b{m};
    m.sdam[0x4A] = 0x56;
    uint8_t got = 0;
    CHECK(pbg::readByte([&](uint32_t o) { return b.obsRd(o); }, [&](uint32_t o, uint32_t v) { b.obsWr(o, v); }, [](unsigned) {}, &got),
          "readByte succeeded");
    CHECK(got == 0x56 && m.ownerStores == 0, "readByte got %#04x, ownerStores=%u", got, m.ownerStores);
    m.failObsReads = 100;
    CHECK(!pbg::readByte([&](uint32_t o) { return b.obsRd(o); }, [&](uint32_t o, uint32_t v) { b.obsWr(o, v); }, [](unsigned) {}, &got),
          "readByte fails on dead observer");
  }

  // Refusals before any owner-channel store
  {
    Model m;
    m.sdam[0x4A] = 0x51;
    pbg::Outcome o = doClear(m, true, false);
    CHECK(o.status == pbg::Status::writeDisabled && m.ownerStores == 0 && m.sdam[0x4A] == 0x51,
          "writes disabled: refused before store");
    o = doClear(m, false, true);
    CHECK(o.status == pbg::Status::notOwner && m.ownerStores == 0 && m.sdam[0x4A] == 0x51,
          "not EE 0 owner: refused before store");
    m.sdam[0x4A] = 0x00;
    o = doClear(m, true, true);
    CHECK(o.status == pbg::Status::unchanged && m.ownerStores == 0,
          "already 0x00: unchanged, no store");
    m.sdam[0x4A] = 0xA1;
    o = doClear(m, true, true);
    CHECK(o.status == pbg::Status::notOurs && m.ownerStores == 0 && m.sdam[0x4A] == 0xA1,
          "foreign byte: refused before store");
    m.sdam[0x4A] = 0x51;
    m.failObsReads = 100;
    o = doClear(m, true, true);
    CHECK(o.status == pbg::Status::readFailed && m.ownerStores == 0,
          "unreadable observer: refused before store");
  }

  // Write errors
  {
    Model d;
    d.sdam[0x4A] = 0x51;
    d.denyWrite = true;
    pbg::Outcome o = doClear(d);
    CHECK(o.status == pbg::Status::writeFailed && d.sdam[0x4A] == 0x51, "denied write reported");

    Model dr;
    dr.sdam[0x4A] = 0x56;
    dr.dropWrite = true;
    o = doClear(dr);
    CHECK(o.status == pbg::Status::readBackMismatch && o.after == 0x56, "dropped write -> readback mismatch");

    Model c;
    c.sdam[0x4A] = 0x58;
    c.corruptReadBack = true;
    o = doClear(c);
    CHECK(o.status == pbg::Status::readBackMismatch && o.after == 0x01, "corrupt readback reported");
  }

  // Exhaustive over all 256 byte values
  for (unsigned v = 0; v < 256; ++v) {
    Model m;
    const Model ref;
    m.sdam[0x4A] = uint8_t(v);
    const pbg::Outcome o = doClear(m, true, true);
    if (!piano_bootguard_ours(v)) {
      CHECK(o.status == pbg::Status::notOurs && m.sdam[0x4A] == v && m.ownerStores == 0,
            "foreign %#04x must be untouched", v);
    } else if (v == 0x00u) {
      CHECK(o.status == pbg::Status::unchanged && m.sdam[0x4A] == 0 && m.ownerStores == 0,
            "baseline 0x00 unchanged");
    } else {
      CHECK(o.status == pbg::Status::ok && o.before == v && o.after == 0x00u && m.sdam[0x4A] == 0x00u &&
            m.ownerWrites == 1 && othersKept(m, ref),
            "ours %#04x cleared to 0x00 without touching neighbours", v);
    }
  }

  std::printf("%s: bootguard_sdam_host %d checks, %d failures\n", fails ? "FAIL" : "PASS", checks, fails);
  return fails != 0;
}
