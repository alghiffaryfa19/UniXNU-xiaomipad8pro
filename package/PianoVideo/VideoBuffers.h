// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Bounded VPU35 AVC/HEVC layouts, from the size facts at the upstream pin in UPSTREAM.
// The default layout preserves the 320x240 qualification; an explicit geometry
// selects the separate NV12 mode with at most sixteen reference pictures.
#pragma once
#include <stdint.h>
#include "VideoHw.h"
#include "VideoGeometry.h"

namespace pianovideo
{
namespace session
{
constexpr uint32_t kArenaBase = kIovaBase + kUcRegionBytes;
constexpr uint32_t kSecondArenaBase = kArenaBase + 454u * 1024 * 1024;
constexpr uint32_t kAvcArenaBytes = 256 * 1024 * 1024, kArenaBytes = 768 * 1024 * 1024;
// Row 66 v4: two 4K Main10 apertures, each sized for the stream's
// max_dec_pic_buffering + max_num_reorder (at most eight) and one scratch set.
constexpr uint32_t kDualSessionBytes = kSecondArenaBase - kArenaBase;
constexpr uint32_t kWideReservationBytes = 2 * kDualSessionBytes;
constexpr unsigned kArenaPages = kWideReservationBytes / 4096, kMaxN = 64, kSlots = 141;
// Size of each native DMA input slot. The VT host separately caps one AU,
// including the normalized parameter prefix, at auCapBytes() (1 MiB, 4 MiB with
// piano-video-au-4m); the wide cap must always fit this slot (VideoSession.h).
constexpr uint32_t kInputBytes = 7077888, kRawBytes = 147456, kDpbBytes = 155648, kUvOffset = 98304;
constexpr uint32_t kInputBytesVp9 = Vp9Geometry::InputBytes, kPersistBytesVp9 = Vp9Geometry::PersistBytes;
constexpr uint32_t kPersistBytesAv1 = Av1Geometry::PersistBytes;   // AV1's input slot is kInputBytes: no VP9 doubling
constexpr uint32_t comvBytes(unsigned n) { return 43008 * n + 512; }
enum BufferType : uint32_t { Bitstream = 1, Raw = 2, Partial = 5, Dpb = 6, Bin = 7, Line = 8, Comv = 10, NonComv = 11, Persist = 12 };
constexpr uint32_t scratchType[5] = {Bin, Comv, NonComv, Line, Partial};
constexpr uint32_t scratchBytes(unsigned i, unsigned n)
{
  return i == 0 ? 5652480 : i == 1 ? comvBytes(n) : i == 2 ? 557056 : i == 3 ? 685824 : i == 4 ? 196608 : 0;
}
struct Buffer {
  uint32_t type = 0, index = 0, off = 0, capacity = 0, size = 0, port = 0, base = kArenaBase;
  bool queued = false, pendingRelease = false, readonly = false, released = false;
  uint32_t iova() const { return base + off; }
};
struct Layout {
  Buffer buf[kSlots] = {};
  unsigned used = 0, pictureCount = 0;
  uint32_t bytes = 0, base = kArenaBase, apertureBytes = 0;
  bool general = false;
  bool hevc = false;
  bool vp9 = false;
  bool av1 = false;
  // AVC above 1920x1088 (AVC-4K.md): fixed at init from the stream's coded size, so a PSC that adopts a smaller coded
  // geometry never changes the aperture or the picture cap of a layout that is already mapped.
  bool avcWide = false;
  AvcGeometry geometry;
  HevcGeometry hevcGeometry;
  Vp9Geometry vp9Geometry;
  Av1Geometry av1Geometry;
  uint32_t arenaLimit() const { return hevc || avcWide || vp9 || av1 ? kArenaBytes : kAvcArenaBytes; }
  uint32_t arenaBytes() const {
    if (!hevc && !avcWide && !vp9 && !av1) return kAvcArenaBytes;
    // Back the complete stream-specific layout: one scratch generation, the
    // required DPB/RAW pairs and their guards. The 4K ceiling is not a minimum
    // allocation for an admitted 1080p session. L3 coverage needs 2 MiB units.
    const uint64_t span = (uint64_t(bytes) + 0x1fffff) & ~0x1fffffull;
    return bytes && span <= kArenaBytes ? uint32_t(span) : 0;
  }
  unsigned scratchCount() const { return vp9 ? Vp9Geometry::ScratchCount : av1 ? Av1Geometry::ScratchCount : hevc ? HevcGeometry::ScratchCount : general ? AvcGeometry::ScratchCount : 5; }
  // iris_vpu_buf_count: one BIN/COMV/NON_COMV/LINE/PERSIST generation. The
  // reconfigure path releases it, waits for RELEASE_DONE, then queues it again.
  unsigned scratchSets() const { return 1; }
  unsigned maxN() const { return vp9 ? Vp9Geometry::MaxN : av1 ? Av1Geometry::MaxN : hevc ? pictureCount : avcWide ? kWideAvcMaxN : general ? AvcGeometry::MaxN : kMaxN; }
  // The vp9 generations hold BIN and LINE only (no COMV/NON_COMV); the av1 ones hold BIN, COMV,
  // LINE and the AV1-only PARTIAL (no NON_COMV); the AVC/HEVC ones follow scratchType[].
  uint32_t scratchBufType(unsigned i) const {
    return vp9 ? (i == 0 ? Bin : Line) : av1 ? (i == 0 ? Bin : i == 1 ? Comv : i == 2 ? Line : Partial) : scratchType[i];
  }
  uint32_t scratchSize(unsigned i, unsigned n) const { return av1 ? av1Geometry.scratchBytes(i, n) : vp9 ? vp9Geometry.scratchBytes(i, n) : hevc ? hevcGeometry.scratchBytes(i, n) : general ? geometry.scratchBytes(i, n) : scratchBytes(i, n); }
  uint32_t rawBytes() const { return av1 ? av1Geometry.raw : vp9 ? vp9Geometry.raw : hevc ? hevcGeometry.raw : general ? geometry.raw : kRawBytes; }
  uint32_t dpbBytes() const { return av1 ? av1Geometry.dpb : vp9 ? vp9Geometry.dpb : hevc ? hevcGeometry.dpb : general ? geometry.dpb : kDpbBytes; }
  uint32_t uvOffset() const { return av1 ? av1Geometry.uvOffset : vp9 ? vp9Geometry.uvOffset : hevc ? hevcGeometry.uvOffset : general ? geometry.uvOffset : kUvOffset; }
  uint32_t persistBytes() const { return av1 ? kPersistBytesAv1 : vp9 ? kPersistBytesVp9 : hevc ? HevcGeometry::PersistBytes : 498176; }
  // The reserved coded geometry of the layout, for the output stride/scanline properties.
  uint32_t picWidth() const { return av1 ? av1Geometry.width : vp9 ? vp9Geometry.width : hevc ? hevcGeometry.width : general ? geometry.width : 320; }
  uint32_t picHeight() const { return av1 ? av1Geometry.height : vp9 ? vp9Geometry.height : hevc ? hevcGeometry.height : general ? geometry.height : 240; }
  uint32_t picStride() const { return av1 ? av1Geometry.stride : vp9 ? vp9Geometry.stride : hevc ? hevcGeometry.stride : general ? geometry.stride : 384; }
  uint32_t picScanlines() const { return av1 ? av1Geometry.scanlines : vp9 ? vp9Geometry.scanlines : hevc ? hevcGeometry.scanlines : general ? geometry.scanlines : 256; }
  bool setBase(uint32_t newBase) {
    if (newBase < kArenaBase || (newBase & ((2 * 1024 * 1024) - 1))) return false;
    base = newBase;
    for (unsigned i = 0; i < used; ++i) buf[i].base = newBase;
    return true;
  }
  bool add(uint32_t type, unsigned index, uint32_t capacity, uint32_t port)
  {
    const uint64_t off = (uint64_t(bytes) + 16383) & ~16383ull;
    const uint64_t end = off + ((uint64_t(capacity) + 16383) & ~16383ull) + 16384; // invalid guard, including XNU page boundary
    if (!capacity || used >= kSlots || end > arenaLimit())
      return false;
    Buffer &b = buf[used++];
    b = Buffer{};
    b.type = type;
    b.index = index;
    b.off = uint32_t(off);
    b.capacity = capacity;
    b.size = capacity;
    b.port = port;
    b.base = base;
    bytes = uint32_t(end);
    return true;
  }
  bool init()
  {
    used = bytes = 0;
    pictureCount = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    geometry = AvcGeometry{};
    hevcGeometry = HevcGeometry{};
    vp9Geometry = Vp9Geometry{};
    av1Geometry = Av1Geometry{};
    return populate();
  }
  bool init(uint32_t codedWidth, uint32_t codedHeight)
  {
    used = bytes = 0;
    pictureCount = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    hevcGeometry = HevcGeometry{};
    vp9Geometry = Vp9Geometry{};
    av1Geometry = Av1Geometry{};
    if (!geometry.configure(codedWidth, codedHeight)) return false;
    general = true;
    avcWide = AvcGeometry::wide(codedWidth, codedHeight);
    return populate();
  }
  // The reservation follows the SPS: max_dec_pic_buffering plus the declared
  // reorder depth. Eight pictures is the dual-4K admission ceiling, not a
  // fixed allocation for streams that need fewer.
  bool initHevc(uint32_t codedWidth, uint32_t codedHeight, uint32_t depth, unsigned pictures = 8)
  {
    used = bytes = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    geometry = AvcGeometry{};
    vp9Geometry = Vp9Geometry{};
    av1Geometry = Av1Geometry{};
    if (pictures < 4 || pictures > HevcGeometry::MaxN || !hevcGeometry.configure(codedWidth, codedHeight, depth)) return false;
    pictureCount = pictures;
    general = hevc = true;
    return populate();
  }
  bool initVp9(uint32_t codedWidth, uint32_t codedHeight, uint32_t depth)
  {
    used = bytes = 0;
    pictureCount = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    geometry = AvcGeometry{};
    hevcGeometry = HevcGeometry{};
    av1Geometry = Av1Geometry{};
    if (!vp9Geometry.configure(codedWidth, codedHeight, depth)) return false;
    general = vp9 = true;
    return populate();
  }
  bool initAv1(uint32_t codedWidth, uint32_t codedHeight, uint32_t depth)
  {
    used = bytes = 0;
    pictureCount = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    geometry = AvcGeometry{};
    hevcGeometry = HevcGeometry{};
    vp9Geometry = Vp9Geometry{};
    if (!av1Geometry.configure(codedWidth, codedHeight, depth)) return false;
    general = av1 = true;
    return populate();
  }
  bool populate()
  {
    used = bytes = 0;
    const uint32_t input = vp9 ? kInputBytesVp9 : kInputBytes;
    if (!add(Bitstream, 0, input, 1) || !add(Bitstream, 1, input, 1) || !add(Persist, 0, persistBytes(), 0))
      return false;
    for (unsigned set = 0; set < scratchSets(); ++set)
      for (unsigned i = 0; i < scratchCount(); ++i) {
        const uint32_t type = scratchBufType(i);
        const uint32_t capacity = av1 && type == Partial ? av1Geometry.partialCapacity : scratchSize(i, maxN());
        if (!add(type, set, capacity, 1))
          return false;
      }
    for (unsigned i = 0; i < maxN(); ++i)
      if (!add(Dpb, i, dpbBytes(), 2) || !add(Raw, i, rawBytes(), 2))
        return false;
    return used == 3 + scratchSets() * scratchCount() + 2 * maxN();
  }
  Buffer *find(uint32_t type, uint32_t index)
  {
    for (unsigned i = 0; i < used; ++i)
      if (buf[i].type == type && buf[i].index == index)
        return &buf[i];
    return nullptr;
  }
  bool mapped(unsigned page) const
  {
    if (page >= arenaBytes() / 4096) return false;
    const uint32_t off = page * 4096;
    for (unsigned i = 0; i < used; ++i)
      if (off >= buf[i].off && off - buf[i].off < ((uint64_t(buf[i].capacity) + 4095) & ~4095ull))
        return true;
    return false;
  }
};
// CPU hash reads active pixels only. Both kernel SHA256 and the independent host implementation use this traversal.
template <class Update> void activeRows(const volatile uint8_t *base, Update update)
{
  uint8_t row[320];
  for (unsigned plane = 0; plane < 2; ++plane)
    for (unsigned y = 0; y < (plane ? 120u : 240u); ++y) {
      const uint32_t off = (plane ? kUvOffset : 0) + 384 * y;
      for (unsigned x = 0; x < 320; ++x)
        row[x] = base[off + x];
      update(row, sizeof row);
    }
}
inline void hexDigest(const uint8_t digest[32], char text[65])
{
  const char hex[] = "0123456789abcdef";
  for (unsigned i = 0; i < 32; ++i) {
    text[2 * i] = hex[digest[i] >> 4];
    text[2 * i + 1] = hex[digest[i] & 15];
  }
  text[64] = 0;
}
inline bool sameText(const char *a, const char *b)
{
  for (unsigned i = 0; i < 65; ++i)
    if (a[i] != b[i])
      return false;
  return true;
}
} // namespace session
} // namespace pianovideo
