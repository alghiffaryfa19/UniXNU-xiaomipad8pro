// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer vt_encode_e2_contract_host.cpp -o /tmp/vt_encode_e2_contract_host && /tmp/vt_encode_e2_contract_host
// Deterministic host model for the bounded E2 lifecycle in video-encode-e2-analysis.md.
// Iris, IOSurface, the VT guest and the worker scheduler are scripted.
#include "../VideoEncodeContract.h"
#include "../VideoStreamState.h"
#include "VTEncodeE2Wire.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <deque>
#include <list>
#include <optional>
#include <span>
#include <utility>
#include <vector>

// The 10-bit lane gate: the host tests run it closed (default 0).
extern "C" volatile uint32_t piano_video_enc_10bit;
volatile uint32_t piano_video_enc_10bit = 0;

namespace {
using namespace pianovideo;
using namespace e2host;
constexpr uint32_t kAvc = cc("avc1"), kHevc = cc("hvc1"), kNv12 = enc::k420v;
constexpr uint32_t kArenaBytes = 256 * 1024 * 1024;
constexpr uint32_t kTask = 7;
constexpr size_t kFrameCredits = 8;

constexpr char kOptIn[] = "piano-video-enc=1 piano-video-vt-enc=1";
constexpr std::string_view kVtOptIn = "piano-video-vt-enc=1";
constexpr char kHostID[] = "com.unixnu.pianovideo.encoder";
constexpr uint64_t kDefaultReplyMs = 1100, kCodecReplyMs = 10000;
constexpr int32_t kUnsupported = -12900, kReadOnly = -12901, kParameter = -12902, kInvalidSession = -12903;
constexpr int32_t kMalfunction = -12912, kBusy = -12915;


struct Surface {
  uint32_t task = kTask, format = kNv12, width = 0, height = 0;
  std::vector<enc::Nv12Plane> planes;
  Bytes bytes;
  unsigned pins = 0;
  bool readLocked = false;

  enc::Nv12View view() const {
    return {bytes.data(), bytes.size(), format, width, height, planes.data(), planes.size()};
  }

  bool valid(uint32_t client, const enc::Geometry &geometry) const {
    return task == client && width == geometry.width && height == geometry.height && !readLocked && enc::valid420v(view());
  }

  void copyToRaw(const enc::Geometry &g, std::span<uint8_t> raw) {
    assert(pins && !readLocked && raw.size() == g.rawBytes);
    readLocked = true;
    assert(enc::copy420v(view(), raw.data(), raw.size()));
    readLocked = false;
  }
};

void dictionaryPair(Bytes &out, uint32_t keyType, std::span<const uint8_t> key,
                    uint32_t valueType, std::span<const uint8_t> value) {
  Bytes pair;
  atom(pair, keyType, key);
  atom(pair, valueType, value);
  atom(out, cc("keyv"), pair);
}

struct SampleBuffer {
  Bytes avcc, data;
  Time pts, duration;
  bool sync = false;

  Bytes serialize(uint32_t width, uint32_t height, bool includeFormat) const {
    Bytes timing, sizes, body, sample;
    // Nested CoreMedia fields use the arm64e native byte order.
    for (Time time : {duration, pts, pts}) { // Zero B frames, DTS = PTS.
      appendLittle(timing, uint64_t(time.value), 8);
      appendLittle(timing, uint32_t(time.scale), 4);
      appendLittle(timing, time.flags, 4);
      appendLittle(timing, uint64_t(time.epoch), 8);
    }
    appendLittle(sizes, data.size(), 4);
    const std::array<uint8_t, 4> oneSample{1, 0, 0, 0};
    atom(body, cc("stia"), timing);
    atom(body, cc("nsmp"), oneSample);
    atom(body, cc("ssiz"), sizes);
    atom(body, cc("sdat"), data);
    if (includeFormat) {
      Bytes format, media, dimensions, codec, extension, description, atoms, dictionary;
      appendLittle(media, cc("vide"), 4);
      appendLittle(dimensions, width, 4);
      appendLittle(dimensions, height, 4);
      appendLittle(codec, kAvc, 4);
      atom(format, cc("mdia"), media);
      atom(format, cc("vdim"), dimensions);
      atom(format, cc("codc"), codec);
      Plist plist;
      const auto config = plistBytes(plist, plist.data(avcc.data(), uint32_t(avcc.size())));
      dictionaryPair(atoms, cc("idxk"), std::array<uint8_t, 2>{105, 0}, cc("datv"), config);
      dictionaryPair(description, cc("idxk"), std::array<uint8_t, 2>{49, 0}, cc("dict"), atoms);
      atom(extension, cc("dict"), description);
      atom(format, cc("extn"), extension);
      atom(body, cc("fdsc"), format);
    }

    Bytes dependencies, items, attachments;
    Plist plist;
    const auto depends = plistBytes(plist, plist.boolean(!sync));
    for (const char *key : {"DependsOnOthers", "NotSync"}) {
      if (sync && std::string_view(key) == "NotSync") continue;
      Plist name;
      auto encoded = plistBytes(name, name.string(key));
      dictionaryPair(dependencies, cc("strk"), encoded, cc("bulv"), depends);
    }
    atom(items, cc("dict"), dependencies);
    atom(attachments, cc("aray"), items);
    atom(body, cc("sary"), attachments);
    atom(sample, cc("sbuf"), body);
    return sample;
  }
};

std::optional<SampleBuffer> makeSample(std::span<const uint8_t> annexB, Time pts, Time duration, const Bytes &format) {
  std::array<enc::Nal, 32> nals;
  bool bad = false;
  const auto count = enc::scanAnnexB(annexB.data(), uint32_t(annexB.size()), nals.data(), nals.size(), &bad);
  if (bad || !count || count > nals.size()) return {};
  std::span<const uint8_t> sps, pps;
  SampleBuffer result{format, {}, pts, duration};
  unsigned slices = 0;
  for (const auto &nal : std::span(nals.data(), count)) {
    const auto payload = annexB.subspan(nal.offset, nal.size);
    if ((payload.front() & 0x80) || payload.size() < 2) return {};
    if (nal.type == 7 || nal.type == 8) {
      auto &parameter = nal.type == 7 ? sps : pps;
      if (!parameter.empty() || payload.size() > avc::MaxParameter || slices) return {};
      parameter = payload;
      continue;
    }
    if (nal.type == 9) { // AUD must precede the picture within this FBD.
      if (slices) return {};
      continue;
    }
    if (nal.type == 6 || nal.type == 12) continue; // Omit SEI and filler in the bounded model.
    if (nal.type != 1 && nal.type != 5) return {};
    if (slices && result.sync != (nal.type == 5)) return {};
    ++slices;
    result.sync = nal.type == 5;
    const auto offset = result.data.size();
    result.data.resize(offset + 4);
    put32(result.data.data() + offset, nal.size);
    result.data.insert(result.data.end(), payload.begin(), payload.end());
  }
  if (!slices) return {};
  if (!sps.empty() || !pps.empty()) {
    if (!result.sync || sps.size() < 4 || pps.empty()) return {};
    result.avcc = {1, sps[1], sps[2], sps[3], 0xff, 0xe1};
    auto appendParameter = [&](std::span<const uint8_t> param) {
      result.avcc.push_back(uint8_t(param.size() >> 8));
      result.avcc.push_back(uint8_t(param.size()));
      result.avcc.insert(result.avcc.end(), param.begin(), param.end());
    };
    appendParameter(sps);
    result.avcc.push_back(1); // PPS count
    appendParameter(pps);
    if (!format.empty() && result.avcc != format) return {};
  }
  if (result.avcc.empty()) return {};
  return result;
}

struct Resident {
  const bool e2Enabled;
  const bool ready;
  stream::Owner gNativeState;
  session::Layout layout;
  Bytes arena;

  explicit Resident(const char *bootArgs = "", bool nativeReady = true)
      : e2Enabled(enc::vtBootEnabled(bootArgs)), ready(nativeReady) {}

  bool published() const { return e2Enabled && ready; }

  void releaseArena() {
    layout = {};
    Bytes{}.swap(arena);
  }

  uint32_t startPeer(uint32_t codec) {
    uint32_t id = 0;
    if (gNativeState.acquire(&id)) return 0;
    assert(layout.used == 0 && arena.empty());
    if (codec == cc("E1  ")) {
      enc::Geometry geometry;
      assert(geometry.configure(640, 480) && enc::buildLayout(layout, geometry));
    } else {
      assert(codec == kAvc ? layout.init(640, 480) : layout.initHevc(1920, 1088, 10));
      assert(layout.hevc == (codec == kHevc) && !layout.find(enc::BufArp, 0));
    }
    assert(layout.mapped(0) && gNativeState.start(id));
    return id;
  }

  void closePeer(uint32_t id) {
    assert(gNativeState.closing(id, false) == 0);
    releaseArena();
    gNativeState.closed(false);
  }

  bool decode(uint32_t codec) {
    const auto id = startPeer(codec);
    if (!id) return false;
    closePeer(id);
    return true;
  }

  void resetAfterDmaStopped() {
    assert(gNativeState.phase == stream::Owner::Poisoned && layout.find(enc::BufArp, 0)->queued);
    releaseArena();
    // Preserve the serial so delayed events cannot target the next session.
    gNativeState = stream::Owner{.serial = gNativeState.serial};
  }
};

enum class Status { Ok, Cancelled, SessionError, Watchdog, Timeout };
enum class Phase { New, Created, Configured, Running, Stopping, Joined, Finalized };

struct Frame {
  int64_t token;
  Time pts, duration;
  Uuid pixel;
  Surface &surface;
  uint64_t correlation, admissionRequest, admissionDeadline;
  bool submitted = false, rawReturned = false;
  bool PVEncodeFrameDidComplete = false, PVFrameWasEmitted = false;
  bool emissionStarted = false, acknowledged = false;
  std::optional<SampleBuffer> sample;
};

struct Completion {
  int64_t token;
  Uuid pixel;
  Status status;
  bool delivered;
  std::optional<SampleBuffer> sample;
};

// A bounded reply queue with a scripted selector-4 notification. A failed
// enqueue is retried from the same fragment offset after the next wakeup.
struct ReplyQueue {
  static constexpr size_t capacity = 256 * 1024, entryHeader = 4;
  std::deque<Bytes> messages;
  size_t used = 0;
  bool waiting = false;

  bool enqueue(Bytes bytes) {
    if (bytes.size() + entryHeader > capacity - used) {
      waiting = true;
      return false;
    }
    used += bytes.size() + entryHeader;
    messages.push_back(std::move(bytes));
    return true;
  }

  Bytes dequeue() {
    assert(!messages.empty());
    auto bytes = std::move(messages.front());
    messages.pop_front();
    used -= bytes.size() + entryHeader;
    return bytes;
  }

  void selector4() { waiting = false; }
};

struct Property {
  const char *name;
  uint32_t enc::Settings::*member = nullptr;
  uint32_t minimum = 0, maximum = 0;
  const char *text = nullptr;
  bool flag = false;

  int value(Plist &plist, const enc::Settings &settings) const {
    if (member) return plist.integer(settings.*member);
    if (text) return plist.string(text);
    return plist.boolean(flag);
  }
};

constexpr std::array kProperties{
    Property{"AverageBitRate", &enc::Settings::bitrate, 100000, 40000000},
    Property{"ExpectedFrameRate", &enc::Settings::fps, 1, enc::kMaxFps},
    Property{"MaxKeyFrameInterval", &enc::Settings::gop, 1, 300},
    Property{.name = "ProfileLevel", .text = "H264_High_5_0"},
    Property{"AllowFrameReordering"},
    Property{.name = "UsingHardwareAcceleratedVideoEncoder", .flag = true},
};

const Property *property(std::string_view name) {
  const auto it = std::ranges::find_if(kProperties, [&](const auto &item) { return item.name == name; });
  return it != kProperties.end() ? &*it : nullptr;
}

Bytes statusReply(uint32_t type, const Uuid &uuid, uint64_t request, int32_t error = 0, uint32_t info = 0) {
  auto bytes = messageBytes(type, FlagReply, uuid, request);
  word(bytes, cc(",err"), cc("=s32"), uint32_t(error));
  if (type == cc("efrm")) word(bytes, cc(",inf"), cc("=u32"), info);
  return bytes;
}

struct Encoder {
  Resident &core;
  Phase phase = Phase::New;
  enc::Geometry geometry;
  enc::Settings settings;
  uint32_t sid = 0;
  std::array<Frame *, enc::kRaws> rawSlots{};
  std::list<Frame> pending;
  std::vector<Completion> completed;
  Uuid uuid{};
  Bytes format, sentFormat;
  ReplyQueue replies;
  FragmentReader guest;
  FragmentWriter emission;
  Status emissionStatus = Status::Ok;
  Frame *awaiting = nullptr;
  uint64_t now = 0, nextCorrelation = 0, lastRequest = 0, emitDeadline = 0;
  uint64_t flushRequest = 0, invalidateRequest = 0, flushDeadline = 0, invalidateDeadline = 0;
  uint64_t flushThrough = 0, shutdownDeadline = 0;
  std::optional<Time> flushCutoff;
  std::optional<Status> flushReply, invalidateReply;
  Status stopReason = Status::Cancelled;
  bool bitstreamStopped = false, rawStopped = false, closed = false, quarantined = false, abandoned = false;
  bool releaseRequested = false, finalEnqueued = false;

  explicit Encoder(Resident &resident) : core(resident) {}

  bool create(uint32_t codec, uint32_t version) {
    if (!core.published() || phase != Phase::New || codec != kAvc || version != kVersion) return false;
    phase = Phase::Created;
    return true;
  }

  bool configure(uint32_t width, uint32_t height) {
    const bool supported = (width == 640 && height == 480) || (width == 1280 && height == 720) ||
                           (width == 1920 && height == 1080);
    if (phase != Phase::Created || !supported || !geometry.configure(width, height)) return false;
    phase = Phase::Configured;
    return true;
  }

  bool prepare() {
    if (phase != Phase::Configured || core.gNativeState.acquire(&sid)) return false;
    assert(enc::buildLayout(core.layout, geometry));
    assert(core.layout.arenaBytes() == kArenaBytes && core.layout.bytes <= kArenaBytes);
    core.arena.resize(core.layout.bytes);
    for (auto &b : std::span(core.layout.buf, core.layout.used))
      b.queued = b.type != enc::BufRaw;
    assert(core.gNativeState.start(sid));
    phase = Phase::Running;
    return true;
  }

  int32_t checkFrame(int64_t token, const Uuid &pixel, const Surface &surface, Time pts, Time duration) const {
    if (phase != Phase::Configured && phase != Phase::Running) return kInvalidSession;
    if (!surface.valid(kTask, geometry) || pixel == Uuid{} || !pts.numeric() ||
        (!duration.invalid() && (!duration.numeric() || duration.value < 0)) ||
        std::ranges::any_of(pending, [&](const Frame &frame) {
          return frame.token == token || frame.pixel == pixel;
        })) return kParameter;
    if (pending.size() >= kFrameCredits) return kBusy;
    return 0;
  }

  int32_t admit(int64_t token, Uuid pixel, Surface &surface, Time pts, Time duration, uint64_t request) {
    if (const auto error = checkFrame(token, pixel, surface, pts, duration)) return error;
    if (phase == Phase::Configured && !prepare()) return kBusy;
    pending.push_back(Frame{.token = token, .pts = pts, .duration = duration, .pixel = pixel, .surface = surface,
                            .correlation = ++nextCorrelation, .admissionRequest = request,
                            .admissionDeadline = now + kCodecReplyMs, .PVEncodeFrameDidComplete = !request,
                            .sample = {}});
    ++surface.pins;
    return 0;
  }

  bool admit(int64_t token, Uuid pixel, Surface &surface, Time pts, Time duration) {
    return admit(token, pixel, surface, pts, duration, 0) == 0;
  }

  Bytes admissionReply(uint64_t request) {
    if (!request || abandoned) return {};
    const auto frame = std::ranges::find(pending, request, &Frame::admissionRequest);
    if (frame == pending.end() || frame->PVEncodeFrameDidComplete || now >= frame->admissionDeadline) return {};
    auto bytes = statusReply(cc("efrm"), uuid, request, 0, kAsync);
    frame->PVEncodeFrameDidComplete = true;
    if (frame->acknowledged) retire(*frame);
    return bytes;
  }

  unsigned submitRaw() {
    if (phase != Phase::Running) return 0;
    unsigned queued = 0;
    for (auto &frame : pending) {
      if (frame.submitted) continue;
      const auto slot = std::ranges::find(rawSlots, nullptr);
      if (slot == rawSlots.end()) break;
      auto &b = *core.layout.find(enc::BufRaw, unsigned(slot - rawSlots.begin()));
      assert(!b.queued);
      frame.surface.copyToRaw(geometry, std::span(core.arena).subspan(b.off, b.capacity));
      *slot = &frame;
      b.queued = frame.submitted = true;
      ++queued;
    }
    return queued;
  }

  bool rawDone(uint32_t id, unsigned index, uint64_t /* timestamp */) {
    // Iris EBD reports slot ownership. Firmware can zero the PTS (6716eceeb).
    if (id != sid || phase != Phase::Running || index >= rawSlots.size() || !rawSlots[index]) return false;
    rawSlots[index]->rawReturned = true;
    rawSlots[index] = nullptr;
    core.layout.find(enc::BufRaw, index)->queued = false;
    return true;
  }

  bool bitstreamDone(uint32_t id, unsigned index, uint64_t correlation, std::span<const uint8_t> payload) {
    if (id != sid || phase != Phase::Running || index >= enc::kBitstreams) return false;
    auto &b = *core.layout.find(enc::BufBitstream, index);
    if (!b.queued || payload.size() > b.capacity) return false;
    const auto frame = std::ranges::find(pending, correlation, &Frame::correlation);
    if (frame == pending.end() || !frame->submitted || frame->sample || frame->emissionStarted) return false;
    auto buffer = std::span(core.arena).subspan(b.off, payload.size());
    std::ranges::copy(payload, buffer.begin());
    b.queued = false;
    auto sample = makeSample(buffer, frame->pts, frame->duration, format);
    b.queued = true; // Requeue after copying. The guest owns independent sample bytes.
    if (!sample) return false;
    format = sample->avcc;
    frame->sample = std::move(sample);
    return true;
  }

  bool flush(Time cutoff = {}, uint64_t request = 0) {
    if ((phase != Phase::Created && phase != Phase::Configured && phase != Phase::Running) || flushCutoff || flushRequest ||
        (!cutoff.numeric() && !cutoff.nonnumeric())) return false;
    flushCutoff = cutoff;
    flushThrough = nextCorrelation;
    flushRequest = request;
    flushDeadline = now + kCodecReplyMs;
    flushReply.reset();
    return true;
  }

  bool stop(Status reason, bool clientDied = false) {
    if (phase != Phase::Created && phase != Phase::Configured && phase != Phase::Running) return false;
    assert(reason != Status::Ok);
    phase = Phase::Stopping;
    stopReason = reason;
    closed = !sid;
    shutdownDeadline = now + kDefaultReplyMs;
    quarantined = sid && reason == Status::Watchdog;
    if (sid) assert(core.gNativeState.closing(sid, false) == 0);
    if (flushCutoff) {
      flushCutoff.reset();
      flushReply = reason;
    }
    if (clientDied) disconnect();
    return true;
  }

  void disconnect() {
    if (phase == Phase::Created || phase == Phase::Configured || phase == Phase::Running) stop(Status::Cancelled);
    if (phase == Phase::Joined) phase = Phase::Finalized;
    abandoned = true;
    replies = {};
    guest = {};
    invalidateReply.reset();
  }

  void advance(uint64_t milliseconds) {
    now += milliseconds;
    if (phase == Phase::Stopping && !closed && !quarantined && now >= shutdownDeadline) {
      quarantined = true;
      stopReason = Status::Timeout;
    }
    const bool frameTimeout = std::ranges::any_of(pending, [&](const Frame &frame) {
      return !frame.PVEncodeFrameDidComplete && now >= frame.admissionDeadline;
    });
    if (abandoned || !((awaiting && now >= emitDeadline) || (flushCutoff && now >= flushDeadline) ||
                       (invalidateRequest && phase == Phase::Stopping && now >= invalidateDeadline) || frameTimeout)) return;
    stop(Status::Timeout);
    stopReason = Status::Timeout;
    if (sid && !closed) quarantined = true;
    disconnect();
  }

  bool stopAck(uint32_t port) {
    if (phase != Phase::Stopping || quarantined || closed) return false;
    if (port == enc::PortBitstream && !bitstreamStopped) bitstreamStopped = true;
    else if (port == enc::PortRaw && bitstreamStopped && !rawStopped) {
      rawStopped = true;
      rawSlots.fill(nullptr);
    } else return false;
    for (auto &b : std::span(core.layout.buf, core.layout.used))
      if (b.port == port) b.queued = false;
    return true;
  }

  bool closeAck() {
    if (phase != Phase::Stopping || !bitstreamStopped || !rawStopped || closed || quarantined) return false;
    assert(core.layout.find(enc::BufArp, 0)->queued);
    closed = true;
    core.releaseArena();
    return true;
  }

  void retire(Frame &frame) {
    assert(frame.surface.pins && !frame.surface.readLocked);
    --frame.surface.pins;
    pending.erase(std::ranges::find(pending, frame.token, &Frame::token));
  }

  void beginEmission(Frame &frame, Status status) {
    assert(!awaiting && !frame.emissionStarted);
    frame.emissionStarted = true;
    awaiting = &frame;
    ++lastRequest;
    emitDeadline = now + kDefaultReplyMs;
    finalEnqueued = false;
    emissionStatus = status;
    emission = {{frame.token, status == Status::Ok ? 0 : kMalfunction,
                 kAsync | (status == Status::Ok ? 0u : kDropped), frame.pixel}, {}};
    if (status == Status::Ok)
      emission.sample = frame.sample->serialize(geometry.width, geometry.height, frame.sample->avcc != sentFormat);
    pumpOutput();
  }

  void pumpOutput() {
    if (!awaiting || finalEnqueued || replies.waiting || abandoned) return;
    while (!finalEnqueued) {
      auto bytes = emission.next(uuid, lastRequest);
      Message message;
      assert(message.read(bytes));
      const auto piece = message.get(cc(",sbf"), cc("=sbf"));
      const auto size = piece ? piece->size() : 0;
      if (!replies.enqueue(std::move(bytes))) return;
      emission.offset += size;
      finalEnqueued = message.h.flags == FlagHostRequest;
    }
    if (emissionStatus == Status::Ok) sentFormat = awaiting->sample->avcc;
    completed.push_back({awaiting->token, awaiting->pixel, emissionStatus, false,
                         emissionStatus == Status::Ok ? std::move(awaiting->sample) : std::nullopt});
  }

  bool receiveOutput() {
    if (!awaiting || replies.messages.empty()) return false;
    auto bytes = replies.dequeue();
    assert(guest.receive(bytes, uuid));
    if (guest.last != lastRequest) return false;
    assert(finalEnqueued && guest.frame.token == awaiting->token && guest.frame.pixel == awaiting->pixel);
    assert(guest.sample == emission.sample && !awaiting->PVFrameWasEmitted);
    awaiting->PVFrameWasEmitted = true;
    completed.back().delivered = true;
    return true;
  }

  bool ack(uint32_t id, uint64_t request) {
    if (id != sid || request != lastRequest || !awaiting || !awaiting->PVFrameWasEmitted || abandoned ||
        now >= emitDeadline) return false;
    auto &frame = *std::exchange(awaiting, nullptr);
    frame.acknowledged = true;
    if (frame.PVEncodeFrameDidComplete) retire(frame);
    return true;
  }

  bool closeFailed() {
    if (phase != Phase::Stopping || !rawStopped || closed || quarantined) return false;
    quarantined = true;
    stopReason = Status::SessionError;
    return true;
  }

  void workerStep() {
    if (flushCutoff && std::ranges::none_of(pending, [&](const Frame &frame) {
          return frame.correlation <= flushThrough && (!flushCutoff->numeric() || atOrBefore(frame.pts, *flushCutoff));
        })) {
      flushCutoff.reset();
      flushReply = Status::Ok;
    }
    pumpOutput();
    if (phase == Phase::Running) {
      if (awaiting) return;
      for (auto &frame : pending)
        if (!frame.emissionStarted && frame.sample && frame.rawReturned) {
          beginEmission(frame, Status::Ok);
          return;
        }
      return;
    }
    if (phase != Phase::Stopping || (!closed && !quarantined)) return;
    if (awaiting && !abandoned) return;
    rawSlots.fill(nullptr);
    if (awaiting) {
      if (!finalEnqueued) completed.push_back({awaiting->token, awaiting->pixel, stopReason, false, {}});
      retire(*std::exchange(awaiting, nullptr));
    }
    if (!pending.empty()) {
      auto &frame = pending.front();
      if (abandoned) {
        if (!frame.acknowledged) completed.push_back({frame.token, frame.pixel, stopReason, false, {}});
        retire(frame);
      } else {
        const auto next = std::ranges::find(pending, false, &Frame::emissionStarted);
        if (next != pending.end()) beginEmission(*next, stopReason);
      }
      return;
    }
    if (sid) core.gNativeState.closed(quarantined);
    format.clear();
    sentFormat.clear();
    guest = {};
    emission = {};
    phase = releaseRequested ? Phase::Finalized : Phase::Joined;
    if (!abandoned) invalidateReply = stopReason == Status::Cancelled ? Status::Ok : stopReason;
  }

  bool finalize() {
    if (phase == Phase::Joined) {
      phase = Phase::Finalized;
      return true;
    }
    if (phase == Phase::New || phase == Phase::Finalized || releaseRequested) return false;
    releaseRequested = true;
    disconnect();
    return true;
  }

  std::optional<Bytes> dispatch(std::span<const uint8_t> bytes, std::span<Surface *const> surfaces = {});
  std::optional<Bytes> propertyRequest(const Message &message);

};

int32_t wireStatus(Status status) {
  return status == Status::Ok ? 0 : kMalfunction;
}

std::optional<Bytes> Encoder::propertyRequest(const Message &message) {
  const auto type = message.h.type;
  auto reply = [&](int32_t status = 0) { return statusReply(type, uuid, message.h.request, status); };
  int result = -1;
  uint32_t resultKey = 0;
  Plist plist;
  enc::Settings staged = settings;
  auto stage = [&](const Property *item, const PlistView &value, size_t id) -> int32_t {
    if (!item) return kUnsupported;
    if (!item->member || phase == Phase::Running) return kReadOnly;
    const auto number = value.integer(id);
    if (!number || *number < item->minimum || *number > item->maximum) return kParameter;
    staged.*(item->member) = uint32_t(*number);
    return 0;
  };

  if (type == cc("ecop") || type == cc("eset")) {
    const auto key = message.get(cc(",key"), cc("=pls"));
    if (!key || message.fields != (type == cc("eset") ? 2u : 1u)) return reply(kParameter);
    const PlistView name(*key);
    const auto nameString = name.string(name.top);
    if (!nameString) return reply(kParameter);
    const auto *item = property(*nameString);
    if (!item) return reply(kUnsupported);
    if (type == cc("eset")) {
      const auto data = message.get(cc(",val"), cc("=pls"));
      if (!data) return reply(kParameter);
      const PlistView value(*data);
      if (const auto status = stage(item, value, value.top)) return reply(status);
    } else {
      result = item->value(plist, settings);
      resultKey = cc(",val");
    }
  } else if (type == cc("emul")) {
    const auto data = message.get(cc(",pro"), cc("=pls"));
    if (!data || message.fields != 1) return reply(kParameter);
    const PlistView values(*data);
    const auto refs = values.references(values.top, true);
    if (!refs) return reply(kParameter);
    std::vector<std::string_view> seen;
    const size_t pairs = refs->size() / 2;
    for (size_t i = 0; i < pairs; ++i) {
      const auto name = values.string((*refs)[i]);
      if (!name || std::ranges::find(seen, *name) != seen.end()) return reply(kParameter);
      seen.push_back(*name);
      if (const auto status = stage(property(*name), values, (*refs)[pairs + i])) return reply(status);
    }
  } else {
    if (message.fields) return reply(kParameter);
    std::array<int, kProperties.size()> keys{}, values{};
    size_t count = 0;
    for (const auto &item : kProperties) {
      if (type == cc("esav") && !item.member) continue;
      keys[count] = plist.string(item.name);
      if (type == cc("esav")) {
        values[count++] = item.value(plist, settings);
        continue;
      }
      const int kind = plist.string(item.member ? "Number" : item.text ? "Enumeration" : "Boolean");
      const int access = plist.string(item.member ? "ReadWrite" : "ReadOnly");
      if (item.member) {
        values[count++] = stringDict(plist, {"PropertyType", "ReadWriteStatus", "SupportedValueMinimum", "SupportedValueMaximum"},
                                    {kind, access, plist.integer(item.minimum), plist.integer(item.maximum)});
      } else if (item.text) {
        const int allowed = plist.string(item.text);
        values[count++] = stringDict(plist, {"PropertyType", "ReadWriteStatus", "SupportedValueList"},
                                    {kind, access, plist.array(&allowed, 1)});
      } else {
        values[count++] = stringDict(plist, {"PropertyType", "ReadWriteStatus"}, {kind, access});
      }
    }
    result = plist.dict(keys.data(), values.data(), uint32_t(count));
    resultKey = type == cc("esav") ? cc(",pro") : cc(",sup");
  }

  assert(enc::admitted(staged));
  settings = staged;
  auto bytes = reply();
  if (resultKey) parameter(bytes, resultKey, cc("=pls"), plistBytes(plist, result));
  return bytes;
}

std::optional<Bytes> Encoder::dispatch(std::span<const uint8_t> bytes, std::span<Surface *const> surfaces) {
  Message message;
  if (!message.read(bytes) || message.uuid == Uuid{} || abandoned) return {};
  const auto type = message.h.type, flags = message.h.flags;
  const auto request = message.h.request;
  auto reply = [&](int32_t error = 0) { return statusReply(type, message.uuid, request, error); };

  if (type == cc("Eemt") && flags == FlagGuestReply) {
    const auto *error = message.getFixed<4>(cc(",err"), cc("=s32"));
    if (message.uuid != uuid || !surfaces.empty() || message.fields != 1 || !error ||
        !ack(sid, request)) return {};
    if (be32(error)) stop(Status::SessionError);
    return Bytes{};
  }
  if (type == cc("-enc")) {
    if (flags || message.uuid != uuid || message.fields || !surfaces.empty() || !finalize()) return {};
    return Bytes{};
  }
  if (flags != FlagRequest || !request) return {};
  if (request == flushRequest || request == invalidateRequest ||
      std::ranges::find(pending, request, &Frame::admissionRequest) != pending.end()) return {};
  if (type != cc("efrm") && !surfaces.empty()) return reply(kParameter);

  if (type == cc("encs") || type == cc("+enc")) {
    const auto *version = message.getFixed<4>(cc(",ver"), cc("=u32"));
    if (!version || be32(version) != kVersion) return reply(kParameter);
    Plist plist;
    if (type == cc("encs")) {
      if (message.fields != 1) return reply(kParameter);
      int entry = 0;
      if (core.published())
        entry = stringDict(plist, {"VTCodecType", "VTRating", "VTCodecName", "CMClassImplementationName",
                                   "CMClassImplementationID", "Hide"},
                           {plist.integer(kAvc), plist.integer(400), plist.string("H.264"),
                            plist.string("PianoVideo native AVC encoder"), plist.string(kHostID), plist.boolean(false)});
      auto inventory = messageBytes(type, FlagReply, message.uuid, request);
      word(inventory, cc(",ver"), cc("=u32"), kVersion);
      parameter(inventory, cc(",enc"), cc("=pls"), plistBytes(plist, plist.array(&entry, core.published() ? 1 : 0)));
      return inventory;
    }

    if (!core.published()) return reply(kUnsupported);
    const auto *codec = message.getFixed<4>(cc(",cod"), cc("=s32"));
    unsigned count = 2;
    if (message.has(cc(",cid"))) {
      ++count;
      const auto data = message.get(cc(",cid"), cc("=pls"));
      if (!data) return reply(kParameter);
      const PlistView hostID(*data);
      if (hostID.string(hostID.top) != kHostID) return reply(kParameter);
    }
    if (message.has(cc(",gin"))) {
      ++count;
      const auto data = message.get(cc(",gin"), cc("=pls"));
      if (!data) return reply(kParameter);
      const PlistView info(*data);
      const auto refs = info.references(info.top, true);
      if (!refs) return reply(kParameter);
      for (size_t i = 0; i < refs->size() / 2; ++i)
        if (!info.string((*refs)[i])) return reply(kParameter);
    }
    if (!codec || be32(codec) != kAvc || message.fields != count) return reply(kParameter);
    if (!create(be32(codec), be32(version))) return reply(kInvalidSession);
    uuid = message.uuid;
    auto created = reply();
    word(created, cc(",ver"), cc("=u32"), kVersion);
    const int info = stringDict(plist, {"VTHostBuildVersion"}, {plist.string("PianoVideo E2 host model")});
    parameter(created, cc(",hin"), cc("=pls"), plistBytes(plist, info));
    return created;
  }

  if (message.uuid != uuid || (phase != Phase::Created && phase != Phase::Configured && phase != Phase::Running))
    return reply(kInvalidSession);
  switch (type) {
    case cc("esta"): {
      const auto *dimensions = message.getFixed<8>(cc(",vdi"), cc("=wxh"));
      if (phase != Phase::Created) return reply(kInvalidSession);
      return reply(dimensions && message.fields == 1 && configure(be32(dimensions), be32(dimensions + 4)) ? 0 : kParameter);
    }
    case cc("epfr"):
      if (message.fields) return reply(kParameter);
      if (phase == Phase::Created) return reply(kInvalidSession);
      return reply(phase == Phase::Running || prepare() ? 0 : kBusy);
    case cc("ecop"): case cc("eset"): case cc("emul"): case cc("esup"): case cc("esav"):
      return propertyRequest(message);
    case cc("efrm"): {
      const auto *token = message.getFixed<8>(cc(",frm"), cc("=s64"));
      const auto *pixel = message.getFixed<16>(cc(",uui"), cc("=uui"));
      const auto pts = message.time(cc(",pts")), duration = message.time(cc(",dur"));
      if (!token || !pixel || !pts || !duration || surfaces.size() != 1 || !surfaces[0]) return reply(kParameter);
      if (message.has(cc(",fpr"))) {
        const auto data = message.get(cc(",fpr"), cc("=pls"));
        if (!data || message.fields != 5) return reply(kParameter);
        const PlistView properties(*data);
        const auto refs = properties.references(properties.top, true);
        if (!refs) return reply(kParameter);
        if (!refs->empty()) return reply(kUnsupported);
      } else if (message.fields != 4) {
        return reply(kParameter);
      }
      Uuid pixelID;
      std::copy_n(pixel, pixelID.size(), pixelID.begin());
      if (const auto error = admit(int64_t(be64(token)), pixelID, *surfaces[0], *pts, *duration, request))
        return reply(error);
      return Bytes{}; // The accepted efrm can reply after an asynchronous Eemt.
    }
    case cc("ecfr"): {
      const auto cutoff = message.time(cc(",pts"));
      if (!cutoff || message.fields != 1 || (!cutoff->numeric() && !cutoff->nonnumeric())) return reply(kParameter);
      return flush(*cutoff, request) ? Bytes{} : reply(kBusy);
    }
    case cc("einv"):
      if (message.fields) return reply(kParameter);
      assert(stop(Status::Cancelled));
      invalidateRequest = request;
      invalidateDeadline = now + kDefaultReplyMs;
      return Bytes{};
    default:
      return reply(kUnsupported);
  }
}

Bytes controlReply(Encoder &encoder, uint32_t type) {
  assert(type == cc("ecfr") || type == cc("einv"));
  const bool flush = type == cc("ecfr");
  auto &request = flush ? encoder.flushRequest : encoder.invalidateRequest;
  const auto status = flush ? encoder.flushReply : encoder.invalidateReply;
  const auto deadline = flush ? encoder.flushDeadline : encoder.invalidateDeadline;
  if (!request || !status || encoder.abandoned || encoder.now >= deadline) return {};
  return statusReply(type, encoder.uuid, std::exchange(request, 0), wireStatus(*status));
}

Uuid pixelUuid(unsigned i) {
  Uuid uuid{};
  uuid[15] = uint8_t(i + 1);
  return uuid;
}

Time presentation(unsigned frame) { return {270000 + 3003 * int64_t(frame), 90000, 1}; }
constexpr Time kDuration{1001, 30000, 1};
constexpr std::array<int64_t, 5> kTokens{INT64_MIN, 71, -42, 0, INT64_MAX};

// High-profile 720p SPS/PPS from a generated black frame, followed by a
// synthetic slice payload. The model tests framing, not slice decoding.
const Bytes kIdr{0, 0, 0, 1, 0x67, 0x64, 0, 0x32, 0xac, 0xd9, 0x40, 0x50, 5, 0xbb, 1, 0x10, 0, 0, 3, 0, 0x10,
                 0, 0, 3, 3, 0xc0, 0xf1, 0x83, 0x19, 0x60, 0, 0, 1, 0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0,
                 0, 0, 0, 1, 0x65, 0x88, 0x80};
const Bytes kPFrame{0, 0, 1, 0x61, 0x9a, 0x80};

Surface makeSurface(const enc::Geometry &g) {
  Surface surface;
  surface.width = g.width;
  surface.height = g.height;
  surface.planes = {{19, g.width + 16}, {19 + size_t(g.width + 16) * g.height + 23, g.width + 48}};
  surface.bytes.resize(surface.planes[1].offset + surface.planes[1].stride * (g.height / 2), 0xee);
  for (unsigned i = 0; i < 2; ++i) {
    const auto [offset, stride] = surface.planes[i];
    for (unsigned row = 0; row < (i ? g.height / 2 : g.height); ++row)
      for (unsigned col = 0; col < g.width; ++col)
        surface.bytes[offset + row * stride + col] = uint8_t(17 * i + row + 3 * col);
  }
  return surface;
}

void open720p(Encoder &e) {
  assert(e.create(kAvc, 6));
  assert(e.configure(1280, 720));
  assert(e.prepare());
}

void closeFirmware(Encoder &e) {
  assert(!e.closeAck() && !e.stopAck(enc::PortRaw));
  assert(e.stopAck(enc::PortBitstream) && !e.stopAck(enc::PortBitstream));
  assert(e.core.layout.find(enc::BufArp, 0)->queued);
  assert(!e.closeAck() && e.stopAck(enc::PortRaw));
  assert(e.core.layout.find(enc::BufArp, 0)->queued && !e.core.arena.empty());
  assert(e.closeAck() && !e.closeAck());
  assert(!e.core.layout.used && e.core.arena.empty());
}

void allocationCases() {
  struct Expected {
    uint32_t width, height, codedHeight, raw, bitstream, guarded;
    std::array<uint32_t, 7> internals; // ARP, VPSS, BIN, COMV, NON_COMV, LINE, DPB
  };
  constexpr Expected cases[] = {
      {640, 480, 480, 462848, 921600, 32980992, {204800, 0, 23787008, 147456, 313856, 700928, 1921024}},
      {1280, 720, 720, 1413120, 708608, 27557888, {204800, 1449984, 9563648, 436224, 392448, 834048, 5804032}},
      {1920, 1080, 1088, 3133440, 1568768, 56180736, {204800, 0, 21661184, 983040, 542720, 984576, 12636160}},
  };
  Resident core(kOptIn);
  Encoder invalid(core);
  assert(!invalid.create(kHevc, 6) && !invalid.create(cc("vp09"), 6) && !invalid.create(kAvc, 5));
  assert(!invalid.configure(640, 480) && !invalid.prepare());
  assert(invalid.create(kAvc, 6));
  for (const auto &[w, h] : {std::pair{320u, 240u}, {0u, 480u}, {641u, 480u}, {1920u, 1088u}, {3840u, 2160u}, {UINT32_MAX, 480u}})
    assert(!invalid.configure(w, h));
  assert(!invalid.prepare() && core.gNativeState.phase == stream::Owner::Idle && core.layout.used == 0);
  assert(core.decode(kAvc));

  constexpr uint32_t types[]{enc::BufArp, enc::BufVpss, enc::BufBin, enc::BufComv, enc::BufNonComv, enc::BufLine, enc::BufDpb};
  constexpr uint32_t ports[]{0, 2, 1, 1, 1, 1, 1};
  for (const auto &c : cases) {
    for (const auto &[bitrate, fps] : {std::pair{100000, 30}, {40000000, 60}}) {
      Encoder e(core);
      e.settings.bitrate = bitrate;
      e.settings.fps = fps;
      assert(e.create(kAvc, 6) && e.configure(c.width, c.height) && e.prepare());
      assert(!e.prepare() && !e.configure(c.width, c.height));
      assert(e.geometry.codedHeight == c.codedHeight && e.geometry.codedCrop() == c.codedHeight - c.height);
      auto &layout = core.layout;
      assert(layout.used == (c.internals[1] ? 15u : 14u) && layout.bytes == c.guarded && layout.arenaBytes() == kArenaBytes);
      for (unsigned slot = 0; slot < 4; ++slot) {
        const auto *raw = layout.find(enc::BufRaw, slot), *bits = layout.find(enc::BufBitstream, slot);
        assert(raw && raw->port == 2 && raw->capacity == c.raw && !raw->queued);
        assert(bits && bits->port == 1 && bits->capacity == c.bitstream && bits->queued);
      }
      assert(!layout.find(enc::BufRaw, 4) && !layout.find(enc::BufBitstream, 4));
      for (unsigned i = 0; i < c.internals.size(); ++i) {
        const auto *buffer = layout.find(types[i], 0);
        if (c.internals[i]) assert(buffer && buffer->port == ports[i] && buffer->capacity == c.internals[i] && buffer->queued);
        else assert(!buffer);
      }
      uint32_t end = 0;
      for (const auto &buffer : std::span(layout.buf, layout.used)) {
        assert(buffer.off == end && !(buffer.off % 16384) && buffer.size == buffer.capacity);
        const auto guard = buffer.off + enc::align(buffer.capacity, 16384);
        assert(layout.mapped(buffer.off / 4096) && layout.mapped((buffer.off + buffer.capacity - 1) / 4096));
        end = guard + 16384;
        for (uint32_t offset = guard; offset < end; offset += 4096) assert(!layout.mapped(offset / 4096));
      }
      assert(end == c.guarded);
      assert(!core.decode(kAvc) && !core.decode(kHevc));
      assert(e.stop(Status::Cancelled));
      closeFirmware(e);
      e.workerStep();
      assert(e.invalidateReply == Status::Ok && e.finalize());
    }
  }
  assert(core.decode(kHevc) && core.decode(kAvc));
}

Atom child(const Atom &parent, uint32_t type) {
  Atom result;
  assert(vtcontract::unique(parent.body, parent.size, type, result));
  return result;
}

Atom root(std::span<const uint8_t> bytes, uint32_t type) {
  assert(!bytes.empty());
  const auto *at = bytes.data(), *end = at + bytes.size();
  Atom result;
  assert(next(at, end, result) && at == end && result.type == type);
  return result;
}

void checkSample(const SampleBuffer &s, Time pts, Time duration, bool sync) {
  assert(s.sync == sync && s.pts == pts && s.duration == duration);
  assert(s.avcc == (Bytes{1, 0x64, 0, 0x32, 0xff, 0xe1, 0, 26, 0x67, 0x64, 0, 0x32, 0xac, 0xd9, 0x40, 0x50, 5, 0xbb, 1,
                          0x10, 0, 0, 3, 0, 0x10, 0, 0, 3, 3, 0xc0, 0xf1, 0x83, 0x19, 0x60, 1, 0, 6, 0x68, 0xeb, 0xe3, 0xcb,
                          0x22, 0xc0}));
  assert(s.data == (sync ? Bytes{0, 0, 0, 3, 0x65, 0x88, 0x80} : Bytes{0, 0, 0, 3, 0x61, 0x9a, 0x80}));

  const auto wire = s.serialize(1280, 720, true);
  const auto sbuf = root(wire, cc("sbuf"));
  const auto timing = child(sbuf, cc("stia"));
  assert(timing.size == 72);
  const std::array times{duration, pts, pts};
  for (unsigned i = 0; i < times.size(); ++i) {
    const auto *time = timing.body + i * 24;
    assert(little(time, 8) == uint64_t(times[i].value) && little(time + 8, 4) == uint32_t(times[i].scale) &&
           little(time + 12, 4) == times[i].flags && little(time + 16, 8) == uint64_t(times[i].epoch));
  }
  const auto count = child(sbuf, cc("nsmp")), sizes = child(sbuf, cc("ssiz")), data = child(sbuf, cc("sdat"));
  assert(count.size == 4 && little(count.body, 4) == 1);
  assert(sizes.size == 4 && little(sizes.body, 4) == s.data.size());
  assert(std::ranges::equal(s.data, std::span(data.body, data.size)));

  const auto format = child(sbuf, cc("fdsc"));
  const auto media = child(format, cc("mdia")), dims = child(format, cc("vdim")), codec = child(format, cc("codc"));
  assert(media.size == 4 && little(media.body, 4) == cc("vide"));
  assert(dims.size == 8 && little(dims.body, 4) == 1280 && little(dims.body + 4, 4) == 720);
  assert(codec.size == 4 && little(codec.body, 4) == kAvc);
  const auto extensions = child(child(format, cc("extn")), cc("dict"));
  Atom description, avcc;
  // Require indexed keys in the writer. Then check its output with the existing reader.
  assert(vtcontract::dictionaryEntry(extensions.body, extensions.size, 49, "", description) && description.type == cc("dict"));
  assert(vtcontract::dictionaryEntry(description.body, description.size, 105, "", avcc) && avcc.type == cc("datv"));
  const uint8_t *config = nullptr;
  uint32_t length = 0;
  assert(vtcontract::plistData(avcc.body, avcc.size, config, length));
  assert(std::ranges::equal(s.avcc, std::span(config, length)) && (config[4] & 3) == 3);

  const auto attachments = child(child(sbuf, cc("sary")), cc("aray"));
  const auto dict = root(std::span(attachments.body, attachments.size), cc("dict"));
  Atom depends, notSync;
  assert(vtcontract::dictionaryEntry(dict.body, dict.size, UINT16_MAX, "DependsOnOthers", depends));
  assert(depends.type == cc("bulv"));
  const PlistView dependency(std::span(depends.body, depends.size));
  assert(dependency.boolean(dependency.top) == !sync);
  assert(vtcontract::dictionaryEntry(dict.body, dict.size, UINT16_MAX, "NotSync", notSync) == !sync);
  if (!sync) {
    assert(notSync.type == cc("bulv"));
    const PlistView value(std::span(notSync.body, notSync.size));
    assert(value.boolean(value.top) == true);
  }
}

bool ackOutput(Encoder &e, uint32_t sid, uint64_t request) {
  while (!e.replies.messages.empty()) e.receiveOutput();
  return e.ack(sid, request);
}

void frameAndFlushCase() {
  Resident core(kOptIn);
  Encoder e(core);
  open720p(e);
  auto input = makeSurface(e.geometry);

  auto rejected = [&](auto change) {
    auto bad = input;
    change(bad);
    assert(!e.admit(8, pixelUuid(8), bad, presentation(0), kDuration) && !bad.pins);
  };
  rejected([](Surface &s) { s.task = 8; });
  rejected([](Surface &s) { s.format = cc("BGRA"); });
  rejected([](Surface &s) { s.format = cc("420f"); });
  rejected([](Surface &s) { ++s.width; });
  rejected([](Surface &s) { s.planes.pop_back(); });
  rejected([](Surface &s) { s.planes[0].stride = s.width - 1; });
  rejected([](Surface &s) { s.planes[1].offset = SIZE_MAX; });
  rejected([](Surface &s) { s.planes[1].stride = SIZE_MAX; });
  rejected([](Surface &s) { s.planes[1].offset = s.planes[0].offset; });
  rejected([](Surface &s) { s.bytes.pop_back(); });
  rejected([](Surface &s) { s.readLocked = true; });
  for (const Time bad : {Time{1, 0, 1}, {1, 1, Time::valid | Time::positiveInfinity | Time::negativeInfinity}, {1, -1, 1}})
    assert(!e.admit(8, pixelUuid(8), input, bad, kDuration) && !e.flush(bad) && !input.pins);
  assert(!e.admit(8, pixelUuid(8), input, presentation(0), Time{-1, 1, 1}));
  const std::array<uint64_t, 5> correlation{1, 2, 3, 4, 5};
  const std::array times{Time{-3003, 90000, 3, -5}, presentation(1), Time{INT64_MAX, 1, 1, 1},
                         Time{1, INT32_MAX, 1, 1}, Time{2, INT32_MAX, 1, 1}};
  for (unsigned i = 0; i < times.size(); ++i)
    assert(e.admit(kTokens[i], pixelUuid(i), input, times[i], i == 1 ? Time{} : kDuration));
  assert(!e.admit(kTokens[0], pixelUuid(8), input, presentation(8), kDuration));
  assert(!e.admit(8, pixelUuid(0), input, presentation(8), kDuration));
  assert(e.completed.empty() && input.pins == 5 && e.submitRaw() == 4 && e.submitRaw() == 0);

  const auto *raw = core.arena.data() + core.layout.find(enc::BufRaw, 0)->off;
  for (unsigned i = 0; i < 2; ++i) {
    const auto &g = e.geometry;
    const auto [offset, stride] = input.planes[i];
    const auto *plane = raw + (i ? g.uvOffset : 0);
    for (unsigned row = 0; row < (i ? g.height / 2 : g.height); ++row)
      assert(std::equal(plane + row * g.stride, plane + row * g.stride + g.width, input.bytes.data() + offset + row * stride));
  }
  assert(!raw[720 * 1280] && !raw[e.geometry.uvOffset + 360 * 1280] && !input.readLocked);

  assert(e.flush(presentation(1)) && !e.flush());
  assert(!e.bitstreamDone(e.sid, 0, correlation[4], kIdr)); // admitted but not submitted
  assert(!e.bitstreamDone(e.sid, 0, 991, kIdr));
  assert(!e.bitstreamDone(e.sid, 4, correlation[0], kIdr));
  assert(!e.bitstreamDone(e.sid, 0, correlation[0], kPFrame)); // format is not established yet
  assert(!e.bitstreamDone(e.sid, 0, correlation[0], Bytes{0, 0, 1}));
  assert(e.bitstreamDone(e.sid, 0, correlation[0], kIdr));
  assert(!e.bitstreamDone(e.sid, 0, correlation[0], kIdr));
  e.workerStep();
  assert(e.completed.empty() && !e.flushReply && input.pins == 5); // FBD precedes RAW EBD

  assert(!e.rawDone(e.sid, 4, 0) && !e.rawDone(e.sid + 1, 2, 0));
  assert(e.rawDone(e.sid, 2, 0) && !e.rawDone(e.sid, 2, 0));
  assert(e.submitRaw() == 1); // Reuse slot 2 before the previous occupant's FBD.
  assert(e.rawDone(e.sid, 0, 0));
  e.workerStep();
  assert(e.completed.size() == 1 && e.completed[0].token == kTokens[0] && input.pins == 5);
  assert(!ackOutput(e, e.sid + 1, e.lastRequest) && !ackOutput(e, e.sid, e.lastRequest + 1));
  assert(ackOutput(e, e.sid, e.lastRequest) && !ackOutput(e, e.sid, e.lastRequest) && input.pins == 4);

  assert(e.bitstreamDone(e.sid, 2, correlation[2], kPFrame) && e.bitstreamDone(e.sid, 3, correlation[3], kPFrame));
  assert(e.rawDone(e.sid, 3, 0));
  e.workerStep();
  assert(e.completed.back().token == kTokens[2] && ackOutput(e, e.sid, e.lastRequest));
  e.workerStep();
  assert(e.completed.back().token == kTokens[3] && ackOutput(e, e.sid, e.lastRequest));
  assert(!e.flushReply && input.pins == 2);

  assert(e.rawDone(e.sid, 1, 0) && e.bitstreamDone(e.sid, 1, correlation[1], kPFrame));
  e.workerStep();
  assert(e.completed.back().token == kTokens[1] && !e.flushReply && input.pins == 2);
  assert(ackOutput(e, e.sid, e.lastRequest));
  e.workerStep();
  assert(e.flushReply == Status::Ok && input.pins == 1 && e.phase == Phase::Running);
  assert(e.flush());
  assert(e.bitstreamDone(e.sid, 0, correlation[4], kPFrame) && e.rawDone(e.sid, 2, 0));
  e.workerStep();
  assert(e.completed.back().token == kTokens[4] && ackOutput(e, e.sid, e.lastRequest));
  e.workerStep();
  assert(e.flushReply == Status::Ok && !input.pins && e.pending.empty() && e.completed.size() == 5);
  for (const auto &done : e.completed) {
    const auto index = unsigned(std::ranges::find(kTokens, done.token) - kTokens.begin());
    assert(index < times.size() && done.pixel == pixelUuid(index) && done.status == Status::Ok && done.delivered && done.sample);
    checkSample(*done.sample, times[index], index == 1 ? Time{} : kDuration, index == 0);
  }
  assert(e.stop(Status::Cancelled));
  closeFirmware(e);
  e.workerStep();
  assert(e.invalidateReply == Status::Ok && e.finalize() && core.decode(kAvc) && core.decode(kHevc));
}

void teardownCase(Status reason, bool clientDied) {
  Resident core(kOptIn);
  Encoder e(core);
  open720p(e);
  auto input = makeSurface(e.geometry);
  for (unsigned i = 0; i < kFrameCredits; ++i)
    assert(e.admit(i, pixelUuid(i), input, presentation(i), kDuration));
  assert(!e.admit(9, pixelUuid(9), input, presentation(9), kDuration) && input.pins == kFrameCredits);
  assert(e.submitRaw() == 4);
  assert(e.bitstreamDone(e.sid, 3, 1, kIdr) && e.rawDone(e.sid, 0, 0));
  e.workerStep();
  assert(e.completed.size() == 1 && e.completed[0].sample && e.awaiting && e.flush() && e.receiveOutput());
  // Stop with one unacknowledged success, active DMA, a copied sample awaiting
  // EBD, and software-queued frames. Preserve the already emitted success.
  assert(e.bitstreamDone(e.sid, 2, 2, kPFrame));
  assert(e.stop(reason, clientDied));
  const uint32_t oldSid = e.sid;
  assert(e.flushReply == reason && !e.invalidateReply && e.phase == Phase::Stopping && !e.stop(reason));
  assert(!e.admit(9, pixelUuid(9), input, presentation(9), kDuration) && e.submitRaw() == 0);
  assert(!e.rawDone(oldSid, 1, 0) && !e.bitstreamDone(oldSid, 0, 2, kPFrame));
  e.workerStep();
  assert(e.completed.size() == 1 && input.pins == kFrameCredits && !core.decode(kAvc));

  if (reason == Status::Watchdog) {
    assert(!e.stopAck(enc::PortBitstream) && !e.closeAck());
  } else {
    closeFirmware(e);
    if (!clientDied) e.workerStep();
    assert(e.completed.size() == 1 && !e.invalidateReply && !core.decode(kHevc));
  }
  assert(ackOutput(e, oldSid, e.lastRequest) == !clientDied);
  for (unsigned i = 1; i < kFrameCredits; ++i) {
    e.workerStep();
    assert(e.completed.size() == i + 1 && !e.invalidateReply);
    if (!clientDied) {
      const auto held = e.lastRequest;
      e.workerStep();
      assert(e.completed.size() == i + 1 && !e.invalidateReply && ackOutput(e, oldSid, held) && !ackOutput(e, oldSid, held));
    }
  }
  e.workerStep();
  assert(e.phase == Phase::Joined && !input.pins && e.pending.empty() && !e.awaiting);
  assert(e.completed.size() == kFrameCredits && e.finalize());
  for (unsigned i = 1; i < kFrameCredits; ++i) {
    const auto &done = e.completed[i];
    assert(done.token == i && done.pixel == pixelUuid(i) && done.status == reason && !done.sample && done.delivered == !clientDied);
  }
  assert(!e.rawDone(oldSid, 1, 0) && !e.bitstreamDone(oldSid, 0, 2, kPFrame) && !ackOutput(e, oldSid, e.lastRequest));
  e.workerStep();
  assert(e.completed.size() == kFrameCredits);
  if (clientDied) assert(!e.invalidateReply);
  else assert(e.invalidateReply == (reason == Status::Cancelled ? Status::Ok : reason));

  if (reason == Status::Watchdog) {
    assert(core.gNativeState.phase == stream::Owner::Poisoned && core.layout.find(enc::BufArp, 0)->queued);
    assert(!core.arena.empty() && !core.decode(kAvc) && !core.decode(kHevc));
    core.resetAfterDmaStopped();
  }
  assert(!core.layout.used && core.arena.empty() && core.decode(kAvc) && core.decode(kHevc));

  Encoder next(core);
  open720p(next);
  assert(next.sid != oldSid && next.admit(1, pixelUuid(1), input, presentation(1), kDuration) && next.submitRaw() == 1);
  assert(!next.rawDone(oldSid, 0, 0) && !next.ack(oldSid, e.lastRequest));
  assert(!next.bitstreamDone(oldSid, 0, 2, kIdr) && input.pins == 1);
  assert(next.stop(Status::Cancelled, true));
  closeFirmware(next);
  next.workerStep();
  next.workerStep();
  assert(next.finalize() && !input.pins && next.completed.size() == 1 && !next.completed[0].delivered);
}
constexpr Uuid kSession{0x41};
constexpr Uuid kOtherSession{0x42};

Bytes request(uint32_t type, uint64_t id, const Uuid &uuid = kSession) {
  return messageBytes(type, FlagRequest, uuid, id);
}

Bytes createRequest(uint64_t id, const char *hostID = kHostID) {
  auto bytes = request(cc("+enc"), id);
  word(bytes, cc(",cod"), cc("=s32"), kAvc);
  word(bytes, cc(",ver"), cc("=u32"), kVersion);
  Plist guestInfo;
  const auto info = stringDict(guestInfo, {"VTGuestBuildVersion"}, {guestInfo.string("host test")});
  parameter(bytes, cc(",gin"), cc("=pls"), plistBytes(guestInfo, info));
  if (hostID) {
    Plist host;
    parameter(bytes, cc(",cid"), cc("=pls"), plistBytes(host, host.string(hostID)));
  }
  return bytes;
}

Bytes startRequest(uint64_t id, uint32_t width = 640, uint32_t height = 480) {
  auto bytes = request(cc("esta"), id);
  std::array<uint8_t, 8> dims;
  put32(dims.data(), width);
  put32(dims.data() + 4, height);
  parameter(bytes, cc(",vdi"), cc("=wxh"), dims);
  return bytes;
}

Bytes frameRequest(uint64_t id, int64_t token, Uuid pixel, Time pts, Time duration) {
  auto bytes = request(cc("efrm"), id);
  integer64(bytes, cc(",frm"), token);
  timeParameter(bytes, cc(",pts"), pts);
  timeParameter(bytes, cc(",dur"), duration);
  parameter(bytes, cc(",uui"), cc("=uui"), pixel);
  assert(bytes.size() == 184);
  return bytes;
}

Bytes flushRequest(uint64_t id, Time cutoff) {
  auto bytes = request(cc("ecfr"), id);
  timeParameter(bytes, cc(",pts"), cutoff);
  assert(bytes.size() == 88);
  return bytes;
}

Message checkReply(const Bytes &bytes, uint32_t type, uint64_t id, int32_t status, const Uuid &uuid = kSession) {
  Message reply;
  assert(reply.read(bytes) && reply.h.type == type && reply.h.flags == FlagReply && reply.h.request == id && reply.uuid == uuid);
  const auto *error = reply.getFixed<4>(cc(",err"), cc("=s32"));
  assert(error && int32_t(be32(error)) == status);
  return reply;
}

Bytes send(Encoder &encoder, const Bytes &bytes, std::span<Surface *const> surfaces = {}) {
  auto reply = encoder.dispatch(bytes, surfaces);
  assert(reply);
  return std::move(*reply);
}

void expectStatus(Encoder &encoder, const Bytes &bytes, int32_t status, std::span<Surface *const> surfaces = {}) {
  Message message;
  assert(message.read(bytes));
  checkReply(send(encoder, bytes, surfaces), message.h.type, message.h.request, status, message.uuid);
}

void createAndStart(Encoder &encoder, bool prepare = false, uint32_t width = 640, uint32_t height = 480) {
  expectStatus(encoder, createRequest(1), 0);
  expectStatus(encoder, startRequest(2, width, height), 0);
  if (prepare) expectStatus(encoder, request(cc("epfr"), 3), 0);
}

bool ackWire(Encoder &encoder, const Uuid &session, uint64_t requestID) {
  auto bytes = messageBytes(cc("Eemt"), FlagGuestReply, session, requestID);
  word(bytes, cc(",err"), cc("=s32"), 0);
  return encoder.dispatch(bytes).has_value();
}

Bytes inventoryRequest(uint64_t id) {
  auto bytes = request(cc("encs"), id, kOtherSession);
  word(bytes, cc(",ver"), cc("=u32"), kVersion);
  return bytes;
}

void checkInventory(Encoder &e, bool expected) {
  const auto inventory = send(e, inventoryRequest(90));
  Message reply;
  assert(reply.read(inventory) && reply.h.type == cc("encs") && reply.h.flags == FlagReply &&
         reply.h.request == 90 && reply.uuid == kOtherSession && reply.fields == 2);
  const auto *version = reply.getFixed<4>(cc(",ver"), cc("=u32"));
  const auto list = reply.get(cc(",enc"), cc("=pls"));
  assert(version && be32(version) == kVersion && list);
  const PlistView records(*list);
  const auto entries = records.references(records.top, false);
  assert(entries && entries->size() == size_t(expected));
  if (!expected) return;
  const auto record = entries->front();
  const auto fields = records.references(record, true);
  assert(fields && fields->size() == 12);
  assert(records.integer(records.key(record, "VTCodecType").value()) == kAvc);
  assert(records.integer(records.key(record, "VTRating").value()) == 400);
  assert(records.string(records.key(record, "VTCodecName").value()) == "H.264");
  assert(records.string(records.key(record, "CMClassImplementationName").value()) == "PianoVideo native AVC encoder");
  assert(records.string(records.key(record, "CMClassImplementationID").value()) == kHostID);
  assert(records.boolean(records.key(record, "Hide").value()) == false);
}

void publicationAndProperties() {
  for (const auto args : {"", "piano-video=6 piano-video-enc=0 piano-video-vt-enc=0",
                          "piano-video-enc=0\tpiano-video-vt-enc=1 ", "piano-video-vt-enc=1",
                          "piano-video-enc=1", "piano-video-enc=1 piano-video-vt-enc",
                          "piano-video-enc=1 piano-video-vt-enc=10", "piano-video-enc=1 xpiano-video-vt-enc=1",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-vt-enc=0",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-vt-enc=1",
                          "piano-video-enc=1 piano-video-enc=0 piano-video-vt-enc=1"}) {
    Resident core(args);
    Encoder e(core);
    checkInventory(e, false);
    expectStatus(e, createRequest(1), kUnsupported);
    assert(e.phase == Phase::New && core.gNativeState.phase == stream::Owner::Idle &&
           !core.gNativeState.serial && !core.layout.used && core.arena.empty());
  }
  assert(enc::bootEnabled("piano-video-enc=1") && !enc::bootEnabled(kVtOptIn.data()));
  Resident unavailable(kOptIn, false);
  Encoder unavailableEncoder(unavailable);
  checkInventory(unavailableEncoder, false);
  expectStatus(unavailableEncoder, createRequest(1), kUnsupported);

  Resident core(kOptIn);
  Encoder e(core);
  checkInventory(e, true);
  auto invalid = createRequest(1);
  invalid[15] = FlagHostRequest;
  assert(!e.dispatch(invalid));
  invalid[15] = FlagRequest;
  invalid[47] = 1;
  assert(!e.dispatch(invalid));
  invalid = createRequest(0);
  assert(!e.dispatch(invalid));
  invalid = createRequest(1);
  invalid.pop_back();
  assert(!e.dispatch(invalid));
  invalid = createRequest(1);
  word(invalid, cc(",cod"), cc("=s32"), kAvc);
  assert(!e.dispatch(invalid));
  invalid = createRequest(1);
  put32(invalid.data() + 60, cc("=u32")); // Codec requires signed32.
  expectStatus(e, invalid, kParameter);
  invalid = createRequest(1);
  put32(invalid.data() + 84, 5);
  expectStatus(e, invalid, kParameter);
  expectStatus(e, createRequest(1, "paravirtualized:com.unixnu.pianovideo.encoder"), kParameter);
  expectStatus(e, request(cc("epfr"), 2), kInvalidSession);

  const auto createdBytes = send(e, createRequest(3));
  const auto created = checkReply(createdBytes, cc("+enc"), 3, 0);
  const auto *version = created.getFixed<4>(cc(",ver"), cc("=u32"));
  const auto info = created.get(cc(",hin"), cc("=pls"));
  assert(version && be32(version) == kVersion && info);
  const PlistView hostInfo(*info);
  assert(hostInfo.string(hostInfo.key(hostInfo.top, "VTHostBuildVersion").value()) == "PianoVideo E2 host model");
  expectStatus(e, createRequest(4), kInvalidSession);
  expectStatus(e, request(cc("epfr"), 5), kInvalidSession);
  expectStatus(e, request(cc("esup"), 6, kOtherSession), kInvalidSession);

  auto copyOrSet = [](uint32_t type, uint64_t id, const char *name, std::span<const uint8_t> value = {}) {
    auto bytes = request(type, id);
    Plist key;
    parameter(bytes, cc(",key"), cc("=pls"), plistBytes(key, key.string(name)));
    if (type == cc("eset")) parameter(bytes, cc(",val"), cc("=pls"), value);
    return bytes;
  };
  auto multi = [](uint64_t id, const char *secondKey, int64_t fps) {
    auto bytes = request(cc("emul"), id);
    Plist plist;
    const auto root = stringDict(plist, {"AverageBitRate", secondKey}, {plist.integer(3000000), plist.integer(fps)});
    parameter(bytes, cc(",pro"), cc("=pls"), plistBytes(plist, root));
    return bytes;
  };

  Plist boolean, bitrate;
  const auto booleanValue = plistBytes(boolean, boolean.boolean(true));
  const auto bitrateValue = plistBytes(bitrate, bitrate.integer(4000000));
  expectStatus(e, copyOrSet(cc("eset"), 7, "AverageBitRate", booleanValue), kParameter);
  expectStatus(e, copyOrSet(cc("eset"), 8, "AverageBitRate", bitrateValue), 0);
  auto broken = bitrateValue;
  broken[broken.size() - 7] = 0xff; // Malformed offset-table location.
  expectStatus(e, copyOrSet(cc("eset"), 9, "AverageBitRate", broken), kParameter);
  expectStatus(e, multi(10, "ExpectedFrameRate", 61), kParameter);
  expectStatus(e, multi(11, "MultiPassStorage", 30), kUnsupported);
  expectStatus(e, multi(12, "AverageBitRate", 30), kParameter);
  expectStatus(e, multi(13, "AllowFrameReordering", 1), kReadOnly);
  assert(e.settings.bitrate == 4000000 && e.settings.fps == 30 && core.gNativeState.phase == stream::Owner::Idle);
  expectStatus(e, startRequest(14, UINT32_MAX), kParameter);
  expectStatus(e, startRequest(15), 0);
  expectStatus(e, multi(16, "ExpectedFrameRate", 60), 0);

  const auto ecop = send(e, copyOrSet(cc("ecop"), 17, "AllowFrameReordering"));
  const PlistView noReorder(checkReply(ecop, cc("ecop"), 17, 0).get(cc(",val"), cc("=pls")).value());
  assert(noReorder.boolean(noReorder.top) == false);
  const auto hardware = send(e, copyOrSet(cc("ecop"), 18, "UsingHardwareAcceleratedVideoEncoder"));
  const PlistView accelerated(checkReply(hardware, cc("ecop"), 18, 0).get(cc(",val"), cc("=pls")).value());
  assert(accelerated.boolean(accelerated.top) == true);
  const auto profile = send(e, copyOrSet(cc("ecop"), 19, "ProfileLevel"));
  const PlistView high(checkReply(profile, cc("ecop"), 19, 0).get(cc(",val"), cc("=pls")).value());
  assert(high.string(high.top) == "H264_High_5_0");
  const auto esup = send(e, request(cc("esup"), 20));
  const PlistView supported(checkReply(esup, cc("esup"), 20, 0).get(cc(",sup"), cc("=pls")).value());
  const auto rate = supported.key(supported.top, "ExpectedFrameRate").value();
  assert(supported.string(supported.key(rate, "PropertyType").value()) == "Number");
  assert(supported.string(supported.key(rate, "ReadWriteStatus").value()) == "ReadWrite");
  assert(supported.integer(supported.key(rate, "SupportedValueMinimum").value()) == 1);
  assert(supported.integer(supported.key(rate, "SupportedValueMaximum").value()) == 60);
  const auto reorder = supported.key(supported.top, "AllowFrameReordering").value();
  assert(supported.string(supported.key(reorder, "ReadWriteStatus").value()) == "ReadOnly");
  assert(!supported.key(supported.top, "MultiPassStorage") && !supported.key(supported.top, "RealTime"));

  const auto esav = send(e, request(cc("esav"), 21));
  const PlistView serial(checkReply(esav, cc("esav"), 21, 0).get(cc(",pro"), cc("=pls")).value());
  assert(serial.references(serial.top, true)->size() == 6);
  assert(serial.integer(serial.key(serial.top, "AverageBitRate").value()) == 3000000);
  assert(serial.integer(serial.key(serial.top, "ExpectedFrameRate").value()) == 60);
  assert(serial.integer(serial.key(serial.top, "MaxKeyFrameInterval").value()) == 9);

  expectStatus(e, request(cc("epfr"), 22), 0);
  const auto sid = e.sid;
  expectStatus(e, request(cc("epfr"), 23), 0);
  expectStatus(e, startRequest(24), kInvalidSession);
  expectStatus(e, copyOrSet(cc("eset"), 25, "AverageBitRate", bitrateValue), kReadOnly);
  expectStatus(e, request(cc("ebps"), 26), kUnsupported);
  assert(e.sid == sid && e.settings.bitrate == 3000000 && e.settings.fps == 60 && e.pending.empty());
  checkInventory(e, true);
  assert(send(e, request(cc("einv"), 27)).empty());
  closeFirmware(e);
  e.workerStep();
  checkReply(controlReply(e, cc("einv")), cc("einv"), 27, 0);
  assert(send(e, messageBytes(cc("-enc"), 0, kSession, 0)).empty() && e.phase == Phase::Finalized);
}

void sampleNalFiltersAndCrop() {
  auto withMetadata = Bytes{0, 0, 1, 9, 0xf0, 0, 0, 1, 6, 5, 0x80};
  withMetadata.insert(withMetadata.end(), kIdr.begin(), kIdr.end());
  const Bytes suffix{0, 0, 1, 0x65, 0x22, 0x80, 0, 0, 1, 12, 0xff, 0x80};
  withMetadata.insert(withMetadata.end(), suffix.begin(), suffix.end());
  const auto multi = makeSample(withMetadata, presentation(1), {}, {});
  assert(multi && multi->sync && multi->data == (Bytes{0, 0, 0, 3, 0x65, 0x88, 0x80, 0, 0, 0, 3, 0x65, 0x22, 0x80}));
  auto mixed = withMetadata;
  mixed.insert(mixed.end(), kPFrame.begin(), kPFrame.end());
  assert(!makeSample(mixed, presentation(1), {}, {}));
  auto changed = kIdr;
  changed[7] = 0x29; // Changed SPS level.
  assert(!makeSample(changed, presentation(1), {}, multi->avcc));
  assert(makeSample(kIdr, presentation(1), {}, multi->avcc));
  auto oversizedSps = kIdr;
  oversizedSps.insert(oversizedSps.begin() + 8, avc::MaxParameter, 0x55);
  assert(!makeSample(oversizedSps, presentation(1), {}, {}));
  assert(!makeSample(Bytes{0, 0, 1, 9, 0xf0}, presentation(1), {}, multi->avcc));

  // Parameter sets from the repo's generated high1080.mp4 fixture.
  const Bytes croppedIdr{0, 0, 1, 0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, 0x78, 0x02, 0x27, 0xe5, 0xc0,
                         0x5a, 0x80, 0x80, 0x80, 0xa0, 0, 0, 3, 0, 0x20, 0, 0, 7, 0x81, 0xe3, 6, 0x32, 0xc0,
                         0, 0, 1, 0x68, 0xeb, 0xe1, 0x32, 0xc8, 0xb0, 0, 0, 1, 0x65, 0x88, 0x80};
  auto cropped = makeSample(croppedIdr, presentation(1), kDuration, {});
  assert(cropped);
  codec::Config config;
  assert(codec::parseAvc(cropped->avcc.data(), uint32_t(cropped->avcc.size()), config));
  assert(config.s.width == 1920 && config.s.height == 1080 && config.s.codedHeight == 1088 && config.s.bottom == 8);
  const auto bytes = cropped->serialize(1920, 1080, true);
  assert(vtcontract::sampleFormat(child(root(bytes, cc("sbuf")), cc("fdsc")), config));
}

void joinAfterDisconnect(Encoder &e) {
  assert(e.abandoned);
  for (size_t i = 0; i <= kFrameCredits && e.phase == Phase::Stopping; ++i) e.workerStep();
  assert(e.phase == Phase::Joined || e.phase == Phase::Finalized);
}

void fragmentationAndCredit() {
  Resident core(kOptIn);
  Encoder e(core);
  open720p(e);
  e.uuid = kSession;
  auto input = makeSurface(e.geometry);
  for (unsigned i = 0; i < kFrameCredits; ++i) assert(e.admit(i, pixelUuid(i), input, presentation(i), kDuration));
  assert(e.submitRaw() == 4);
  auto idr = kIdr;
  idr.insert(idr.end(), 320 * 1024, 0xa5);
  assert(e.rawDone(e.sid, 0, 0) && e.bitstreamDone(e.sid, 0, 1, idr));
  e.workerStep();
  assert(e.replies.waiting && !e.finalEnqueued && e.completed.empty() && input.pins == kFrameCredits);
  assert(e.replies.messages.size() == ReplyQueue::capacity / (kMessageLimit + ReplyQueue::entryHeader));
  assert(!ackWire(e, kSession, e.lastRequest));

  FragmentReader parser;
  const auto first = e.replies.messages.front();
  const auto remainder = e.replies.messages.back();
  auto malformed = first;
  put32(malformed.data() + 12, FlagHostRequest | kContinuation);
  assert(!parser.receive(malformed, kSession));
  assert(!parser.receive(first, kOtherSession) && !parser.receive(remainder, kSession));
  assert(parser.receive(first, kSession) && parser.active == e.lastRequest && !parser.last);
  const auto consumed = parser.partial.size();
  assert(consumed == kMessageLimit - 160);
  malformed = remainder;
  put64(malformed.data() + 32, e.lastRequest + 1);
  assert(!parser.receive(malformed, kSession));
  put64(malformed.data() + 32, e.lastRequest);
  put32(malformed.data() + 12, FlagHostRequest);
  assert(!parser.receive(malformed, kSession)); // Premature final chunk.
  assert(!parser.receive(std::span(remainder).first(remainder.size() - 1), kSession));
  assert(!parser.receive(first, kSession) && parser.partial.size() == consumed);
  malformed = remainder;
  put32(malformed.data() + HeaderBytes + 12, cc("=dat"));
  assert(!parser.receive(malformed, kSession) && parser.partial.size() == consumed);
  assert(parser.receive(remainder, kSession) && parser.partial.size() == consumed + kMessageLimit - 64);

  // More HFI returns are handled while host output is backpressured.
  assert(e.rawDone(e.sid, 1, 0) && e.bitstreamDone(e.sid, 1, 2, kPFrame));
  assert(core.layout.find(enc::BufBitstream, 1)->queued && e.submitRaw() == 2);
  while (!e.replies.messages.empty()) assert(!e.receiveOutput());
  assert(!e.ack(e.sid, e.lastRequest) && !e.admit(20, pixelUuid(20), input, presentation(20), kDuration));
  const auto offset = e.emission.offset;
  e.workerStep();
  assert(e.replies.waiting && e.emission.offset == offset && e.replies.messages.empty());
  e.replies.selector4();
  e.workerStep();
  assert(e.finalEnqueued && e.replies.messages.size() > 1 && e.emission.offset == e.emission.sample.size());
  const auto last = e.replies.messages.back();
  Message header;
  assert(header.read(last) && header.h.flags == FlagHostRequest && header.fields == 1 && last.size() <= kMessageLimit);
  while (e.replies.messages.size() > 1) assert(!e.receiveOutput());
  assert(!ackWire(e, kOtherSession, e.lastRequest) && !ackWire(e, kSession, e.lastRequest));
  assert(e.receiveOutput() && !e.guest.active && e.guest.last == e.lastRequest && input.pins == kFrameCredits);
  assert(!e.guest.receive(last, kSession) && !e.guest.receive(first, kSession));
  const auto sample = root(e.guest.sample, cc("sbuf"));
  const auto data = child(sample, cc("sdat"));
  assert(be32(data.body) == data.size - 4 && data.body[4] == 0x65);
  assert(std::ranges::equal(std::span(idr).last(data.size - 4), std::span(data.body + 4, data.size - 4)));
  assert(ackWire(e, kSession, e.lastRequest) && !ackWire(e, kSession, e.lastRequest) && input.pins == kFrameCredits - 1);
  assert(e.admit(20, pixelUuid(20), input, presentation(20), kDuration) && input.pins == kFrameCredits);

  e.workerStep();
  const auto cachedFrame = e.replies.messages.front();
  assert(e.receiveOutput() && e.guest.frame.token == 1);
  const auto pFrame = root(e.guest.sample, cc("sbuf"));
  Atom format;
  assert(!find(pFrame.body, pFrame.size, cc("fdsc"), format) && !e.sentFormat.empty());
  assert(!e.guest.cachedFormat.empty());
  FragmentReader freshGuest;
  assert(!freshGuest.receive(cachedFrame, e.uuid) && !freshGuest.last);
  assert(ackWire(e, kSession, e.lastRequest));
  assert(e.stop(Status::Cancelled, true));
  closeFirmware(e);
  joinAfterDisconnect(e);
  assert(!input.pins && e.sentFormat.empty() && e.format.empty());

  Encoder next(core);
  open720p(next);
  next.uuid = kOtherSession;
  assert(!next.guest.receive(first, next.uuid));
  assert(next.admit(0, pixelUuid(0), input, presentation(0), kDuration) && next.submitRaw() == 1);
  assert(!next.bitstreamDone(next.sid, 0, 1, kPFrame)); // New session needs parameter sets.
  assert(next.rawDone(next.sid, 0, 0) && next.bitstreamDone(next.sid, 0, 1, kIdr));
  next.workerStep();
  assert(next.receiveOutput() && !next.guest.cachedFormat.empty());
  assert(child(root(next.guest.sample, cc("sbuf")), cc("fdsc")).size);
  assert(ackWire(next, kOtherSession, next.lastRequest) && !input.pins);
  assert(next.stop(Status::Cancelled));
  closeFirmware(next);
  next.workerStep();
}

void frameRaceAndWireFlush() {
  Resident core(kOptIn);
  Encoder e(core);
  createAndStart(e, false, 1280, 720);
  // efrm must validate before implicit prepare and return both err and inf on rejection.
  auto input = makeSurface(e.geometry);
  Surface *surfaces[]{&input};
  const Time pts{-6006, 180000, 3, -5};
  const auto a = frameRequest(3, INT64_MIN, pixelUuid(0), pts, {});
  const auto rejected = send(e, a);
  const auto reply = checkReply(rejected, cc("efrm"), 3, kParameter);
  const auto *info = reply.getFixed<4>(cc(",inf"), cc("=u32"));
  assert(rejected.size() == 88 && info && !be32(info));
  // This error reply is the guest's local completion path.
  e.workerStep();
  assert(e.completed.empty() && e.replies.messages.empty() && !input.pins && !e.sid &&
         e.phase == Phase::Configured && core.gNativeState.phase == stream::Owner::Idle);
  auto unsupported = frameRequest(4, 0, pixelUuid(1), pts, {});
  Plist plist;
  const auto properties = stringDict(plist, {"ForceKeyFrame"}, {plist.boolean(true)});
  parameter(unsupported, cc(",fpr"), cc("=pls"), plistBytes(plist, properties));
  expectStatus(e, unsupported, kUnsupported, surfaces);
  assert(e.pending.empty());

  assert(send(e, frameRequest(5, INT64_MIN, pixelUuid(0), pts, {}), surfaces).empty());
  assert(e.phase == Phase::Running && e.pending.size() == 1 && input.pins == 1);
  assert(!e.dispatch(frameRequest(5, 1, pixelUuid(1), pts, {}), surfaces)); // In-flight request collision.
  assert(e.submitRaw() == 1 && e.bitstreamDone(e.sid, 0, 1, kIdr) && e.rawDone(e.sid, 0, 0));
  e.workerStep();
  e.advance(1099);
  assert(e.receiveOutput());
  assert(ackWire(e, kSession, e.lastRequest) && input.pins == 1);
  assert(!e.pending.front().PVEncodeFrameDidComplete && e.pending.front().PVFrameWasEmitted);
  assert(send(e, flushRequest(6, Time{-3003, 90000, 1, -5})).empty()); // Same time, different rational.
  e.workerStep();
  assert(controlReply(e, cc("ecfr")).empty());
  e.advance(8900);
  const auto admitted = e.admissionReply(5);
  const auto *async = checkReply(admitted, cc("efrm"), 5, 0).getFixed<4>(cc(",inf"), cc("=u32"));
  assert(async && be32(async) == kAsync && !input.pins && e.pending.empty() && e.admissionReply(5).empty());
  e.workerStep();
  checkReply(controlReply(e, cc("ecfr")), cc("ecfr"), 6, 0);
  assert(e.completed.size() == 1 && e.completed.front().token == INT64_MIN);

  // In the other ordering the successful efrm reply alone leaves the loan live.
  assert(send(e, frameRequest(7, 1, pixelUuid(1), Time{INT64_MAX, 2, 1, 8}, kDuration), surfaces).empty());
  checkReply(e.admissionReply(7), cc("efrm"), 7, 0);
  assert(e.pending.front().PVEncodeFrameDidComplete && !e.pending.front().PVFrameWasEmitted && input.pins == 1);
  assert(send(e, flushRequest(8, Time{INT64_MAX, 3, 1, 8})).empty());
  e.workerStep();
  checkReply(controlReply(e, cc("ecfr")), cc("ecfr"), 8, 0); // Greater frame PTS survives.
  assert(input.pins == 1 && !e.sentFormat.empty() && e.phase == Phase::Running);
  assert(send(e, flushRequest(9, Time{})).empty());
  e.workerStep();
  assert(controlReply(e, cc("ecfr")).empty());
  assert(e.submitRaw() == 1 && e.bitstreamDone(e.sid, 0, 2, kPFrame) && e.rawDone(e.sid, 0, 0));
  e.workerStep();
  assert(e.receiveOutput() && ackWire(e, kSession, e.lastRequest));
  e.workerStep();
  checkReply(controlReply(e, cc("ecfr")), cc("ecfr"), 9, 0);
  assert(!input.pins && e.pending.empty());

  assert(send(e, frameRequest(10, 2, pixelUuid(2), pts, kDuration), surfaces).empty());
  assert(send(e, frameRequest(11, 3, pixelUuid(3), pts, kDuration), surfaces).empty()); // Identical PTS is valid.
  checkReply(e.admissionReply(10), cc("efrm"), 10, 0);
  assert(e.submitRaw() == 2 && input.pins == 2);
  assert(send(e, request(cc("einv"), 12)).empty());
  assert(controlReply(e, cc("einv")).empty() && !e.rawDone(e.sid, 0, 0));
  closeFirmware(e);
  for (unsigned i = 0; i < 2; ++i) {
    e.workerStep();
    assert(controlReply(e, cc("einv")).empty() && e.receiveOutput() &&
           e.guest.frame.token == i + 2 && e.guest.frame.error == kMalfunction &&
           e.guest.frame.info == (kAsync | kDropped) && e.guest.sample.empty());
    assert(ackWire(e, kSession, e.lastRequest));
  }
  e.workerStep();
  assert(input.pins == 1 && controlReply(e, cc("einv")).empty());
  checkReply(e.admissionReply(11), cc("efrm"), 11, 0);
  e.workerStep();
  checkReply(controlReply(e, cc("einv")), cc("einv"), 12, 0);
  assert(!input.pins && e.completed.size() == 4 && e.phase == Phase::Joined);
}

void emptyFlushAndFinalRelease() {
  for (const bool prepare : {false, true}) {
    Resident core(kOptIn);
    Encoder e(core);
    expectStatus(e, createRequest(1, nullptr), 0);
    assert(send(e, flushRequest(2, {})).empty());
    e.workerStep();
    checkReply(controlReply(e, cc("ecfr")), cc("ecfr"), 2, 0);
    assert(!e.sid && core.gNativeState.phase == stream::Owner::Idle);
    expectStatus(e, startRequest(3), 0);
    if (prepare) expectStatus(e, request(cc("epfr"), 4), 0);
    const auto phase = e.phase;
    assert(send(e, flushRequest(5, Time{0, 0, Time::valid | Time::indefinite})).empty()); // Indefinite CMTime.
    e.workerStep();
    checkReply(controlReply(e, cc("ecfr")), cc("ecfr"), 5, 0);
    assert(e.phase == phase && e.pending.empty() && e.replies.messages.empty());

    auto input = makeSurface(e.geometry);
    if (prepare) {
      assert(e.admit(1, pixelUuid(0), input, presentation(0), {}) && e.submitRaw() == 1);
    }
    assert(!e.dispatch(request(cc("-enc"), 6)));
    assert(send(e, messageBytes(cc("-enc"), 0, kSession, 0)).empty());
    assert(e.phase == Phase::Stopping && !e.dispatch(request(cc("einv"), 7)));
    if (prepare) {
      e.workerStep();
      assert(input.pins == 1 && !core.arena.empty() && e.completed.empty());
      closeFirmware(e);
    }
    joinAfterDisconnect(e);
    assert(!input.pins && e.phase == Phase::Finalized && !e.invalidateReply && e.replies.messages.empty());
    assert(e.completed.size() == unsigned(prepare));
    if (prepare) assert(!e.completed.front().delivered);
    assert(core.decode(kAvc) && core.decode(kHevc));
  }
}

void replyDeadlines() {
  // Test windows at the last valid millisecond and exactly at expiration.
  for (const auto type : {cc("efrm"), cc("ecfr"), cc("einv"), cc("Eemt")}) {
    Resident core(kOptIn);
    Encoder e(core);
    createAndStart(e, true, 1280, 720);
    auto input = makeSurface(e.geometry);
    Surface *surfaces[]{&input};
    if (type == cc("efrm")) {
      assert(send(e, frameRequest(4, 0, pixelUuid(0), presentation(0), {}), surfaces).empty());
    } else {
      assert(e.admit(0, pixelUuid(0), input, presentation(0), {}));
    }
    assert(e.submitRaw() == 1);
    if (type == cc("ecfr")) assert(send(e, flushRequest(4, {})).empty());
    if (type == cc("einv")) assert(send(e, request(cc("einv"), 4)).empty());
    if (type == cc("Eemt")) {
      assert(e.bitstreamDone(e.sid, 0, 1, kIdr) && e.rawDone(e.sid, 0, 0));
      e.workerStep();
      assert(e.receiveOutput());
    }
    const unsigned budget = type == cc("einv") || type == cc("Eemt") ? 1100 : 10000;
    e.advance(budget - 1);
    e.workerStep();
    assert(!e.abandoned && input.pins == 1 && !core.arena.empty());
    e.advance(1);
    assert(e.abandoned && e.quarantined && e.admissionReply(4).empty());
    assert(controlReply(e, cc("ecfr")).empty() && controlReply(e, cc("einv")).empty());
    assert(!ackWire(e, kSession, e.lastRequest));
    joinAfterDisconnect(e);
    assert(e.phase == Phase::Joined && input.pins == 0 && e.completed.size() == 1);
    assert(e.completed.front().delivered == (type == cc("Eemt")));
    assert(core.gNativeState.phase == stream::Owner::Poisoned && !core.arena.empty());
    assert(!core.startPeer(kAvc) && !core.startPeer(kHevc) && !core.startPeer(cc("E1  ")));
    core.resetAfterDmaStopped();
    assert(core.decode(kAvc));
  }
}

void invalidateDuringEmission() {
  for (const bool acknowledge : {true, false}) {
    Resident core(kOptIn);
    Encoder e(core);
    createAndStart(e, true, 1280, 720);
    auto input = makeSurface(e.geometry);
    auto idr = kIdr;
    idr.insert(idr.end(), kMessageLimit, 0xa5);
    assert(e.admit(0, pixelUuid(0), input, presentation(0), {}));
    assert(e.submitRaw() == 1 && e.bitstreamDone(e.sid, 0, 1, idr) && e.rawDone(e.sid, 0, 0));
    e.workerStep();
    assert(e.replies.messages.size() == 2 && !e.receiveOutput() && e.guest.active && input.pins == 1);
    assert(send(e, request(cc("einv"), 4)).empty());
    closeFirmware(e);
    e.workerStep();
    assert(controlReply(e, cc("einv")).empty() && e.guest.active && input.pins == 1);
    e.advance(1099);
    if (acknowledge) {
      assert(e.receiveOutput() && ackWire(e, kSession, e.lastRequest));
      e.workerStep();
      checkReply(controlReply(e, cc("einv")), cc("einv"), 4, 0);
    } else {
      e.advance(1);
      joinAfterDisconnect(e);
      assert(controlReply(e, cc("einv")).empty() && !e.quarantined);
    }
    assert(!input.pins && e.completed.size() == 1 && e.completed.front().delivered == acknowledge);
    assert(core.decode(kAvc));
  }

  Resident core(kOptIn);
  Encoder e(core);
  createAndStart(e, true);
  e.disconnect();
  e.advance(1099);
  e.workerStep();
  assert(!e.quarantined && e.phase == Phase::Stopping && !core.arena.empty());
  e.advance(1);
  joinAfterDisconnect(e);
  assert(e.quarantined && core.gNativeState.phase == stream::Owner::Poisoned && !core.arena.empty());
  core.resetAfterDmaStopped();
}

void sharedOwner() {
  Resident core(kOptIn);
  Encoder e(core);
  createAndStart(e);
  auto input = makeSurface(e.geometry);
  Surface *surfaces[]{&input};
  for (const auto codec : {kAvc, kHevc, cc("E1  ")}) {
    const auto active = core.startPeer(codec);
    assert(active);
    const auto layoutSize = core.layout.used;
    const auto layoutBytes = core.layout.bytes;
    core.arena = {0x12, 0x34}; // Observable backing held by the active peer.
    checkInventory(e, true);
    expectStatus(e, request(cc("epfr"), 4), kBusy);
    expectStatus(e, frameRequest(5, 0, pixelUuid(0), presentation(0), {}), kBusy, surfaces);
    assert(e.pending.empty() && !input.pins && !e.sid && e.phase == Phase::Configured);
    assert(core.gNativeState.id == active && core.gNativeState.phase == stream::Owner::Running &&
           core.layout.used == layoutSize && core.layout.bytes == layoutBytes && core.arena == (Bytes{0x12, 0x34}));
    core.closePeer(active);
  }

  expectStatus(e, request(cc("epfr"), 6), 0);
  Encoder competing(core);
  createAndStart(competing);
  expectStatus(competing, request(cc("epfr"), 7), kBusy);
  assert(!core.startPeer(kAvc) && !core.startPeer(kHevc) && !core.startPeer(cc("E1  ")));
  assert(send(e, request(cc("einv"), 8)).empty());
  assert(e.stopAck(enc::PortBitstream) && e.stopAck(enc::PortRaw) && e.closeFailed() && !e.closeAck());
  e.workerStep();
  checkReply(controlReply(e, cc("einv")), cc("einv"), 8, kMalfunction);
  assert(core.gNativeState.phase == stream::Owner::Poisoned && core.layout.find(enc::BufArp, 0)->queued &&
         !core.arena.empty() && !core.decode(kAvc) && !core.decode(kHevc) && !core.startPeer(cc("E1  ")));
  expectStatus(competing, request(cc("epfr"), 9), kBusy);
  core.resetAfterDmaStopped();
  expectStatus(competing, request(cc("epfr"), 10), 0);
  assert(competing.sid != e.sid && competing.stop(Status::Cancelled));
  closeFirmware(competing);
  competing.workerStep();
  assert(core.decode(kAvc) && core.decode(kHevc));
}

} // namespace

int main() {
  assert(!enc::bootEnabled("") && !enc::bootEnabled("piano-video=6") && !enc::bootEnabled("piano-video=6 piano-video-enc=0"));
  publicationAndProperties();
  sampleNalFiltersAndCrop();
  fragmentationAndCredit();
  frameRaceAndWireFlush();
  emptyFlushAndFinalRelease();
  replyDeadlines();
  invalidateDuringEmission();
  sharedOwner();
  allocationCases();
  frameAndFlushCase();
  teardownCase(Status::Cancelled, false);
  teardownCase(Status::Cancelled, true);
  teardownCase(Status::SessionError, false);
  teardownCase(Status::Watchdog, false);
  std::puts("VT E2 host contract PASS (ASan/UBSan): G1 inventory/properties, G3 AVC samples, G4 fragments/credits, G5 lifecycle/deadlines, G6 shared owner");
}
