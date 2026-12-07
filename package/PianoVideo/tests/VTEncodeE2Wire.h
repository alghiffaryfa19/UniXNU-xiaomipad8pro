// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once

#include "../vt/PianoVideoVTContract.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace e2host {
using namespace vtwire;
using Bytes = std::vector<uint8_t>;
using Uuid = std::array<uint8_t, 16>;
constexpr uint32_t kVersion = 6;
constexpr uint32_t kContinuation = 0x10, kAsync = 1, kDropped = 2;
constexpr size_t kMessageLimit = 0x4000;

struct Time {
  int64_t value = 0;
  int32_t scale = 0;
  uint32_t flags = 0;
  int64_t epoch = 0;

  static constexpr uint32_t valid = 1, rounded = 2, positiveInfinity = 4, negativeInfinity = 8, indefinite = 16;

  bool invalid() const { return !(flags & valid); }
  bool numeric() const { return (flags & ~rounded) == valid && scale > 0; }
  bool nonnumeric() const {
    const auto kind = flags & ~(valid | rounded);
    return invalid() || kind == positiveInfinity || kind == negativeInfinity || kind == indefinite;
  }
  bool operator==(const Time &) const = default;
};

inline bool atOrBefore(Time pts, Time cutoff) {
  assert(pts.numeric() && cutoff.numeric());
  if (pts.epoch != cutoff.epoch) return pts.epoch < cutoff.epoch;
  return __int128(pts.value) * cutoff.scale <= __int128(cutoff.value) * pts.scale;
}

inline void atom(Bytes &out, uint32_t type, std::span<const uint8_t> body) {
  const size_t offset = out.size();
  out.resize(offset + 8);
  put32(out.data() + offset, uint32_t(body.size() + 8));
  put32(out.data() + offset + 4, type);
  out.insert(out.end(), body.begin(), body.end());
}

inline void appendLittle(Bytes &out, uint64_t value, unsigned size) {
  for (unsigned i = 0; i < size; ++i) out.push_back(uint8_t(value >> (8 * i)));
}

inline uint64_t little(const uint8_t *p, unsigned length) {
  uint64_t value = 0;
  for (unsigned i = 0; i < length; ++i) value |= uint64_t(p[i]) << (8 * i);
  return value;
}

inline Bytes plistBytes(const Plist &plist, int root) {
  Bytes bytes(4096);
  const auto size = plist.write(root, bytes.data(), uint32_t(bytes.size()));
  assert(size);
  bytes.resize(size);
  return bytes;
}

inline int stringDict(Plist &plist, std::initializer_list<const char *> names, std::initializer_list<int> values) {
  assert(names.size() == values.size() && names.size() <= Plist::MaxNodes);
  int keys[Plist::MaxNodes];
  std::ranges::transform(names, keys, [&](const char *name) { return plist.string(name); });
  return plist.dict(keys, values.begin(), uint32_t(names.size()));
}

// Bounded binary plist view for the ASCII, integer, Boolean and container
// objects exercised here. Offsets, references and spans are checked before use.
// Inbound properties are flat dictionaries and their values are checked by type.
class PlistView {
  std::span<const uint8_t> bytes;
  size_t table = 0, count = 0, offsetBytes = 0, refBytes = 0;

  static uint64_t read(std::span<const uint8_t> field) {
    uint64_t value = 0;
    for (auto byte : field) value = (value << 8) | byte;
    return value;
  }

  std::span<const uint8_t> object(size_t id) const {
    if (!count || id >= count) return {};
    const auto offset = read(bytes.subspan(table + id * offsetBytes, offsetBytes));
    if (offset < 8 || offset >= table) return {};
    // Limit the read to this object's extent, even for unordered object tables.
    size_t end = table;
    for (size_t i = 0; i < count; ++i) {
      const auto next = read(bytes.subspan(table + i * offsetBytes, offsetBytes));
      if (i != id && next == offset) return {};
      if (next > offset && next < end) end = size_t(next);
    }
    return bytes.subspan(size_t(offset), end - size_t(offset));
  }

  std::optional<std::span<const uint8_t>> body(size_t id, unsigned kind, size_t unit = 1) const {
    auto data = object(id);
    if (data.empty() || data[0] >> 4 != kind) return {};
    uint64_t length = data[0] & 15;
    data = data.subspan(1);
    if (length == 15) {
      if (data.empty() || data[0] < 0x10 || data[0] > 0x13) return {};
      const size_t width = size_t(1) << (data[0] & 15);
      if (data.size() <= width) return {};
      length = read(data.subspan(1, width));
      data = data.subspan(1 + width);
    }
    if (length > data.size() / unit || length * unit != data.size()) return {};
    return data;
  }

public:
  size_t top = 0;

  explicit PlistView(std::span<const uint8_t> data) : bytes(data) {
    if (bytes.size() < 42 || memcmp(bytes.data(), "bplist00", 8)) return;
    const auto trailer = bytes.last(32);
    offsetBytes = trailer[6];
    refBytes = trailer[7];
    const auto objects = read(trailer.subspan(8, 8));
    const auto root = read(trailer.subspan(16, 8));
    const auto offsets = read(trailer.subspan(24, 8));
    if (!offsetBytes || offsetBytes > 8 || !refBytes || refBytes > 8 || root >= objects ||
        objects > Plist::MaxNodes || offsets < 9 || offsets > bytes.size() - 32 ||
        objects * offsetBytes != bytes.size() - 32 - offsets) return;
    count = size_t(objects);
    table = size_t(offsets);
    top = size_t(root);
  }

  std::optional<int64_t> integer(size_t id) const {
    const auto data = object(id);
    if (data.empty() || data[0] < 0x10 || data[0] > 0x13 ||
        data.size() != 1 + (size_t(1) << (data[0] & 15))) return {};
    // The binary plist format uses an eight-byte object for negative integers.
    return int64_t(read(data.subspan(1)));
  }

  // A double, as its IEEE-754 bits.
  std::optional<uint64_t> real(size_t id) const {
    const auto data = object(id);
    if (data.size() != 9 || data[0] != 0x23) return {};
    return read(data.subspan(1));
  }

  std::optional<bool> boolean(size_t id) const {
    const auto data = object(id);
    if (data.size() != 1 || (data[0] != 8 && data[0] != 9)) return {};
    return data[0] == 9;
  }

  std::optional<std::string_view> string(size_t id) const {
    const auto data = body(id, 5);
    if (!data || std::ranges::any_of(*data, [](auto byte) { return byte > 127; })) return {};
    return std::string_view(reinterpret_cast<const char *>(data->data()), data->size());
  }

  std::optional<std::vector<size_t>> references(size_t id, bool dictionary) const {
    if (!count) return {};
    const auto data = body(id, dictionary ? 13 : 10, refBytes * (dictionary ? 2 : 1));
    if (!data) return {};
    std::vector<size_t> refs;
    for (size_t at = 0; at < data->size(); at += refBytes) {
      const auto ref = read(data->subspan(at, refBytes));
      if (ref >= count || object(size_t(ref)).empty()) return {};
      refs.push_back(size_t(ref));
    }
    return refs;
  }

  std::optional<size_t> key(size_t dict, std::string_view name) const {
    const auto refs = references(dict, true);
    if (!refs) return {};
    const auto size = refs->size() / 2;
    for (size_t i = 0; i < size; ++i)
      if (string((*refs)[i]) == name) return (*refs)[size + i];
    return {};
  }
};

inline void parameter(Bytes &out, uint32_t key, uint32_t type, std::span<const uint8_t> payload) {
  std::array<uint8_t, 16> prefix{};
  put32(prefix.data(), uint32_t(prefix.size() + payload.size()));
  put32(prefix.data() + 4, cc("para"));
  put32(prefix.data() + 8, key);
  put32(prefix.data() + 12, type);
  out.insert(out.end(), prefix.begin(), prefix.end());
  out.insert(out.end(), payload.begin(), payload.end());
}

inline Bytes messageBytes(uint32_t type, uint32_t flags, const Uuid &uuid, uint64_t request) {
  Bytes out(HeaderBytes);
  Writer writer(out.data(), uint32_t(out.size()));
  writer.header(type, flags, uuid.data(), request);
  assert(writer.ok());
  return out;
}

inline void word(Bytes &out, uint32_t key, uint32_t type, uint32_t value) {
  std::array<uint8_t, 4> data;
  put32(data.data(), value);
  parameter(out, key, type, data);
}

inline void integer64(Bytes &out, uint32_t key, int64_t value) {
  std::array<uint8_t, 8> data;
  put64(data.data(), uint64_t(value));
  parameter(out, key, cc("=s64"), data);
}

inline void timeParameter(Bytes &out, uint32_t key, Time time) {
  std::array<uint8_t, 24> data;
  put64(data.data(), uint64_t(time.value));
  put32(data.data() + 8, uint32_t(time.scale));
  put32(data.data() + 12, time.flags);
  put64(data.data() + 16, uint64_t(time.epoch));
  parameter(out, key, cc("=tim"), data);
}

struct Message {
  Header h;
  Uuid uuid;
  unsigned fields = 0;
  std::span<const uint8_t> params;

  bool read(std::span<const uint8_t> bytes) {
    using pianovideo::vtcontract::kMaxMessageBytes;
    if (bytes.size() > kMaxMessageBytes || !header(bytes.data(), uint32_t(bytes.size()), h) ||
        be64(bytes.data() + 40) || !pianovideo::vtcontract::message(bytes.data(), uint32_t(bytes.size()))) return false;
    std::ranges::copy(h.uuid, uuid.begin());
    params = bytes.subspan(HeaderBytes);
    const auto *at = params.data(), *end = at + params.size();
    Atom field;
    fields = 0;
    while (next(at, end, field)) ++fields;
    return true;
  }

  std::optional<std::span<const uint8_t>> get(uint32_t key, uint32_t type) const {
    Param p;
    if (!param(params.data(), uint32_t(params.size()), key, p) || p.type != type) return {};
    return std::span(p.value, p.size);
  }

  template <size_t Size>
  const uint8_t *getFixed(uint32_t key, uint32_t type) const {
    const auto value = get(key, type);
    return value && value->size() == Size ? value->data() : nullptr;
  }

  bool has(uint32_t key) const {
    Param p;
    return param(params.data(), uint32_t(params.size()), key, p);
  }

  std::optional<Time> time(uint32_t key) const {
    const auto *p = getFixed<24>(key, cc("=tim"));
    if (!p) return {};
    return Time{int64_t(be64(p)), int32_t(be32(p + 8)), be32(p + 12), int64_t(be64(p + 16))};
  }
};

struct Emission {
  int64_t token = 0;
  int32_t error = 0;
  uint32_t info = 0;
  Uuid pixel{};
};

struct FragmentWriter {
  Emission frame;
  Bytes sample;
  size_t offset = 0;

  Bytes next(const Uuid &uuid, uint64_t request) const {
    auto bytes = messageBytes(cc("Eemt"), FlagHostRequest, uuid, request);
    if (!offset) {
      integer64(bytes, cc(",frm"), frame.token);
      word(bytes, cc(",err"), cc("=s32"), uint32_t(frame.error));
      word(bytes, cc(",efl"), cc("=u32"), frame.info);
      parameter(bytes, cc(",uui"), cc("=uui"), frame.pixel);
    }
    if (!sample.empty()) {
      const auto size = std::min(sample.size() - offset, kMessageLimit - bytes.size() - 16);
      parameter(bytes, cc(",sbf"), cc("=sbf"), std::span(sample).subspan(offset, size));
      if (offset + size < sample.size()) put32(bytes.data() + 12, kContinuation);
    }
    return bytes;
  }
};

struct FragmentReader {
  uint64_t active = 0, last = 0;
  size_t expected = 0;
  Emission frame;
  Bytes partial, sample, cachedFormat;

  bool receive(std::span<const uint8_t> bytes, const Uuid &session) {
    Message message;
    if (bytes.size() > kMessageLimit || !message.read(bytes) || message.h.type != cc("Eemt") ||
        message.uuid != session || message.h.request <= last ||
        (message.h.flags != kContinuation && message.h.flags != FlagHostRequest)) return false;
    const bool more = message.h.flags == kContinuation;
    const auto piece = message.get(cc(",sbf"), cc("=sbf"));
    if ((message.has(cc(",sbf")) && (!piece || piece->empty())) ||
        (more && (!piece || bytes.size() != kMessageLimit))) return false;

    Emission metadata = frame;
    size_t sampleSize = expected;
    if (!active) {
      const auto *token = message.getFixed<8>(cc(",frm"), cc("=s64"));
      const auto *error = message.getFixed<4>(cc(",err"), cc("=s32"));
      const auto *info = message.getFixed<4>(cc(",efl"), cc("=u32"));
      const auto *pixel = message.getFixed<16>(cc(",uui"), cc("=uui"));
      if (!token || !error || !info || !pixel || message.fields != (piece ? 5u : 4u) ||
          (piece && (piece->size() < 8 || be32(piece->data() + 4) != cc("sbuf") || be32(error)))) return false;
      const size_t size = piece ? be32(piece->data()) : 0;
      const size_t have = piece ? piece->size() : 0;
      if (size > pianovideo::vtcontract::kMaxMessageBytes || (more ? size <= have : size != have) ||
          (!piece && !be32(error) && !(be32(info) & kDropped))) return false;
      metadata = {int64_t(be64(token)), int32_t(be32(error)), be32(info), {}};
      std::copy_n(pixel, metadata.pixel.size(), metadata.pixel.begin());
      sampleSize = size;
    } else {
      if (message.h.request != active || !piece || message.fields != 1) return false;
      const size_t remaining = expected - partial.size();
      if (more ? piece->size() >= remaining : piece->size() != remaining) return false;
    }
    if (more) {
      partial.insert(partial.end(), piece->begin(), piece->end());
      frame = metadata;
      expected = sampleSize;
      active = message.h.request;
      return true;
    }

    Bytes assembled = partial;
    if (piece) assembled.insert(assembled.end(), piece->begin(), piece->end());
    if (!assembled.empty()) {
      using namespace pianovideo::vtcontract;
      const auto *body = assembled.data() + 8;
      const auto size = uint32_t(assembled.size() - 8);
      Atom format;
      if (!atoms(body, size)) return false;
      if (find(body, size, cc("fdsc"), format)) {
        if (!unique(body, size, cc("fdsc"), format) || !format.size) return false;
        cachedFormat.assign(format.body, format.body + format.size);
      } else if (cachedFormat.empty()) {
        return false;
      }
    }
    frame = metadata;
    sample = std::move(assembled);
    partial.clear();
    active = 0;
    last = message.h.request;
    return true;
  }
};
} // namespace e2host
