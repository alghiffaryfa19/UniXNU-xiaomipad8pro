// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "UfsModel.h"
#include "../RootWindowRead.h"
#include "../RootDirectRead.h"
#include <algorithm>
#include <chrono>

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t kAbsolute = 16 * 4096, kPhys = 0x880000000ULL, kLimit = 1ULL << 36;
constexpr uint64_t kSegmentBytes = 64U << 10;

struct Window {
  std::vector<uint8_t> media, client, bounce;
  uint64_t clientAt = 0, holeAt = UINT64_MAX;
  uint64_t copied = 0, direct = 0;
  unsigned prepares = 0, completes = 0, maps = 0, flushes = 0, commands = 0, bounces = 0, verified = 0;
  unsigned failCommand = 0, failBounce = 0;
  bool allowPrepare = true, prepared = false, held = false;
  enum class Fault { None, Refused, Completed, Live } fault = Fault::None;
  Clock::duration copyTime {};
  bool measureCopy = false;

  explicit Window (size_t size) : media (size), client (size, 0xee), bounce (kXferMax) {
    for (size_t at = 0; at < size; ++at) media[at] = static_cast<uint8_t> ((at * 2654435761ULL) >> 13);
  }
  bool prepare () {
    ++prepares;
    assert (!prepared);
    prepared = allowPrepare;
    return prepared;
  }
  void complete () {
    assert (prepared);
    ++completes;
    prepared = false;
  }
  uint64_t operator() (uint64_t at, uint64_t *length) {
    assert (prepared);
    ++maps;
    if (at >= holeAt || clientAt + at >= client.size ()) return 0;
    // Segment boundaries can divide physically contiguous pages, as an IOKit UPL boundary does.
    *length = std::min ({ kSegmentBytes - at % kSegmentBytes, holeAt - at, uint64_t (client.size ()) - clientAt - at });
    return kPhys + clientAt + at;
  }
  void flush (const UfsPrd *, unsigned) {
    assert (prepared);
    ++flushes;
  }
  void account (uint64_t bytes) { direct += bytes; }
  IOReturn read (uint64_t lba, uint32_t blocks, const UfsPrd *prd, unsigned prds, bool *live, bool *issued) {
    assert (prepared);
    const Fault outcome = ++commands == failCommand ? fault : Fault::None;
    *live = outcome == Fault::Live;
    *issued = outcome != Fault::Refused;
    if (outcome != Fault::None) return *live ? kIOReturnTimeout : kIOReturnIOError;
    const uint64_t first = lba * 4096 - kAbsolute;
    uint64_t done = 0;
    for (unsigned entry = 0; entry < prds; ++entry) {
      assert (prd[entry].addr == kPhys + clientAt + (first - requestStart) + done);
      memcpy (client.data () + (prd[entry].addr - kPhys), media.data () + first + done, prd[entry].bytes);
      done += prd[entry].bytes;
    }
    assert (done == blocks * 4096ULL);
    return kIOReturnSuccess;
  }
  void lock () { assert (!prepared); }
  void unlock () {}
  IOReturn read (uint64_t lba, uint32_t blocks, void *stage) {
    if (++bounces == failBounce) return kIOReturnIOError;
    memcpy (stage, media.data () + (lba * 4096 - kAbsolute), blocks * 4096U);
    return kIOReturnSuccess;
  }
  IOReturn verify (uint64_t, const void *, size_t) {
    ++verified;
    return kIOReturnSuccess;
  }
  uint64_t copy (uint64_t offset, const void *source, uint64_t length) {
    const auto start = measureCopy ? Clock::now () : Clock::time_point {};
    memcpy (client.data () + clientAt + offset, source, length);
    if (measureCopy) copyTime += Clock::now () - start;
    copied += length;
    return length;
  }
  UfsWindowResult run (UfsDirectReadMode mode, uint64_t block, uint64_t count, uint64_t limit = kLimit) {
    requestStart = block * 512;
    UfsWindowResult result;
    if (!ufsReadDirect (*this, *this, mode, kAbsolute, media.size (), block, count, limit, result, held))
      result = ufsReadWindow (*this, kAbsolute, media.size (), block, count, bounce.data (), kXferMax, result.done);
    return result;
  }

private:
  uint64_t requestStart = 0;
};

void expectBytes (const Window &window, UfsWindowResult result, uint64_t offset, uint64_t length)
{
  assert (result.status == kIOReturnSuccess && result.done == length);
  assert (memcmp (window.client.data (), window.media.data () + offset, length) == 0);
}

void testWindow ()
{
  constexpr uint64_t length = 2 * kXferMax + 4096, sectors = length / 512, block = 8;
  constexpr UfsDirectReadMode on = UfsDirectReadMode::Fallback, off = UfsDirectReadMode::Off, legacy = UfsDirectReadMode::Legacy;
  Window baseline (length + 4096);
  expectBytes (baseline, baseline.run (off, block, sectors), 4096, length);
  assert (!baseline.prepares && !baseline.maps && !baseline.commands && baseline.copied == length && baseline.bounces == 3);

  Window direct (length + 4096);
  expectBytes (direct, direct.run (on, block, sectors), 4096, length);
  assert (direct.client == baseline.client && !direct.held && !direct.prepared && direct.prepares == 1 && direct.completes == 1);
  assert (direct.maps == 2 * kXferMax / kSegmentBytes + 1 && direct.commands == 3 && direct.flushes == 6);
  assert (direct.direct == length && !direct.copied && !direct.bounces && !direct.verified);

  // The second command cannot map. The first MiB is already visible, so bounce reads and copies only the suffix.
  Window hole (length + 4096);
  hole.holeAt = kXferMax;
  expectBytes (hole, hole.run (on, block, sectors), 4096, length);
  assert (hole.prepares == 1 && hole.completes == 1 && hole.commands == 1 && hole.bounces == 2);
  assert (hole.direct == kXferMax && hole.copied == length - kXferMax && hole.verified == (length - kXferMax) / 4096);
  // The older switch still preflights the entire mapping.
  Window old (length + 4096);
  old.holeAt = kXferMax;
  expectBytes (old, old.run (legacy, block, sectors), 4096, length);
  assert (old.prepares == 1 && old.completes == 1 && !old.commands && old.copied == length);

  Window refused (length + 4096);
  refused.failCommand = 2;
  refused.fault = Window::Fault::Refused;
  expectBytes (refused, refused.run (on, block, sectors), 4096, length);
  assert (refused.completes == 1 && refused.flushes == 3 && refused.direct == kXferMax && refused.copied == length - kXferMax);
  Window fallbackError (length + 4096);
  fallbackError.holeAt = kXferMax;
  fallbackError.failBounce = 1;
  const auto bounceError = fallbackError.run (on, block, sectors);
  assert (bounceError.status == kIOReturnIOError && bounceError.done == kXferMax && !fallbackError.copied);
  assert (memcmp (fallbackError.client.data (), fallbackError.media.data () + 4096, kXferMax) == 0);

  for (Window::Fault fault : { Window::Fault::Completed, Window::Fault::Live }) {
    const bool live = fault == Window::Fault::Live;
    Window failed (length + 4096);
    failed.failCommand = 2;
    failed.fault = fault;
    const auto result = failed.run (on, block, sectors);
    assert (result.status == (live ? kIOReturnTimeout : kIOReturnIOError) && result.done == kXferMax);
    assert (failed.held == live && failed.prepared == live && failed.completes == (live ? 0U : 1U));
    assert (failed.flushes == (live ? 3U : 4U) && !failed.bounces && !failed.copied);
  }

  Window unwired (length + 4096);
  unwired.allowPrepare = false;
  expectBytes (unwired, unwired.run (on, block, sectors), 4096, length);
  assert (unwired.prepares == 1 && !unwired.completes && !unwired.maps && !unwired.commands && unwired.copied == length);
  Window unreachable (length + 4096);
  expectBytes (unreachable, unreachable.run (on, block, sectors, kPhys), 4096, length);
  assert (unreachable.prepares == 1 && unreachable.completes == 1 && !unreachable.commands && unreachable.copied == length);
  Window unaligned (length + 4096);
  expectBytes (unaligned, unaligned.run (on, 1, sectors), 512, length);
  assert (!unaligned.prepares && !unaligned.commands && unaligned.copied == length);
  assert (unaligned.run (on, unaligned.media.size () / 512, 1).status == kIOReturnBadArgument);
  assert (!unaligned.prepares && !unaligned.commands);
  puts ("PASS: window direct-read defaults, one-pass segments, refusal and suffix fallback, partial errors, DMA ownership");
}

void testDoorbell ()
{
  reset ();
  const UfsPrd prd = { gHost.phys + ufsSlotDataOffset (2), 4096 };
  bool live = true, issued = true;
  assert (hostReadPrd (0, 9, 2, &prd, 1, &live, &issued) == kIOReturnBadArgument && !live && !issued);
  gHost.poisoned = true;
  assert (hostReadPrd (0, 9, 1, &prd, 1, &live, &issued) == kIOReturnNotReady && !live && !issued);
  reset (Fault::Busy);
  m.busyLeft = 3;
  assert (hostReadPrd (0, 9, 1, &prd, 1, &live, &issued) == kIOReturnSuccess && !live && issued);
  // Another slot poisons the host after BUSY completed and before this command retries.
  reset (Fault::Busy);
  m.busyLeft = 1;
  m.onCache = [] (bool clean, uint64_t, uint64_t) { if (!clean && !m.busyLeft) gHost.poisoned = true; };
  assert (hostReadPrd (0, 9, 1, &prd, 1, &live, &issued) == kIOReturnNotReady && !live && issued && m.doorbells == 1);
  reset (Fault::CheckCondition);
  assert (hostReadPrd (0, 9, 1, &prd, 1, &live, &issued) != kIOReturnSuccess && !live && issued);
  reset (Fault::Timeout);
  assert (hostReadPrd (0, 9, 1, &prd, 1, &live, &issued) == kIOReturnTimeout && live && issued);
  puts ("PASS: direct READ(10) distinguishes pre-doorbell refusal, completed error and possible live DMA");
}

void benchmark ()
{
  constexpr uint64_t gib = 1ULL << 30, ring = 64ULL << 20;
  for (unsigned sample = 1; sample <= 5; ++sample) {
    for (unsigned pass = 0; pass < 2; ++pass) {
      const bool direct = (sample + pass) % 2 == 0;
      Window window (ring);
      window.measureCopy = true;
      for (uint64_t at = 0; at < gib; at += kXferMax) {
        window.clientAt = at % ring;
        const auto mode = direct ? UfsDirectReadMode::Fallback : UfsDirectReadMode::Off;
        const auto result = window.run (mode, window.clientAt / 512, kXferMax / 512);
        assert (result.status == kIOReturnSuccess && result.done == kXferMax);
      }
      assert (window.copied == (direct ? 0 : gib) && window.direct == (direct ? gib : 0));
      assert (window.client == window.media);
      printf ("copy benchmark sample=%u mode=%s copied_bytes=%llu copy_ms_per_GiB=%.3f\n", sample,
              direct ? "direct" : "bounce", static_cast<unsigned long long> (window.copied),
              std::chrono::duration<double, std::milli> (window.copyTime).count ());
    }
  }
}
} // namespace

int main (int argc, char **argv)
{
  if (argc == 2 && strcmp (argv[1], "--bench") == 0) benchmark ();
  else {
    testWindow ();
    testDoorbell ();
  }
}
