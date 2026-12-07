// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Host-only G2 specification. No IOSurface selectors, IOKit calls or native ABI.
#pragma once
#include "../VideoEncode.h"
#include "../VideoStreamState.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace pianovideo::g2 {
constexpr uint32_t fourcc(char a, char b, char c, char d) {
  return uint32_t(a) << 24 | uint32_t(b) << 16 | uint32_t(c) << 8 | uint32_t(d);
}
constexpr uint32_t VideoRange = fourcc('4','2','0','v'), FullRange = fourcc('4','2','0','f');
constexpr uint64_t MaxAllocation = 64ull * 1024 * 1024;
enum class Mode { CopyToRaw, DirectRead }; // DirectRead is an unimplemented alternative.
enum class Result { Ok, Disabled, Busy, Unsupported, Invalid, Failed };
enum class QueueResult { Submitted, Rejected, Unknown };
struct Plane {
  // height is accessible storage rows; Source::height is visible image height.
  uint64_t width = 0, height = 0, offset = 0, stride = 0;
  bool nonlinear = false;
  bool operator==(const Plane &) const = default;
};
struct Source {
  uint32_t id = 0, task = 0, format = VideoRange, width = 0, height = 0, planes = 2;
  uint64_t descriptorBytes = 0, allocationOffset = 0, allocationBytes = 0;
  bool linear = true, protectedContent = false, compatibleColor = true;
  std::array<Plane, 2> plane{};
  bool operator==(const Source &) const = default;
};

// Metadata is an immutable snapshot from an authorized, producer-fenced read
// lock, never caller-supplied pointers. The adapter must establish that fact.
inline Result layout(const Source &s, uint32_t task, enc::Geometry &g) {
  if (!s.id || !task || s.task != task || !g.configure(s.width, s.height) ||
      (s.width != 640 && s.width != 1920) || (s.width | s.height) & 1)
    return Result::Invalid;
  if ((s.format != VideoRange && s.format != FullRange) || !s.linear || s.protectedContent)
    return Result::Unsupported;
  if (s.planes != 2 || !s.allocationBytes || s.allocationBytes > MaxAllocation ||
      s.allocationOffset > s.descriptorBytes || s.allocationBytes > s.descriptorBytes - s.allocationOffset)
    return Result::Invalid;
  uint64_t ends[2]{};
  for (unsigned p = 0; p < 2; ++p) {
    const auto &v = s.plane[p];
    if (v.nonlinear) return Result::Unsupported;
    if (v.width != (p ? s.width / 2 : s.width) || v.height < (p ? s.height / 2 : s.height) ||
        v.stride < s.width || v.offset > s.allocationBytes || s.width > s.allocationBytes - v.offset)
      return Result::Invalid;
    // Last active byte, checked using division before multiplication/addition.
    if (v.height - 1 > (s.allocationBytes - v.offset - s.width) / v.stride) return Result::Invalid;
    ends[p] = v.offset + (v.height - 1) * v.stride + s.width;
  }
  if (s.plane[0].offset < ends[1] && s.plane[1].offset < ends[0]) return Result::Invalid;
  return Result::Ok;
}

inline Result admission(const Source &s, uint32_t task, Mode mode, enc::Geometry &g) {
  if (mode != Mode::CopyToRaw && mode != Mode::DirectRead) return Result::Unsupported;
  const auto checked = layout(s, task, g);
  if (checked != Result::Ok) return checked;
  // 420f has NV12 storage but no qualified range/color mapping. No relabeling.
  if (s.format != VideoRange || !s.compatibleColor) return Result::Unsupported;
  if (mode == Mode::DirectRead &&
      ((s.allocationOffset & 4095) || s.plane[0].offset || s.plane[1].offset != g.uvOffset ||
       s.plane[0].stride != g.stride || s.plane[1].stride != g.stride ||
       s.plane[0].height != g.scanlines || s.plane[1].height != g.uvScanlines ||
       s.allocationBytes < g.rawBytes)) return Result::Unsupported;
  return Result::Ok;
}

inline bool copyActive(const Source &s, uint32_t task, std::span<const uint8_t> src, std::span<uint8_t> raw) {
  enc::Geometry g;
  if (admission(s, task, Mode::CopyToRaw, g) != Result::Ok || src.size() < s.allocationBytes || raw.size() != g.rawBytes)
    return false;
  std::fill(raw.begin(), raw.end(), 0); // All Iris padding, including the page tail.
  for (unsigned p = 0; p < 2; ++p)
    for (unsigned y = 0; y < (p ? g.height / 2 : g.height); ++y)
      std::copy_n(src.data() + s.plane[p].offset + y * s.plane[p].stride, g.width,
                  raw.data() + (p ? g.uvOffset : 0) + uint64_t(y) * g.stride);
  return true;
}

struct Key {
  uint32_t session = 0;
  uint64_t serial = 0;
  bool operator==(const Key &) const = default;
};
// Out means CPU memory -> device (VPU reads); MapReadOnly is a CPU protection
// requirement. Neither implies SMMU permissions or cache synchronization.
enum class Op { Retain, ReadLock, ProducerFence, ValidateSnapshot, PrepareOut, MapReadOnly,
                SynchronizeSourceForCpu, Copy, CleanRaw, CleanSource, PinRawSlot, PinReadOnlySource,
                PublishTables, Submit, UnpinAndSync, Unmap, CompleteOut, ReadUnlock, Release };
enum class Phase { Idle, Running, Stopping, Quarantined, Joined };
enum class Stop { Cancel, ClientDeath, Fault };

// All calls run on one scripted worker. A native implementation needs a lock
// around admission/stop and a joined worker before freeing this ledger.
template<class Adapter> class Session {
  struct Record {
    Key key{};
    Mode mode = Mode::CopyToRaw;
    bool used = false, retained = false, locked = false, prepared = false, mapped = false, pinned = false;
    bool admitted = false, inFlight = false, inputReturned = false, frameDone = false;
  };
  stream::Owner &owner;
  Adapter &io;
  const bool enabled;
  std::array<Record, 4> records{};
  uint32_t sid = 0;
  uint64_t serial = 0, deadline = 0;
  bool bitstreamStopped = false, rawStopped = false;

  Record *find(Key key) {
    for (auto &r : records) if (r.used && r.key == key) return &r;
    return nullptr;
  }
  bool acquire(Record &r, Op op, bool &held) {
    if (!io.call(r.key, op)) return false;
    held = true;
    return true;
  }
  bool release(Record &r, Op op, bool &held) {
    if (held && !io.call(r.key, op)) { quarantine(); return false; }
    held = false;
    return true;
  }
  bool sourceUnmap(Record &r) {
    return release(r, Op::Unmap, r.mapped) && release(r, Op::CompleteOut, r.prepared) &&
           release(r, Op::ReadUnlock, r.locked);
  }
  bool unpin(Record &r) {
    if (r.pinned && !io.call(r.key, Op::UnpinAndSync)) return false;
    r.pinned = false;
    return true;
  }
  void quarantine() {
    phase = Phase::Quarantined;
    if (owner.owns(sid)) owner.closing(sid, false);
    owner.closed(true);
  }
  bool dispose(Record &r, bool terminal) {
    if (!unpin(r)) { quarantine(); return false; }
    if (!sourceUnmap(r) || !release(r, Op::Release, r.retained)) return false;
    r.used = false;
    if (terminal && r.admitted) { ++settled; if (connected) ++notifications; }
    return true;
  }
  void retireIfReady(Record &r) {
    if (r.inputReturned && (r.frameDone || phase == Phase::Stopping)) dispose(r, true);
  }
public:
  static constexpr uint64_t CancelBudgetMs = 1100; // Model bound, not a new ABI timeout.
  Phase phase = Phase::Idle;
  bool connected = true;
  unsigned accepted = 0, settled = 0, notifications = 0;
  Session(stream::Owner &o, Adapter &a, bool optIn = false) : owner(o), io(a), enabled(optIn) {}
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;
  unsigned held() const {
    unsigned n = 0; for (const auto &r : records) n += r.used; return n;
  }

  // Caller retains the Source snapshot; the adapter resolves its actual object
  // by task/id under a reference, then checks the locked snapshot agrees.
  Result admit(const Source &s, uint32_t task, Mode mode, Key &out) {
    out = {};
    if (!enabled) return Result::Disabled;
    if (phase != Phase::Idle && phase != Phase::Running) return Result::Busy;
    enc::Geometry g;
    const auto checked = admission(s, task, mode, g);
    if (checked != Result::Ok) return checked;
    Record *r = nullptr;
    for (auto &candidate : records) if (!candidate.used) { r = &candidate; break; }
    if (!r || serial == UINT64_MAX) return Result::Busy;
    // Reserve the SAME native owner before any IOSurface or SMMU mutation.
    if (phase == Phase::Idle) {
      if (owner.acquire(&sid)) return Result::Busy;
      owner.start(sid); phase = Phase::Running;
    }
    *r = Record{}; r->used = true; r->mode = mode; r->key = {sid, ++serial};
    if (!acquire(*r, Op::Retain, r->retained) || !acquire(*r, Op::ReadLock, r->locked) ||
        !io.call(r->key, Op::ProducerFence) || !io.matches(r->key, s, task) ||
        !acquire(*r, Op::PrepareOut, r->prepared) ||
        !acquire(*r, Op::MapReadOnly, r->mapped)) {
      dispose(*r, false); return Result::Failed;
    }
    r->admitted = true; ++accepted; out = r->key;
    return Result::Ok;
  }
  bool submit(Key key) {
    auto *r = find(key);
    if (!r || phase != Phase::Running || r->inFlight) return false;
    const bool copy = r->mode == Mode::CopyToRaw;
    if ((copy && (!io.call(key, Op::SynchronizeSourceForCpu) || !io.call(key, Op::Copy))) ||
        !io.call(key, copy ? Op::CleanRaw : Op::CleanSource)) {
      dispose(*r, true); return false;
    }
    if (copy && !sourceUnmap(*r)) return false; // Source is NEVER SMMU-mapped in copy mode.
    if (!acquire(*r, copy ? Op::PinRawSlot : Op::PinReadOnlySource, r->pinned) ||
        !io.call(key, Op::PublishTables)) {
      dispose(*r, true); return false;
    }
    const auto queued = io.queue(key);
    if (queued == QueueResult::Rejected) { dispose(*r, true); return false; }
    r->inFlight = true;
    if (queued == QueueResult::Unknown) { quarantine(); return false; }
    return true;
  }
  // Validated RAW EBD: session + slot generation + IOVA/size, NOT timestamp.
  bool inputReturned(Key key) {
    auto *r = find(key);
    if (!r || !r->inFlight || r->inputReturned || phase == Phase::Quarantined) return false;
    if (!unpin(*r)) { quarantine(); return false; }
    if (!sourceUnmap(*r)) return false;
    r->inputReturned = true;
    retireIfReady(*r);
    return true;
  }
  // Logical ENCODE_FRAME_DONE (guest terminal emission/ACK or local error).
  // FBD/output alone is NOT a source DMA fence. Either arrival order is legal.
  bool encodeFrameDone(Key key) {
    auto *r = find(key);
    if (!r || !r->inFlight || r->frameDone || phase == Phase::Quarantined) return false;
    r->frameDone = true; retireIfReady(*r); return true;
  }
  bool stop(Stop reason, uint64_t now) {
    if (reason == Stop::ClientDeath) connected = false;
    if (phase != Phase::Running) return false;
    phase = Phase::Stopping; deadline = now; // Compare elapsed time without addition overflow.
    owner.closing(sid, false);
    for (auto &r : records) if (r.used && (!r.inFlight || r.inputReturned)) dispose(r, true);
    if (reason == Stop::Fault) quarantine();
    return true;
  }
  void tick(uint64_t now) {
    if (phase == Phase::Stopping && now >= deadline && now - deadline >= CancelBudgetMs) quarantine();
  }
  bool stopAck(uint32_t port) {
    if (phase != Phase::Stopping) return false;
    if (port == enc::PortBitstream && !bitstreamStopped) bitstreamStopped = true;
    else if (port == enc::PortRaw && bitstreamStopped && !rawStopped) rawStopped = true;
    else return false;
    return true;
  }
  bool closeAck() {
    if (phase != Phase::Stopping || !rawStopped || !bitstreamStopped) return false;
    for (auto &r : records) if (r.used && !dispose(r, true)) return false;
    owner.closed(false); phase = Phase::Joined; return true;
  }
  bool resetAfterDmaStopped(bool proven) {
    if (!proven || phase != Phase::Quarantined) return false;
    for (auto &r : records) if (r.used && !dispose(r, true)) return false;
    // Only a full proven reset can reopen admission. Preserve owner serials.
    owner.phase = stream::Owner::Idle; owner.id = 0;
    phase = Phase::Joined; return true;
  }
};
} // namespace pianovideo::g2
