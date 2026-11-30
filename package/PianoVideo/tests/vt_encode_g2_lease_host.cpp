// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all vt_encode_g2_lease_host.cpp -o /tmp/vt_encode_g2_lease_host && /tmp/vt_encode_g2_lease_host
// Independent resource/cache oracle, not IOSurface/IOKit or hardware execution.
#include "VTEncodeG2Lease.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <optional>
#include <utility>
#include <vector>

// The 10-bit lane gate: the host tests run it closed (default 0).
extern "C" volatile uint32_t piano_video_enc_10bit;
volatile uint32_t piano_video_enc_10bit = 0;

using namespace pianovideo;
using namespace pianovideo::g2;
constexpr uint32_t Task = 41;

Source source(unsigned width, unsigned height, bool direct = false) {
  enc::Geometry g;
  assert(g.configure(width, height));
  Source s;
  s.id = 7; s.task = Task; s.width = width; s.height = height;
  if (direct) {
    s.plane = {{{width, g.scanlines, 0, g.stride}, {width / 2, g.uvScanlines, g.uvOffset, g.stride}}};
    s.allocationBytes = g.rawBytes;
  } else {
    // Guest pitch/offsets deliberately do not satisfy Iris alignment.
    s.plane = {{{width, height, 19, width + 3}, {width / 2, height / 2, 19 + uint64_t(width + 3) * height + 23, width + 7}}};
    s.allocationBytes = s.plane[1].offset + (height / 2 - 1) * s.plane[1].stride + width;
  }
  s.allocationOffset = 4096; s.descriptorBytes = s.allocationOffset + s.allocationBytes;
  return s;
}

void layouts() {
  for (const auto [w, h] : {std::pair{640u, 480u}, std::pair{1920u, 1080u}}) {
    enc::Geometry g;
    const auto s = source(w, h);
    assert(admission(s, Task, Mode::CopyToRaw, g) == Result::Ok);
    assert(g.stride == w && g.scanlines == (h == 480 ? 480u : 1088u));
    assert(g.codedWidth % 16 == 0 && g.codedHeight % 16 == 0 && g.stride % 128 == 0);
    assert(g.uvScanlines % 16 == 0 && g.rawBytes % 4096 == 0);
    assert(g.uvOffset == (h == 480 ? 307200u : 2088960u));
    assert(g.rawBytes == (h == 480 ? 462848u : 3133440u));
    assert(admission(s, Task, Mode::DirectRead, g) == Result::Unsupported);
    const auto padded = source(w, h, true);
    assert(admission(padded, Task, Mode::DirectRead, g) == Result::Ok);

    std::vector<uint8_t> cpu(s.allocationBytes, 0xa5), raw(g.rawBytes, 0xcd), active(g.rawBytes);
    for (unsigned p = 0; p < 2; ++p) for (unsigned y = 0; y < (p ? h / 2 : h); ++y)
      for (unsigned x = 0; x < w; ++x)
        cpu[s.plane[p].offset + y * s.plane[p].stride + x] = uint8_t(x + 3 * y + 79 * p);
    const auto original = cpu;
    assert(copyActive(s, Task, cpu, raw));
    for (unsigned p = 0; p < 2; ++p) for (unsigned y = 0; y < (p ? h / 2 : h); ++y)
      for (unsigned x = 0; x < w; ++x) {
        const auto at = (p ? g.uvOffset : 0) + uint64_t(y) * g.stride + x;
        assert(raw[at] == uint8_t(x + 3 * y + 79 * p)); active[at] = 1;
      }
    for (size_t i = 0; i < raw.size(); ++i) if (!active[i]) assert(raw[i] == 0);
    assert(cpu == original); // Source is read-only, including guest padding.
    assert(!copyActive(s, Task, std::span(cpu).first(cpu.size() - 1), raw));
    assert(!copyActive(s, Task, cpu, std::span(raw).first(raw.size() - 1)));

    auto bad = s;
    bad.format = FullRange;
    assert(layout(bad, Task, g) == Result::Ok); // Same NV12 plane geometry.
    assert(admission(bad, Task, Mode::CopyToRaw, g) == Result::Unsupported);
    assert(!copyActive(bad, Task, cpu, raw));
    for (const auto format : {fourcc('B','G','R','A'), fourcc('x','4','2','0'), fourcc('y','4','2','0'), 0u}) {
      bad = s; bad.format = format;
      assert(admission(bad, Task, Mode::CopyToRaw, g) == Result::Unsupported);
    }
    for (unsigned fault = 0; fault < 20; ++fault) {
      bad = s;
      switch (fault) {
        case 0: bad.id = 0; break;
        case 1: ++bad.task; break;
        case 2: bad.planes = 1; break;
        case 3: bad.planes = 3; break;
        case 4: --bad.width; break;
        case 5: bad.plane[0].stride = w - 1; break;
        case 6: bad.plane[1].stride = UINT64_MAX; break;
        case 7: bad.plane[1].offset = UINT64_MAX - 8; break;
        case 8: --bad.allocationBytes; break; // Exactly one byte out of bounds.
        case 9: bad.plane[1].offset = bad.plane[0].offset + 1; break;
        case 10: --bad.plane[0].height; break;
        case 11: bad.plane[1].height = UINT64_MAX; break;
        case 12: ++bad.plane[1].width; break;
        case 13: bad.allocationOffset = UINT64_MAX; break;
        case 14: --bad.descriptorBytes; break;
        case 15: bad.allocationBytes = MaxAllocation + 1; break;
        case 16: bad.linear = false; break;
        case 17: bad.plane[1].nonlinear = true; break;
        case 18: bad.protectedContent = true; break;
        case 19: bad.compatibleColor = false; break;
      }
      assert(admission(bad, Task, Mode::CopyToRaw, g) != Result::Ok);
    }
    for (unsigned fault = 0; fault < 6; ++fault) {
      bad = padded;
      switch (fault) {
        case 0: --bad.allocationOffset; break;
        case 1: bad.plane[0].offset = 1; break;
        case 2: ++bad.plane[1].offset; break;
        case 3: ++bad.plane[1].stride; break;
        case 4: bad.plane[0].height = h; bad.plane[1].height = h / 2; break;
        case 5: --bad.allocationBytes; break;
      }
      // 480p has no row padding, unlike 1080p.
      if (fault == 4 && h == 480) continue;
      assert(admission(bad, Task, Mode::DirectRead, g) != Result::Ok);
    }
  }
}

struct Peer {
  struct Resource {
    bool ref = false, lock = false, prepared = false, map = false, fenced = false, clean = false;
    bool cpuReady = false, pin = false, sourcePin = false, tables = false, inflight = false, inputFence = false;
    unsigned unmaps = 0, unpins = 0;
    std::vector<uint8_t> raw, ram;
  };
  Source s;
  enc::Geometry geometry;
  std::vector<uint8_t> cpu;
  std::optional<std::vector<uint8_t>> gpuBytes; // Completed GPU producer; CPU cache may still be stale.
  std::map<std::pair<uint32_t, uint64_t>, Resource> resources;
  std::vector<Op> trace;
  std::optional<Op> fail;
  unsigned clientRefs = 1, bridgeRefs = 0, locks = 0, prepares = 0, maps = 0, pins = 0;
  bool closeFence = false, dmaStopped = false, uncertainSubmit = false;
  explicit Peer(Source v) : s(v), cpu(v.allocationBytes, 0xab) { assert(geometry.configure(s.width, s.height)); }
  Resource &at(Key key) { return resources[{key.session, key.serial}]; }
  bool call(Key key, Op op) {
    trace.push_back(op);
    if (fail == op) { fail.reset(); return false; } // Failure before acquiring this obligation.
    auto &r = at(key);
    switch (op) {
      case Op::Retain: assert(!r.ref && clientRefs + bridgeRefs); r.ref = true; ++bridgeRefs; break;
      case Op::ReadLock: assert(r.ref && !r.lock); r.lock = true; ++locks; break;
      case Op::ProducerFence: assert(r.lock); r.fenced = true; break;
      case Op::ValidateSnapshot: assert(r.lock && r.fenced); break;
      case Op::PrepareOut: assert(r.fenced && !r.prepared); r.prepared = true; ++prepares; break;
      case Op::MapReadOnly: assert(r.prepared && !r.map); r.map = true; ++maps; break;
      case Op::SynchronizeSourceForCpu:
        assert(r.map && r.lock && r.fenced);
        if (gpuBytes) cpu = *gpuBytes;
        r.cpuReady = true; break;
      case Op::Copy:
        assert(r.map && r.lock && r.fenced && r.cpuReady);
        r.raw.resize(geometry.rawBytes, 0xcd); assert(copyActive(s, Task, cpu, r.raw)); break;
      case Op::CleanRaw:
        assert(r.raw.size() == geometry.rawBytes && r.map && r.lock);
        r.ram = r.raw; r.clean = true; break;
      case Op::CleanSource:
        assert(r.map && r.lock && r.fenced);
        r.ram = gpuBytes ? *gpuBytes : cpu; r.clean = true; break;
      case Op::PinRawSlot:
        assert(!r.map && !r.prepared && !r.lock && r.clean && !r.pin);
        r.sourcePin = false; r.pin = true; ++pins; break;
      case Op::PinReadOnlySource:
        assert(r.map && r.prepared && r.lock && r.clean && !r.pin);
        r.sourcePin = true; r.pin = true; ++pins; break;
      case Op::PublishTables: assert(r.pin); r.tables = true; break;
      case Op::Submit:
        assert(r.pin && r.tables && r.clean && r.ref && !r.inflight);
        assert(r.ram == (r.sourcePin ? (gpuBytes ? *gpuBytes : cpu) : r.raw)); r.inflight = true; break;
      case Op::UnpinAndSync:
        assert(r.pin && (!r.inflight || r.inputFence || closeFence || dmaStopped));
        r.pin = r.tables = false; --pins; assert(++r.unpins == 1); break;
      case Op::Unmap:
        assert(r.map && (!r.sourcePin || !r.pin)); r.map = false; --maps; assert(++r.unmaps == 1); break;
      case Op::CompleteOut: assert(r.prepared && !r.map); r.prepared = false; --prepares; break;
      case Op::ReadUnlock: assert(r.lock && !r.prepared && !r.map); r.lock = false; --locks; break;
      case Op::Release:
        assert(r.ref && !r.lock && !r.map && !r.prepared && !r.pin); r.ref = false; --bridgeRefs; break;
    }
    return true;
  }
  bool matches(Key key, const Source &snapshot, uint32_t task) {
    return call(key, Op::ValidateSnapshot) && s == snapshot && s.task == task;
  }
  QueueResult queue(Key key) {
    if (!call(key, Op::Submit)) return QueueResult::Rejected;
    return uncertainSubmit ? QueueResult::Unknown : QueueResult::Submitted;
  }
  void empty() const { assert(!bridgeRefs && !locks && !prepares && !maps && !pins); }
};
using LeaseSession = g2::Session<Peer>;

Key admit(LeaseSession &session, Peer &peer, Mode mode) {
  Key key;
  assert(session.admit(peer.s, Task, mode, key) == Result::Ok && key.session && key.serial);
  return key;
}
void returned(LeaseSession &session, Peer &peer, Key key) {
  peer.at(key).inputFence = true;
  assert(session.inputReturned(key));
}
void close(LeaseSession &session, Peer &peer) {
  assert(!session.closeAck() && !session.stopAck(enc::PortRaw));
  assert(session.stopAck(enc::PortBitstream));
  assert(!session.closeAck());
  assert(session.stopAck(enc::PortRaw));
  peer.closeFence = true;
  assert(session.closeAck()); peer.empty();
  assert(!session.closeAck() && !session.held());
}

void normal(Mode mode, unsigned w, unsigned h) {
  stream::Owner owner;
  Peer peer(source(w, h, mode == Mode::DirectRead));
  LeaseSession session(owner, peer, true);
  // Both arrival orders, repeated IOSurface ID, changing contents and new keys.
  Key previous{};
  for (unsigned frame = 0; frame < 120; ++frame) {
    for (auto &byte : peer.cpu) byte ^= 0xff;
    const auto key = admit(session, peer, mode);
    assert(key != previous && !session.inputReturned(key)); // Not submitted.
    assert(session.submit(key) && !session.submit(key));
    assert(peer.bridgeRefs == 1 && peer.pins == 1);
    assert(peer.maps == (mode == Mode::DirectRead ? 1u : 0u));
    if (frame & 1) {
      assert(session.encodeFrameDone(key) && peer.bridgeRefs == 1 && peer.pins == 1);
      returned(session, peer, key);
    } else {
      returned(session, peer, key);
      assert(peer.bridgeRefs == 1 && peer.pins == 0 && peer.maps == 0);
      assert(session.encodeFrameDone(key));
    }
    assert(!session.encodeFrameDone(key) && !session.inputReturned(key));
    assert(!session.inputReturned(previous));
    previous = key; peer.empty();
  }
  assert(session.accepted == 120 && session.settled == 120 && session.notifications == 120);
  assert(session.stop(Stop::Cancel, 0)); close(session, peer);
  assert(owner.phase == stream::Owner::Idle);
  LeaseSession next(owner, peer, true);
  const auto key = admit(next, peer, mode);
  assert(key.session != previous.session && !next.inputReturned(previous));
  assert(next.stop(Stop::Cancel, 0)); close(next, peer);
}

void cancelAndReset(Mode mode, Stop reason, bool timeout) {
  stream::Owner owner;
  Peer peer(source(1920, 1080, mode == Mode::DirectRead));
  LeaseSession session(owner, peer, true);
  const auto pending = admit(session, peer, mode);
  const auto running = admit(session, peer, mode);
  assert(session.submit(running));
  if (reason == Stop::ClientDeath) peer.clientRefs = 0; // Task mappings can vanish; bridge reference survives.
  assert(session.stop(reason, 50));
  assert(!session.submit(pending) && !session.encodeFrameDone(pending));
  assert(session.settled == 1 && peer.bridgeRefs == 1 && peer.pins == 1);
  assert(session.notifications == (reason == Stop::ClientDeath ? 0u : 1u));
  Key denied;
  assert(session.admit(peer.s, Task, mode, denied) == Result::Busy);
  if (timeout || reason == Stop::Fault) {
    if (timeout && reason != Stop::Fault) {
      session.tick(50 + LeaseSession::CancelBudgetMs - 1);
      assert(session.phase == Phase::Stopping && peer.pins == 1);
      session.tick(50 + LeaseSession::CancelBudgetMs);
    }
    assert(session.phase == Phase::Quarantined && owner.phase == stream::Owner::Poisoned);
    assert(!session.closeAck() && !session.inputReturned(running) && !session.encodeFrameDone(running));
    assert(!session.resetAfterDmaStopped(false) && peer.pins == 1 && peer.bridgeRefs == 1);
    uint32_t competing = 0; assert(owner.acquire(&competing) && !competing);
    peer.dmaStopped = true;
    assert(session.resetAfterDmaStopped(true) && !session.resetAfterDmaStopped(true));
    peer.empty();
  } else close(session, peer);
  assert(!session.held() && session.settled == session.accepted && session.accepted == 2);
  assert(session.notifications == (reason == Stop::ClientDeath ? 0u : 2u));
  assert(!session.inputReturned(running) && !session.encodeFrameDone(running));
}

void sharedReadsAndProducer(Mode mode) {
  stream::Owner owner;
  Peer peer(source(1920, 1080, mode == Mode::DirectRead));
  const auto staleCpu = peer.cpu;
  peer.gpuBytes = std::vector<uint8_t>(peer.cpu.size(), 0x37);
  LeaseSession session(owner, peer, true);
  std::array<Key, 4> keys;
  for (auto &key : keys) key = admit(session, peer, mode);
  for (unsigned i = 0; i < 3; ++i) assert(session.submit(keys[i]));
  assert(peer.bridgeRefs == 4 && peer.pins == 3);
  if (mode == Mode::CopyToRaw) {
    assert(peer.cpu == *peer.gpuBytes && peer.cpu != staleCpu);
    assert(peer.at(keys[0]).raw[0] == 0x37 && peer.at(keys[0]).raw[peer.geometry.uvOffset] == 0x37);
  } else assert(peer.cpu == staleCpu && peer.at(keys[0]).ram == *peer.gpuBytes);
  // Out-of-order EBD releases only its own pin; cancel must also dispose a
  // returned input whose encoded-output notification has not arrived.
  returned(session, peer, keys[1]);
  assert(peer.pins == 2 && peer.bridgeRefs == 4);
  assert(session.encodeFrameDone(keys[0]));
  assert(session.stop(Stop::Cancel, 10));
  assert(session.settled == 2 && peer.bridgeRefs == 2 && peer.pins == 2);
  returned(session, peer, keys[0]);
  assert(session.settled == 3 && peer.bridgeRefs == 1 && peer.pins == 1);
  close(session, peer);
  assert(session.accepted == session.settled && session.settled == 4);
  for (const auto key : keys) assert(!session.inputReturned(key) && !session.encodeFrameDone(key));
}

void uncertainSubmission(Mode mode) {
  stream::Owner owner; Peer peer(source(640, 480, mode == Mode::DirectRead));
  LeaseSession session(owner, peer, true); const auto key = admit(session, peer, mode);
  peer.uncertainSubmit = true;
  assert(!session.submit(key) && session.phase == Phase::Quarantined);
  assert(peer.pins == 1 && peer.bridgeRefs == 1 && session.held() == 1 && !session.settled);
  assert(!session.resetAfterDmaStopped(false));
  peer.dmaStopped = true; assert(session.resetAfterDmaStopped(true)); peer.empty();
  assert(session.settled == session.accepted && session.settled == 1);
}

void failures(Mode mode) {
  const std::vector<Op> acquisitions = {Op::Retain, Op::ReadLock, Op::ProducerFence, Op::ValidateSnapshot, Op::PrepareOut, Op::MapReadOnly};
  for (const auto op : acquisitions) {
    stream::Owner owner; Peer peer(source(640, 480, mode == Mode::DirectRead));
    LeaseSession session(owner, peer, true); peer.fail = op; Key key;
    assert(session.admit(peer.s, Task, mode, key) == Result::Failed);
    assert(!key.session && !session.accepted && !session.held()); peer.empty();
    assert(session.stop(Stop::Cancel, 0)); close(session, peer);
  }
  for (const auto op : {Op::SynchronizeSourceForCpu, Op::Copy, Op::CleanRaw, Op::CleanSource,
                       Op::PinRawSlot, Op::PinReadOnlySource, Op::PublishTables, Op::Submit}) {
    if (mode == Mode::CopyToRaw ? (op == Op::CleanSource || op == Op::PinReadOnlySource) :
        (op == Op::SynchronizeSourceForCpu || op == Op::Copy || op == Op::CleanRaw || op == Op::PinRawSlot)) continue;
    stream::Owner owner; Peer peer(source(640, 480, mode == Mode::DirectRead));
    LeaseSession session(owner, peer, true); const auto key = admit(session, peer, mode); peer.fail = op;
    assert(!session.submit(key) && session.settled == 1 && !session.held()); peer.empty();
    assert(session.stop(Stop::Cancel, 0)); close(session, peer);
  }
  for (const auto op : {Op::UnpinAndSync, Op::Unmap, Op::CompleteOut, Op::ReadUnlock, Op::Release}) {
    // Copy source mappings were already disposed before submit.
    if (mode == Mode::CopyToRaw && op != Op::UnpinAndSync && op != Op::Release) continue;
    stream::Owner owner; Peer peer(source(640, 480, mode == Mode::DirectRead));
    LeaseSession session(owner, peer, true); const auto key = admit(session, peer, mode);
    assert(session.submit(key)); peer.fail = op;
    peer.at(key).inputFence = true;
    session.inputReturned(key);
    if (op == Op::Release) assert(session.encodeFrameDone(key));
    assert(session.phase == Phase::Quarantined && session.held() == 1);
    assert(peer.bridgeRefs == 1); // Failed obligations remain retryable; no duplicate unmap/unpin.
    peer.dmaStopped = true; assert(session.resetAfterDmaStopped(true)); peer.empty();
  }
  if (mode == Mode::CopyToRaw) for (const auto op : {Op::Unmap, Op::CompleteOut, Op::ReadUnlock}) {
    stream::Owner owner; Peer peer(source(640, 480)); LeaseSession session(owner, peer, true);
    const auto key = admit(session, peer, mode); peer.fail = op;
    assert(!session.submit(key) && session.phase == Phase::Quarantined && peer.bridgeRefs == 1);
    peer.dmaStopped = true; assert(session.resetAfterDmaStopped(true)); peer.empty();
  }
}

void isolation() {
  for (const bool hevc : {false, true}) {
    stream::Owner owner; uint32_t decoder = 0;
    assert(!owner.acquire(&decoder) && owner.start(decoder));
    session::Layout decodeLayout;
    assert(hevc ? decodeLayout.initHevc(1920, 1088, 10) : decodeLayout.init(640, 480));
    const auto original = decodeLayout;
    std::vector<uint8_t> decodeArena(65536, 0x59), saved = decodeArena;
    Peer peer(source(640, 480));
    LeaseSession disabled(owner, peer);
    LeaseSession encoder(owner, peer, true);
    Key key;
    assert(disabled.admit(peer.s, Task, Mode::CopyToRaw, key) == Result::Disabled);
    assert(encoder.admit(peer.s, Task, Mode::CopyToRaw, key) == Result::Busy);
    assert(peer.trace.empty() && owner.id == decoder && owner.phase == stream::Owner::Running);
    assert(decodeLayout.bytes == original.bytes && decodeLayout.used == original.used && decodeArena == saved);
    for (unsigned i = 0; i < decodeLayout.used; ++i)
      assert(decodeLayout.buf[i].off == original.buf[i].off && decodeLayout.buf[i].queued == original.buf[i].queued);
    assert(!owner.closing(decoder, false)); owner.closed(false);
    // Four frame credits, including shared read references to one surface.
    for (unsigned i = 0; i < 4; ++i) admit(encoder, peer, Mode::CopyToRaw);
    const auto count = peer.trace.size();
    assert(encoder.admit(peer.s, Task, Mode::CopyToRaw, key) == Result::Busy && peer.trace.size() == count);
    uint32_t anotherDecoder = 0; assert(owner.acquire(&anotherDecoder));
    assert(encoder.stop(Stop::ClientDeath, 0)); close(encoder, peer);
    assert(!owner.acquire(&anotherDecoder) && owner.start(anotherDecoder));
    assert(!owner.closing(anotherDecoder, false)); owner.closed(false);
  }
  stream::Owner owner; Peer peer(source(640, 480)); LeaseSession encoder(owner, peer, true); Key key;
  for (auto bad : {source(640, 480), source(1920, 1080)}) {
    bad.linear = false;
    assert(encoder.admit(bad, Task, Mode::CopyToRaw, key) == Result::Unsupported);
  }
  assert(peer.trace.empty() && owner.phase == stream::Owner::Idle); // Reject before any resource mutation.
  const auto stale = peer.s;
  ++peer.s.id; // Reused/replaced object or changed metadata between preflight and read lock.
  assert(encoder.admit(stale, Task, Mode::CopyToRaw, key) == Result::Failed);
  peer.empty(); assert(!encoder.accepted);
  assert(encoder.stop(Stop::Cancel, 0)); close(encoder, peer);
}

int main() {
  layouts(); isolation();
  for (const auto mode : {Mode::CopyToRaw, Mode::DirectRead}) {
    normal(mode, 640, 480); normal(mode, 1920, 1080); failures(mode);
    sharedReadsAndProducer(mode);
    uncertainSubmission(mode);
    for (const auto reason : {Stop::Cancel, Stop::ClientDeath, Stop::Fault})
      for (const bool timeout : {false, true}) cancelAndReset(mode, reason, timeout);
  }
  std::puts("VT G2 host contract PASS: NV12 bounds/stride/padding, fail-closed range/formats, read-only lease/cache/pin, cancel/death/reset, decode isolation (scripted adapters)");
}
