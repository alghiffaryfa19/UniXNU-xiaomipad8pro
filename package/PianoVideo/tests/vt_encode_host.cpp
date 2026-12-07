#include <functional>
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Drive the real VT dispatcher, IOSurface-copy adapter, worker and serializer.
#define PIANO_VIDEO_VT_ENCODER_HOST_TEST
#include "vt_cancel_kernel_shim.h"
#include "VTEncodeE2Wire.h"
#include "AvcEncodeFixture.h"
#include "HEVCFixture.h"
#include "../VideoOps.h"
#include <deque>

#define PIANO_VIDEO_VT_HOST_TEST
#include "../vt/PianoVideoVTHost.cpp"

// The 10-bit lane gate: the host tests run it closed (default 0).
extern "C" volatile uint32_t piano_video_enc_10bit;
volatile uint32_t piano_video_enc_10bit = 0;

namespace {
using namespace pianovideo;
using namespace vtwire;
using e2host::Bytes;
using e2host::Message;
using e2host::Time;
using e2host::Uuid;
using e2host::integer64;
using e2host::messageBytes;
using e2host::parameter;
using e2host::plistBytes;
using e2host::timeParameter;
using e2host::word;

constexpr Uuid SessionID{1}, PixelID{2}, WrongID{3};
constexpr Time Pts{-1001, 30000, 3, 2}, Duration{1001, 30000, 1, 0};
constexpr int64_t Token = INT64_MIN;
constexpr uint32_t SurfaceID = 19;
static int task;
const auto &geometry = enc::kAvc1080p;
const size_t YOffset = 32, YPitch = 2048, UVPitch = 2112, UVOffset = YOffset + YPitch * geometry.height + 16;
Bytes source(UVOffset + UVPitch * (geometry.height / 2), 0xca);
std::atomic<bool> foreign{false}, shortLayout{false}, changedLayout{false};
std::atomic<uint32_t> sourceFormat{cc("420v")};
std::atomic<unsigned> maps{0}, locks{0}, unlocks{0}, leases{0}, releases{0}, surfaceCloses{0};
bool sourceLocked = false;

class SurfaceClient : public IOUserClient {
  bool held = false, invalidated = false;
  void layout(IOExternalMethodArguments *a) {
    assert(a->structureOutputSize == 0xc68);
    auto *p = static_cast<uint8_t *>(a->structureOutput);
    memset(p, 0, a->structureOutputSize);
    auto put = [&](unsigned offset, uint64_t value, unsigned size = 8) { memcpy(p + offset, &value, size); };
    put(0, uintptr_t(source.data()));
    put(0x18, SurfaceID, 4);
    put(0x20, shortLayout ? source.size() - UVPitch : source.size());
    put(0x48, sourceFormat, 4);
    put(0x58, 2, 4);
    put(0x88, geometry.width);
    put(0x90, geometry.height);
    put(0xa0, YOffset);
    put(0xa8, YPitch);
    put(0x120, geometry.width / 2);
    put(0x128, geometry.height / 2);
    put(0x138, UVOffset - (sourceLocked && changedLayout ? 8 : 0));
    put(0x140, UVPitch);
  }
public:
  IOReturn callExternalMethod(uint32_t selector, IOExternalMethodArguments *a) override {
    if (selector == 2 || selector == 3) {
      using vtsurface::WriteRequest;
      assert(a->structureInputSize == sizeof(WriteRequest));
      const auto &request = *static_cast<const WriteRequest *>(a->structureInput);
      assert(held && request.id == SurfaceID && request.options == 1 && !request.reserved);
      if (selector == 2) {
        assert(!sourceLocked);
        sourceLocked = true;
        ++locks;
        layout(a);
      } else {
        assert(sourceLocked && a->structureOutputSize == 4);
        sourceLocked = false;
        ++unlocks;
      }
      return 0;
    }

    assert(a->scalarInputCount == 1);
    if (selector == 4) {
      if (foreign || a->scalarInput[0] != SurfaceID) return kIOReturnNotPermitted;
      assert(!held && !sourceLocked);
      held = true;
      invalidated = false;
      ++leases;
      layout(a);
    } else if (selector == 56) {
      assert(held && !sourceLocked);
      invalidated = true;
    } else {
      assert(selector == 1 && held && invalidated && !sourceLocked);
      held = false;
      ++releases;
    }
    return 0;
  }
  IOReturn clientClose() override {
    assert(!held && !sourceLocked);
    ++surfaceCloses;
    return 0;
  }
};

class SurfaceRoot : public IOService {
  IOReturn newUserClient(task_t owner, task_t caller, unsigned type, void *, IOUserClient **out) override {
    assert(owner == &task && caller == owner && type == 0);
    *out = new SurfaceClient;
    return 0;
  }
};

struct NativeScript {
  std::mutex lock;
  std::condition_variable cv;
  stream::Owner owner;
  const char *args = "";
  std::atomic<unsigned> reserves{0}, prepares{0}, submits{0}, polls{0}, drains{0}, resumes{0}, closes{0};
  std::atomic<bool> deferOutput{false}, malformed{false}, outputMain10{false};
  bool holdClose = false, closing = false, failClose = false;
  std::atomic<bool> ignoreKeyFrame{false}, oversizeOutput{false};
  uint32_t bitrate = 0, gop = 0;
  uint32_t encoderCodec = 0;
  unsigned outputCount = 0;
  bool paused = false;
  struct Submission { uint64_t timestamp; bool forceKeyFrame; };
  std::deque<Submission> inputs;

  void check(uint32_t sid) { assert(owner.owns(sid)); }
  void release(uint32_t sid, bool failed = false) {
    assert(!owner.closing(sid, false));
    owner.closed(failed, failed ? kErrHfi : 0);
  }
} iris;

Bytes accessUnit(bool first)
{
  Bytes output;
  auto nal = [&](auto &bytes) {
    output.insert(output.end(), {0, 0, 0, 1});
    output.insert(output.end(), std::begin(bytes), std::end(bytes));
  };
  if (first) {
    nal(encfixture::sps);
    nal(encfixture::pps);
    nal(encfixture::idr0);
    // Large synthetic NAL for fragmentation. This tests the wire and slice
    // header, without claiming the padded entropy decodes.
    output.resize(350000, 0x55);
  } else nal(encfixture::p0);
  return output;
}

const hevcfixture::Fixture hevcMain(8, false, 1920, 1088, 150, 8, 0);
Bytes hevcAccessUnit(bool first)
{
  const auto fixture = iris.outputMain10 ? hevcfixture::Fixture(10, false, 1920, 1088, 150, 8, 0) : hevcMain;
  Bytes output;
  const auto append = [&](const Bytes &nal) {
    output.insert(output.end(), {0, 0, 1});
    output.insert(output.end(), nal.begin(), nal.end());
  };
  if (first) {
    append(fixture.vps);
    append(fixture.sps);
    append(fixture.pps);
    append(fixture.slice(19, 2, 0, 0, 350000));
  } else append(fixture.slice(1, 1));
  return output;
}
} // namespace

extern "C" {
bool piano_video_native_ready(){return true;}
bool piano_video_native_wide_hevc(){return false;}
bool piano_video_native_wide_avc(){return false;}
unsigned piano_video_native_session_limit(){return 1;}
int piano_video_native_open(uint32_t *sid){
  std::lock_guard guard(iris.lock);
  return iris.owner.acquire(sid);
}
int piano_video_native_prepare(uint32_t,const codec::Config *,bool){std::abort();}
int piano_video_native_submit(uint32_t,const uint8_t *,uint32_t,uint64_t,const codec::Config *,pianovideo::timing::Submission){std::abort();}
int piano_video_native_poll(uint32_t,pianovideo::native::Frame *){std::abort();}
int piano_video_native_frame_release(uint32_t,pianovideo::native::Frame *){std::abort();}
bool piano_video_native_direct(uint32_t){return false;}
int piano_video_native_direct_plan(uint32_t,uint64_t,const uint64_t *,const uint64_t *,uint64_t *,uint64_t *){std::abort();}
int piano_video_native_output_arm(uint32_t,uint64_t,IOMemoryDescriptor *,uint32_t){std::abort();}
void piano_video_native_cancel(uint32_t){std::abort();}
int piano_video_native_close(uint32_t sid, bool *dmaStopped){
  std::lock_guard guard(iris.lock);
  iris.release(sid);
  if(dmaStopped)*dmaStopped=true;
  return 0;
}
// K11 #32: the host model has no live IRQ line, so the wait is exactly the old one-millisecond poll.
uint32_t piano_video_native_arm(void){return 0;}
bool piano_video_native_wait(uint32_t,uint32_t,bool){IOSleep(1);return false;}
void piano_video_native_wake(void){}

int piano_video_native_drain(uint32_t){std::abort();}
int piano_video_native_drain_status(uint32_t,uint64_t *){std::abort();}

bool piano_video_native_encoder_enabled(){return enc::vtBootEnabled(iris.args);}
bool piano_video_native_encoder_hevc_enabled(){return enc::hevcBootEnabled(iris.args);}
int piano_video_native_encoder_reserve(uint32_t codec, uint32_t *sid) {
  assert(piano_video_native_encoder_enabled());
  assert(codec == enc::CodecEncodeAvc || (codec == enc::CodecEncodeHevc && piano_video_native_encoder_hevc_enabled()));
  std::lock_guard guard(iris.lock);
  const int rc = iris.owner.phase == stream::Owner::Poisoned ? -45 : iris.owner.acquire(sid);
  if (!rc) {
    ++iris.reserves;
    iris.encoderCodec = codec;
  }
  return rc;
}
int piano_video_native_encoder_prepare(uint32_t sid,const enc::Settings *settings,uint32_t width,uint32_t height) {
  assert(width == geometry.width && height == geometry.height);
  std::lock_guard guard(iris.lock);
  assert(settings->codec == iris.encoderCodec);
  if (settings->codec == enc::CodecEncodeHevc) assert(enc::admitted(*settings));
  assert(iris.owner.start(sid) && iris.inputs.empty() && !iris.paused);
  iris.outputCount = 0;
  iris.bitrate = settings->bitrate;
  iris.gop = settings->gop;
  ++iris.prepares;
  return 0;
}
int piano_video_native_encoder_submit(uint32_t sid,const uint8_t *raw,uint32_t size,uint64_t timestamp,bool forceKeyFrame) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(!sourceLocked && !iris.paused && timestamp && size == geometry.rawBytes);
  for (unsigned row = 0; row < geometry.height; ++row)
    assert(!memcmp(raw + row * geometry.stride, source.data() + YOffset + row * YPitch, geometry.width));
  for (unsigned row = 0; row < geometry.height / 2; ++row)
    assert(!memcmp(raw + geometry.uvOffset + row * geometry.stride, source.data() + UVOffset + row * UVPitch, geometry.width));
  assert(raw[geometry.height * geometry.stride] == 0 && raw[size - 1] == 0);
  iris.inputs.push_back({timestamp, forceKeyFrame});
  ++iris.submits;
  return 0;
}
int piano_video_native_encoder_poll(uint32_t sid) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  ++iris.polls;
  return 0;
}
int piano_video_native_encoder_take(uint32_t sid,uint8_t *data,uint32_t cap,uint32_t *bytes,uint64_t *timestamp) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  if (iris.inputs.empty() || (iris.deferOutput && !iris.paused)) return 1;
  const auto input = iris.inputs.front();
  iris.inputs.pop_front();
  const bool sync = iris.outputCount++ == 0 || (input.forceKeyFrame && !iris.ignoreKeyFrame);
  auto nal = iris.encoderCodec == enc::CodecEncodeHevc ? hevcAccessUnit(sync) : accessUnit(sync);
  if (iris.malformed) nal.resize(5);
  assert(nal.size() <= cap);
  *timestamp = input.timestamp;
  *bytes = iris.oversizeOutput ? cap + 1 : uint32_t(nal.size());
  memcpy(data, nal.data(), nal.size());
  return 0;
}
int piano_video_native_encoder_drain(uint32_t sid) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(!iris.paused);
  iris.paused = true;
  ++iris.drains;
  return 0;
}
int piano_video_native_encoder_drain_status(uint32_t sid) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(iris.paused);
  return iris.inputs.empty();
}
int piano_video_native_encoder_resume(uint32_t sid) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(iris.paused && iris.inputs.empty());
  iris.paused = false;
  ++iris.resumes;
  return 0;
}
int piano_video_native_encoder_close(uint32_t sid) {
  std::unique_lock guard(iris.lock);
  iris.closing = true;
  iris.cv.notify_all();
  assert(iris.cv.wait_for(guard, std::chrono::seconds(3), []{return !iris.holdClose;}));
  iris.release(sid, iris.failClose);
  iris.closing = false;
  iris.paused = false;
  iris.inputs.clear();
  ++iris.closes;
  return iris.failClose ? kErrHfi : 0;
}
}

namespace {
struct Harness {
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Bytes> replies;
  size_t queued = 0, stallCount = 0;
  unsigned firstStallPoll = 0, lastStallPoll = 0;
  bool blockEmits = false;
  void *client = droidvm_vthost_client_open(this, enqueue, &task, 23, {});
  uint64_t rid = 1;

  ~Harness(){close();}
  void close() {
    if (client) droidvm_vthost_client_close(std::exchange(client, nullptr));
  }
  static bool enqueue(void *arg,const uint8_t *data,uint32_t bytes) {
    auto &h = *static_cast<Harness *>(arg);
    std::lock_guard guard(h.mutex);
    assert(bytes <= 0x4000);
    if (h.queued + bytes > 0x8000 || (h.blockEmits && be32(data + 8) == cc("Eemt"))) {
      h.lastStallPoll = iris.polls;
      if (!h.stallCount) h.firstStallPoll = h.lastStallPoll;
      ++h.stallCount;
      h.cv.notify_one();
      return false;
    }
    h.queued += bytes;
    h.replies.emplace_back(data, data + bytes);
    h.cv.notify_one();
    return true;
  }
  Bytes receive() {
    std::unique_lock guard(mutex);
    assert(cv.wait_for(guard, std::chrono::seconds(3), [&]{return !replies.empty();}));
    auto b = std::move(replies.front());
    replies.pop_front();
    queued -= b.size();
    return b;
  }
  void empty() {
    std::lock_guard guard(mutex);
    assert(replies.empty());
  }
  void stalled() {
    std::unique_lock guard(mutex);
    assert(cv.wait_for(guard, std::chrono::seconds(3), [&]{return stallCount >= 2;}));
    assert(lastStallPoll > firstStallPoll);
  }
  Bytes request(uint32_t op,const Uuid &uuid = SessionID) {
    return messageBytes(op, FlagRequest, uuid, rid++);
  }
  int sendWithSlots(const Bytes &b, const uint64_t *input, unsigned count) {
    uint64_t status = 0;
    if (!vtcontract::sendScalars(input, count, &status, 1) || input[0] != b.size() || b.size() < HeaderBytes)
      return kIOReturnNotPermitted;
    uint32_t ids[vtcontract::kMaxSidebandSurfaces];
    unsigned used = 0;
    const bool strict = vtencode::operation(be32(b.data() + 8)) && piano_video_native_encoder_enabled();
    if (!vtcontract::sidebandSurfaces(input + 1, count - 1, strict, ids, used)) return kIOReturnNotPermitted;
    return droidvm_vthost_message(client, b.data(), uint32_t(b.size()), ids, used);
  }
  int send(const Bytes &b, uint32_t surface = 0) {
    const uint64_t input[6] = {b.size(), surface, 0, 0, 0, 0};
    return sendWithSlots(b, input, 6);
  }
  void expect(uint32_t op, int status, uint64_t request = 0) {
    const auto b = receive();
    Message m;
    assert(m.read(b) && m.h.type == op && m.h.flags == FlagReply && (!request || request == m.h.request));
    const auto *error = m.getFixed<4>(cc(",err"), cc("=s32"));
    assert(error && int32_t(be32(error)) == status);
    if (op == cc("efrm") && piano_video_native_encoder_enabled()) {
      const auto *info = m.getFixed<4>(cc(",inf"), cc("=u32"));
      assert(info && be32(info) == (status ? 0u : 1u));
    }
  }
  void control(uint32_t op, int status) {
    auto b = request(op);
    assert(!send(b));
    expect(op, status, be64(b.data() + 32));
  }
  Bytes createRequest(uint32_t codec = cc("avc1"), const char *id = vtencode::HostID) {
    auto b = request(cc("+enc"));
    word(b,cc(",cod"),cc("=s32"),codec);
    word(b,cc(",ver"),cc("=u32"),6);
    Plist p;
    parameter(b, cc(",cid"), cc("=pls"), plistBytes(p, p.string(id)));
    return b;
  }
  void create(bool hevc = false) {
    auto b = hevc ? createRequest(cc("hvc1"), vtencode::HevcHostID) : createRequest();
    assert(!send(b));
    expect(cc("+enc"), 0);
    b = request(cc("esta"));
    Bytes dimensions(8);
    put32(dimensions.data(), geometry.width);
    put32(dimensions.data()+4, geometry.height);
    parameter(b, cc(",vdi"), cc("=wxh"), dimensions);
    assert(!send(b));
    auto attrs = receive();
    Message m;
    assert(m.read(attrs) && m.h.type == cc("Epba") && m.h.flags == 0 && m.uuid == SessionID);
    const auto pb = m.get(cc(",pba"), cc("=pls"));
    assert(pb);
    const e2host::PlistView p(*pb);
    assert(p.integer(p.key(p.top, "PixelFormatType").value()) == cc("420v"));
    assert(p.integer(p.key(p.top, "Width").value()) == 1920);
    assert(p.integer(p.key(p.top, "Height").value()) == 1080);
    expect(cc("esta"), 0);
  }
  Bytes frame(Time pts = Pts, const Uuid &uuid = SessionID, int64_t token = Token) {
    auto b = request(cc("efrm"), uuid);
    integer64(b, cc(",frm"), token);
    parameter(b, cc(",uui"), cc("=uui"), PixelID);
    timeParameter(b, cc(",pts"), pts);
    timeParameter(b, cc(",dur"), Duration);
    return b;
  }
  void flush(Time cutoff) {
    auto b = request(cc("ecfr"));
    timeParameter(b, cc(",pts"), cutoff);
    assert(!send(b));
  }
  void destroySession() { assert(!send(messageBytes(cc("-enc"), 0, SessionID, 0))); }
  void waitWorker() {
    auto *s = static_cast<Client *>(client)->encoderSession;
    if (!s) return;
    IOLockLock(s->lock);
    while (s->running) IOLockSleep(s->lock, s, THREAD_UNINT);
    IOLockUnlock(s->lock);
  }

  int ack(uint64_t id, const Uuid &uuid = SessionID) {
    auto b = messageBytes(cc("Eemt"), FlagGuestReply, uuid, id);
    word(b, cc(",err"), cc("=s32"), 0);
    return send(b);
  }
  std::pair<uint64_t,Bytes> emission(int error, bool fragmentExpected = false) {
    e2host::FragmentReader reader;
    uint64_t id = 0;
    unsigned fragments = 0;
    for (;;) {
      auto b = receive();
      Message msg;
      assert(msg.read(b) && msg.h.type == cc("Eemt") && msg.uuid == SessionID);
      if (!fragments) {
        id = msg.h.request;
        const auto *frameError = msg.getFixed<4>(cc(",err"), cc("=s32"));
        assert(frameError && int32_t(be32(frameError)) == error);
      }
      assert(id == msg.h.request && reader.receive(b, SessionID));
      ++fragments;
      if (msg.h.flags == FlagHostRequest) break;
      assert(msg.h.flags == 0x10);
      if (fragments == 1) assert(ack(id) == vtencode::Parameter);
    }
    assert((fragments > 1) == fragmentExpected);
    assert(reader.frame.token == Token && reader.frame.pixel == PixelID);
    return {id, std::move(reader.sample)};
  }
};

constexpr char Enabled[] = "piano-video-enc=1 piano-video-vt-enc=1";
constexpr char HevcEnabled[] = "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1";

Bytes inventory(Harness &h, unsigned count)
{
  auto b = h.request(cc("encs"));
  word(b, cc(",ver"), cc("=u32"), 6);
  assert(!h.send(b));
  const auto reply = h.receive();
  Message m;
  assert(m.read(reply) && m.h.type == cc("encs") && m.h.flags == FlagReply);
  const auto *version = m.getFixed<4>(cc(",ver"), cc("=u32"));
  assert(version && be32(version) == 6);
  const auto val = m.get(cc(",enc"), cc("=pls"));
  assert(val);
  e2host::PlistView p(*val);
  const auto list = p.references(p.top, false);
  assert(list && list->size() == count);
  if (count) {
    const auto entry = list->front();
    assert(p.integer(p.key(entry, "VTCodecType").value()) == cc("avc1"));
    assert(p.string(p.key(entry, "CMClassImplementationID").value()) == vtencode::HostID);
    // E2 row 4: the truthful profile array, so VideoToolbox filters before selection.
    const auto profiles = p.references(p.key(entry, "VTSupportedProfileArray").value(), false);
    assert(profiles && profiles->size() == vtencode::AvcProfileLevelCount);
    bool haveHigh = false, haveBaseline13 = false;
    for (const auto ref : *profiles) {
      const auto name = *p.string(ref);
      haveHigh |= name == "H264_High_AutoLevel";
      haveBaseline13 |= name == "H264_Baseline_1_3";
    }
    assert(haveHigh && haveBaseline13);
  }
  if (count == 2) {
    const auto entry = (*list)[1];
    assert(p.integer(p.key(entry, "VTCodecType").value()) == cc("hvc1"));
    assert(p.string(p.key(entry, "CMClassImplementationID").value()) == vtencode::HevcHostID);
    assert(p.string(p.key(entry, "VTCodecName").value()) == "HEVC Main (8-bit)");
    const auto profiles = p.references(p.key(entry, "VTSupportedProfileArray").value(), false);
    assert(profiles && profiles->size() == 2);
    assert(*p.string(profiles->front()) == "HEVC_Main_AutoLevel");
  }
  return reply;
}

Bytes decoders()
{
  Harness h;
  const auto b = h.request(cc("decs"));
  assert(!h.send(b));
  return h.receive();
}

void defaultOff()
{
  const auto before = decoders();
  for (const char *args : {"", "piano-video-enc=0 piano-video-vt-enc=1",
                           "piano-video-enc=1 piano-video-vt-enc=0", "piano-video-enc=1",
                           "piano-video-enc=1 piano-video-vt-enc=1 piano-video-vt-enc=1",
                           "piano-video-enc=1 piano-video-enc=0 piano-video-vt-enc=1",
                           "piano-video-enc=1 piano-video-enc-vt=1",
                           "piano-video-enc-hevc=1",
                           "piano-video-enc=0 piano-video-vt-enc=1 piano-video-enc-hevc=1",
                           "piano-video-enc=1 piano-video-vt-enc=0 piano-video-enc-hevc=1"}) {
    iris.args = args;
    Harness h;
    inventory(h, false);
    assert(!h.send(h.createRequest()));
    h.expect(cc("+enc"), vtencode::InvalidSession);
    assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HevcHostID)));
    h.expect(cc("+enc"), vtencode::InvalidSession);
    h.control(cc("epfr"), vtencode::InvalidSession);
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), vtencode::InvalidSession);
    h.empty();
    assert(!iris.reserves && !iris.prepares && !iris.polls && !maps && !locks && !leases);
    assert(decoders() == before);
  }
  iris.args = Enabled;
  assert(decoders() == before);
  Harness baseline;
  const auto avcInventory = inventory(baseline, 1);
  for (const char *args : {Enabled, "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=0",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=01",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1 piano-video-enc-hevc=0",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1 piano-video-enc-hevc=1"}) {
    iris.args = args;
    Harness h;
    assert(inventory(h, 1) == avcInventory);
    assert(decoders() == before);
    assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HevcHostID)));
    h.expect(cc("+enc"), vtencode::Unsupported);
    assert(!iris.reserves && !iris.prepares && !iris.polls);
  }
  iris.args = Enabled;
  Harness h;
  assert(!h.send(h.createRequest(cc("avc1"), "paravirtualized:com.unixnu.pianovideo.encoder.avc")));
  h.expect(cc("+enc"), vtencode::Unsupported);
}

Bytes setNumber(Harness &h, const char *name, int64_t number)
{
  auto b = h.request(cc("eset"));
  Plist key, value;
  parameter(b, cc(",key"), cc("=pls"), plistBytes(key, key.string(name)));
  parameter(b, cc(",val"), cc("=pls"), plistBytes(value, value.integer(number)));
  return b;
}

void appendKeyFrameOption(Bytes &b, bool force, bool wrongType = false)
{
  Plist p;
  const int key = p.string("ForceKeyFrame");
  const int value = wrongType ? p.integer(force) : p.boolean(force);
  parameter(b, cc(",fpr"), cc("=pls"), plistBytes(p, p.dict(&key, &value, 1)));
}

Atom child(Atom parent, uint32_t type)
{
  Atom result;
  assert(vtcontract::unique(parent.body, parent.size, type, result));
  return result;
}

void validateSample(const Bytes &bytes, Time pts, bool sync)
{
  Atom sample = child({0, bytes.data(), uint32_t(bytes.size())}, cc("sbuf"));
  const auto timing = child(sample, cc("stia"));
  assert(timing.size == 72);
  const Time times[] = {Duration, pts, pts};
  for (unsigned i = 0; i < 3; ++i) {
    const auto *p = timing.body + 24 * i;
    assert(e2host::little(p, 8) == uint64_t(times[i].value) && e2host::little(p + 8, 4) == unsigned(times[i].scale));
    assert(e2host::little(p + 12, 4) == times[i].flags && e2host::little(p + 16, 8) == unsigned(times[i].epoch));
  }
  const auto format = child(sample, cc("fdsc"));
  const auto dims = child(format, cc("vdim"));
  assert(dims.size == 8 && e2host::little(dims.body, 4) == 1920 && e2host::little(dims.body + 4, 4) == 1080);
  const auto codec = child(format, cc("codc"));
  assert(codec.size == 4 && e2host::little(codec.body, 4) == cc("avc1"));
  const auto ext = child(child(format, cc("extn")), cc("dict"));
  Atom desc, config;
  assert(vtcontract::dictionaryEntry(ext.body, ext.size, 49, "", desc) && desc.type == cc("dict"));
  assert(vtcontract::dictionaryEntry(desc.body, desc.size, 105, "", config) && config.type == cc("datv"));
  const uint8_t *avcC = nullptr;
  uint32_t n = 0;
  assert(vtcontract::plistData(config.body, config.size, avcC, n));
  assert(n == 15 + sizeof encfixture::sps + sizeof encfixture::pps && avcC[1] == 100 && avcC[3] == 50 && avcC[4] == 0xff);
  assert(be16(avcC + 6) == sizeof encfixture::sps && !memcmp(avcC + 8, encfixture::sps, sizeof encfixture::sps));
  const auto *pps = avcC + 8 + sizeof encfixture::sps;
  assert(pps[0] == 1 && be16(pps + 1) == sizeof encfixture::pps && !memcmp(pps + 3, encfixture::pps, sizeof encfixture::pps));
  const auto data = child(sample, cc("sdat"));
  assert(data.size >= 5 && be32(data.body) == data.size - 4 && (data.body[4] & 31) == (sync ? 5 : 1));
  const auto dict = child(child(child(sample, cc("sary")), cc("aray")), cc("dict"));
  Atom depends, notSync;
  assert(vtcontract::dictionaryEntry(dict.body, dict.size, UINT16_MAX, "DependsOnOthers", depends) && depends.type == cc("bulv"));
  e2host::PlistView p({depends.body, depends.size});
  assert(p.boolean(p.top) == !sync);
  assert(vtcontract::dictionaryEntry(dict.body, dict.size, UINT16_MAX, "NotSync", notSync) == !sync);
}

Bytes setValue(Harness &h, const char *name, const std::function<int(Plist &)> &make)
{
  auto b = h.request(cc("eset"));
  Plist key, value;
  parameter(b, cc(",key"), cc("=pls"), plistBytes(key, key.string(name)));
  parameter(b, cc(",val"), cc("=pls"), plistBytes(value, make(value)));
  return b;
}

std::optional<Bytes> copyValue(Harness &h, const char *name, int status = 0)
{
  auto b = h.request(cc("ecop"));
  Plist key;
  parameter(b, cc(",key"), cc("=pls"), plistBytes(key, key.string(name)));
  assert(!h.send(b));
  const auto reply = h.receive();
  Message m;
  assert(m.read(reply) && m.h.type == cc("ecop"));
  const auto *error = m.getFixed<4>(cc(",err"), cc("=s32"));
  assert(error && int32_t(be32(error)) == status);
  if (status) return {};
  const auto value = m.get(cc(",val"), cc("=pls"));
  assert(value);
  return Bytes(value->begin(), value->end());
}

uint64_t doubleBits(double v)
{
  uint64_t bits;
  memcpy(&bits, &v, sizeof bits);
  return bits;
}

// The property set AVAssetWriter / capture style clients apply after
// VTCompressionSessionCreate: each value the native session honours is
// accepted, the native settings are derived, and the rest is refused.
void appProperties()
{
  // Later checks count native closes along the shared sequence.
  const auto closes = iris.closes.load();
  Harness h;
  h.create();
  auto set = [&](const char *name, const std::function<int(Plist &)> &make, int status) {
    assert(!h.send(setValue(h, name, make)));
    h.expect(cc("eset"), status);
  };
  set("RealTime", [](Plist &p) { return p.boolean(true); }, 0);
  set("AllowFrameReordering", [](Plist &p) { return p.boolean(true); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_Main_AutoLevel"); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_Baseline_1_3"); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_ConstrainedHigh_AutoLevel"); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_High_AutoLevel"); }, 0);
  set("H264EntropyMode", [](Plist &p) { return p.string("CAVLC"); }, vtencode::Parameter);
  set("H264EntropyMode", [](Plist &p) { return p.string("CABAC"); }, 0);
  set("ColorPrimaries", [](Plist &p) { return p.string("ITU_R_2020"); }, vtencode::Parameter);
  assert(!copyValue(h, "ColorPrimaries", vtencode::Unsupported));
  for (const char *key : {"ColorPrimaries", "TransferFunction", "YCbCrMatrix"})
    set(key, [](Plist &p) { return p.string("ITU_R_709_2"); }, 0);
  set("FieldCount", [](Plist &p) { return p.integer(2); }, vtencode::Parameter);
  set("FieldCount", [](Plist &p) { return p.integer(1); }, 0);
  // Quality 0..1 rides HFI_RC_CQ with the quality mode property (0.75 -> 75).
  set("Quality", [](Plist &p) { return p.real(doubleBits(0.75)); }, 0);
  set("UsingHardwareAcceleratedVideoEncoder", [](Plist &p) { return p.boolean(false); }, vtencode::ReadOnly);
  set("ExpectedFrameRate", [](Plist &p) { return p.real(doubleBits(0.5)); }, vtencode::Parameter);
  set("ExpectedFrameRate", [](Plist &p) { return p.real(doubleBits(-30.0)); }, vtencode::Parameter);
  // 29.97 runs at the nearest integral rate (30), exactly as the fixed-rate sessions did.
  set("ExpectedFrameRate", [](Plist &p) { return p.real(doubleBits(29.97)); }, 0);
  const auto fps = copyValue(h, "ExpectedFrameRate");
  const e2host::PlistView fpsView(*fps);
  assert(fpsView.real(fpsView.top) == doubleBits(29.97));
  assert(e2host::PlistView(*copyValue(h, "ProfileLevel")).string(0) == "H264_High_AutoLevel");
  assert(e2host::PlistView(*copyValue(h, "Quality")).real(0) == doubleBits(0.75));
  assert(e2host::PlistView(*copyValue(h, "AllowFrameReordering")).boolean(0) == true);
  assert(e2host::PlistView(*copyValue(h, "YCbCrMatrix")).string(0) == "ITU_R_709_2");

  // One unknown key does not discard the others; the reply still says so.
  auto multi = h.request(cc("emul"));
  Plist p;
  const int names[] = {p.string("Quality"), p.string("AverageBitRate"), p.string("ExpectedFrameRate"),
                       p.string("MaxKeyFrameInterval"), p.string("MaxKeyFrameIntervalDuration")};
  const int values[] = {p.real(doubleBits(0.5)), p.integer(8000000), p.real(doubleBits(60.0)), p.integer(0),
                        p.real(doubleBits(2.0))};
  parameter(multi, cc(",pro"), cc("=pls"), plistBytes(p, p.dict(names, values, 5)));
  assert(!h.send(multi));
  // Every key in the batch is known now (Quality included), so the batch applies.
  h.expect(cc("emul"), 0);
  assert(e2host::PlistView(*copyValue(h, "AverageBitRate")).integer(0) == 8000000);
  assert(e2host::PlistView(*copyValue(h, "Quality")).real(0) == doubleBits(0.5));
  // More keys than the encoder knows, as a whole application dictionary.
  {
    auto wide = h.request(cc("emul"));
    Plist q;
    int k[20], v[20];
    static char names[20][16];
    for (int i = 0; i < 20; ++i) {
      snprintf(names[i], sizeof names[i], "Unknown%02d", i);
      k[i] = q.string(i == 19 ? "RealTime" : names[i]);
      v[i] = q.boolean(true);
    }
    parameter(wide, cc(",pro"), cc("=pls"), plistBytes(q, q.dict(k, v, 20)));
    assert(!h.send(wide));
    h.expect(cc("emul"), vtencode::Unsupported);
    assert(e2host::PlistView(*copyValue(h, "RealTime")).boolean(0) == true);
  }

  auto sup = h.request(cc("esup"));
  assert(!h.send(sup));
  const auto supReply = h.receive();
  Message sm;
  assert(sm.read(supReply));
  const auto supported = sm.get(cc(",sup"), cc("=pls"));
  assert(supported);
  const e2host::PlistView sv(*supported);
  assert(sv.references(sv.top, true)->size() == 2 * vtencode::PropertyCount);
  for (const char *key : {"RealTime", "ProfileLevel", "AllowFrameReordering", "MaxKeyFrameIntervalDuration", "YCbCrMatrix"}) {
    const auto entry = sv.key(sv.top, key);
    assert(entry && sv.string(*sv.key(*entry, "ReadWriteStatus")) == "ReadWrite");
  }
  const auto rate = sv.key(sv.top, "ExpectedFrameRate");
  assert(rate && sv.integer(*sv.key(*rate, "SupportedValueMaximum")) == 60);

  // 60 fps runs the client's rate: the bitrate programs directly, and a 2 s
  // key frame limit at 60 fps is 120 frames.
  h.control(cc("epfr"), 0);
  assert(iris.bitrate == 8000000 && iris.gop == 120);
  set("RealTime", [](Plist &p) { return p.boolean(false); }, vtencode::ReadOnly);
  h.control(cc("einv"), 0);
  h.waitWorker();

  // All-intra and HEVC-only refusals.
  Harness intra;
  intra.create();
  assert(!intra.send(setValue(intra, "AllowTemporalCompression", [](Plist &q) { return q.boolean(false); })));
  intra.expect(cc("eset"), 0);
  intra.control(cc("epfr"), 0);
  assert(iris.gop == 1 && iris.bitrate == 2000000);
  intra.control(cc("einv"), 0);
  intra.waitWorker();
  assert(iris.closes == closes + 2 && iris.owner.phase == stream::Owner::Idle);
  iris.closes = closes;
}

// The RC table over the wire: ConstantBitRate -> CBR (peak at the target, incompatible with
// AverageBitRate), Quality 0..1 -> CQ, AverageBitRate -> VBR. The 10-bit gate
// (machdep.piano_video_enc_10bit) moves live HEVC sessions to P010/Main10 and admits the PQ/HLG
// transfer strings; everything HDR is refused while the gate is closed.
void rateControlAndTenBit()
{
  const auto closes = iris.closes.load();
  {
    // ConstantBitRate runs CBR at its target; AverageBitRate is incompatible with it.
    Harness h;
    h.create();
    assert(!h.send(setNumber(h, "ConstantBitRate", 5000000)));
    h.expect(cc("eset"), 0);
    assert(e2host::PlistView(*copyValue(h, "ConstantBitRate")).integer(0) == 5000000);
    assert(!h.send(setNumber(h, "AverageBitRate", 3000000)));
    h.expect(cc("eset"), vtencode::Unsupported);
    h.control(cc("epfr"), 0);
    assert(iris.bitrate == 5000000 && iris.prepares >= 1);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  {
    // Quality 0..1 runs CQ with the quality mode property; the bitrate keeps programming.
    Harness h;
    h.create();
    assert(!h.send(setValue(h, "Quality", [](Plist &p) { return p.real(doubleBits(0.5)); })));
    h.expect(cc("eset"), 0);
    assert(e2host::PlistView(*copyValue(h, "Quality")).real(0) == doubleBits(0.5));
    assert(!h.send(setNumber(h, "AverageBitRate", 3000000)));
    h.expect(cc("eset"), 0);
    assert(e2host::PlistView(*copyValue(h, "Quality")).real(0) == doubleBits(0.5));
    h.control(cc("epfr"), 0);
    assert(iris.bitrate == 3000000 && iris.prepares >= 2);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  // Main10 and PQ are refused while the gate is closed (the default).
  {
    Harness h;
    h.create();
    assert(!h.send(setValue(h, "ProfileLevel", [](Plist &p) { return p.string("HEVC_Main10_AutoLevel"); })));
    h.expect(cc("eset"), vtencode::Parameter);
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &p) { return p.string("SMPTE_ST_2084"); })));
    h.expect(cc("eset"), vtencode::Unsupported);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  // Gate open: the HEVC inventory names Main10, a live HEVC session negotiates x420 and
  // defaults to Main10; AVC stays 420v and refuses the HDR transfers.
  piano_video_enc_10bit = 1;
  {
    iris.args = HevcEnabled;
    Harness h;
    auto b = h.request(cc("encs"));
    e2host::word(b, cc(",ver"), cc("=u32"), 6);
    assert(!h.send(b));
    const auto reply = h.receive();
    Message m;
    assert(m.read(reply) && m.h.type == cc("encs"));
    const e2host::PlistView p(*m.get(cc(",enc"), cc("=pls")));
    const auto list = p.references(p.top, false);
    assert(list && list->size() == 2);   // AVC publishes alongside HEVC whenever the switches are on
    const auto entry = (*list)[1];
    assert(p.integer(p.key(entry, "VTCodecType").value()) == cc("hvc1"));
    assert(*p.string(p.key(entry, "VTCodecName").value()) == "HEVC Main (8/10-bit)");
    const auto profiles = p.references(p.key(entry, "VTSupportedProfileArray").value(), false);
    assert(profiles && profiles->size() == 3 && *p.string((*profiles)[2]) == "HEVC_Main10_AutoLevel");
    assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HevcHostID)));
    h.expect(cc("+enc"), 0);
    // Live HEVC sessions negotiate P010 while the lane is open.
    auto esta = h.request(cc("esta"));
    Bytes dims(8);
    put32(dims.data(), geometry.width);
    put32(dims.data() + 4, geometry.height);
    e2host::parameter(esta, cc(",vdi"), cc("=wxh"), dims);
    assert(!h.send(esta));
    auto attrs = h.receive();
    Message em;
    assert(em.read(attrs) && em.h.type == cc("Epba"));
    const e2host::PlistView pa(*em.get(cc(",pba"), cc("=pls")));
    assert(pa.integer(pa.key(pa.top, "PixelFormatType").value()) == 0x78343230u);   // x420
    h.expect(cc("esta"), 0);
    // PQ/HLG ride this lane: the session carries the described BT.2020 container
    // (transfer 16/18, primaries/matrix 9) in its packed SIGNAL_COLOR_INFO.
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("SMPTE_ST_2084"); })));
    h.expect(cc("eset"), 0);
    assert(*e2host::PlistView(*copyValue(h, "TransferFunction")).string(0) == "SMPTE_ST_2084");
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("ARIB_STD_B67"); })));
    h.expect(cc("eset"), 0);
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("ITU_R_709_2"); })));
    h.expect(cc("eset"), 0);
    assert(*e2host::PlistView(*copyValue(h, "TransferFunction")).string(0) == "ITU_R_709_2");
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("SMPTE_ST_2084"); })));
    h.expect(cc("eset"), 0);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  {
    // AVC with the gate open still refuses the HDR transfers.
    iris.args = Enabled;
    Harness h;
    h.create();
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("SMPTE_ST_2084"); })));
    h.expect(cc("eset"), vtencode::Unsupported);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  piano_video_enc_10bit = 0;
  iris.args = Enabled;
  assert(iris.closes == closes + 2 && iris.owner.phase == stream::Owner::Idle);   // the two prepared (CBR/CQ) sessions
  iris.closes = closes;
}

void encodeAndFlush()
{
  Harness h;
  h.create();
  assert(!h.send(setNumber(h, "AverageBitRate", 3000000)));
  h.expect(cc("eset"), 0);
  assert(!h.send(setNumber(h, "AverageBitRate", 40000001)));
  h.expect(cc("eset"), vtencode::Parameter);
  // 0 is "no limit" and a larger limit than the native maximum is met by the
  // native GOP: both are accepted. A negative interval is not a number here.
  for (int gop : {0, 301, -1, 17}) {
    assert(!h.send(setNumber(h, "MaxKeyFrameInterval", gop)));
    h.expect(cc("eset"), gop >= 0 ? 0 : vtencode::Parameter);
  }
  auto multi = h.request(cc("emul"));
  Plist p;
  const int names[] = {p.string("AverageBitRate"), p.string("ExpectedFrameRate")};
  const int values[] = {p.integer(4000000), p.integer(61)};
  parameter(multi, cc(",pro"), cc("=pls"), plistBytes(p, p.dict(names,values,2)));
  assert(!h.send(multi));
  h.expect(cc("emul"), vtencode::Parameter);
  auto copy = h.request(cc("ecop"));
  p.reset();
  parameter(copy, cc(",key"), cc("=pls"), plistBytes(p,p.string("AverageBitRate")));
  assert(!h.send(copy));
  auto reply = h.receive();
  Message m;
  assert(m.read(reply));
  const auto value = m.get(cc(",val"), cc("=pls"));
  assert(value);
  e2host::PlistView v(*value);
  assert(v.integer(v.top) == 3000000);

  uint32_t decode = 0;
  assert(!piano_video_native_open(&decode) && iris.owner.start(decode));
  const auto before = iris.owner;
  h.control(cc("epfr"), vtencode::Busy);
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Busy);
  assert(iris.owner.id == before.id && iris.owner.phase == before.phase && iris.owner.serial == before.serial);
  assert(!iris.reserves && !iris.prepares && !iris.polls && !maps);
  assert(!piano_video_native_close(decode));

  h.control(cc("epfr"), 0);
  assert(iris.bitrate == 3000000 && iris.gop == 17 && iris.prepares == 1);
  assert(!h.send(setNumber(h, "AverageBitRate", 2000000)));
  h.expect(cc("eset"), vtencode::ReadOnly);

  auto bad = h.frame();
  bad.pop_back();
  assert(h.send(bad, SurfaceID));
  bad = h.frame();
  bad[47] = 1;
  assert(h.send(bad, SurfaceID) == vtencode::Parameter);
  assert(!h.send(h.frame(Pts, WrongID), SurfaceID));
  h.expect(cc("efrm"), vtencode::InvalidSession);
  assert(!h.send(h.frame()));
  h.expect(cc("efrm"), vtencode::Parameter);
  bad = h.frame();
  const uint64_t hole[6] = {bad.size(), 0, SurfaceID};
  const uint64_t high[6] = {bad.size(), uint64_t(UINT32_MAX) + SurfaceID};
  const uint64_t extra[6] = {bad.size(), SurfaceID, SurfaceID + 1};
  assert(h.sendWithSlots(bad, hole, 6) == kIOReturnNotPermitted);
  assert(h.sendWithSlots(bad, high, 6) == kIOReturnNotPermitted);
  assert(h.sendWithSlots(bad, extra, 7) == kIOReturnNotPermitted);
  assert(!h.sendWithSlots(bad, extra, 6));
  h.expect(cc("efrm"), vtencode::Parameter);
  bad = h.frame();
  appendKeyFrameOption(bad, true, true);
  assert(!h.send(bad, SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  foreign = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  foreign = false;
  shortLayout = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  shortLayout = false;
  sourceFormat = cc("420f");
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  sourceFormat = cc("420v");
  changedLayout = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  changedLayout = false;
  assert(!iris.submits && !maps && locks == 1 && unlocks == locks && releases == leases);

  iris.deferOutput = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  assert(iris.submits == 1 && maps == 1 && releases == leases);
  h.flush({-1002, 30000, 1, 2}); // The earlier cutoff does not require a drain.
  h.expect(cc("ecfr"), 0);
  assert(!iris.drains);
  h.flush({-2002, 60000, 1, 2}); // Equal rational time, with a negative PTS and nonzero epoch.
  h.stalled();
  assert(iris.drains == 1 && !iris.resumes);
  const auto [first, idr] = h.emission(0, true);
  validateSample(idr, Pts, true);
  assert(h.ack(first, WrongID) == vtencode::InvalidSession);
  h.empty();
  assert(!h.ack(first) && h.ack(first) == vtencode::Parameter);
  h.expect(cc("ecfr"), 0);
  assert(iris.resumes == 1 && !iris.closes && iris.prepares == 1);

  iris.deferOutput = false;
  const Time after{11, 90, 1, 3};
  auto deltaFrame = h.frame(after);
  appendKeyFrameOption(deltaFrame, false);
  assert(!h.send(deltaFrame, SurfaceID)); // same token and source UUID may be used again after ACK
  h.expect(cc("efrm"), 0);
  const auto [second, delta] = h.emission(0);
  assert(second > first && !h.ack(second));
  validateSample(delta, after, false);
  iris.deferOutput = true;
  assert(!h.send(h.frame(after), SurfaceID));
  h.expect(cc("efrm"), 0);
  const auto invalidate = h.request(cc("einv"));
  assert(!h.send(invalidate));
  const auto [dropped, noSample] = h.emission(vtencode::Malfunction);
  assert(noSample.empty() && iris.closes == 1);
  h.empty();
  assert(!h.ack(dropped));
  h.expect(cc("einv"), 0);
  assert(surfaceCloses == 1 && maps == 3);
  h.destroySession();
  assert(iris.closes == 1 && iris.owner.phase == stream::Owner::Idle);
}

void badOutputAndDeath()
{
  {
    Harness h;
    h.create();
    iris.deferOutput = false;
    iris.malformed = true;
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, bytes] = h.emission(vtencode::Malfunction);
    assert(bytes.empty() && !h.ack(id));
    h.control(cc("einv"), vtencode::Malfunction);
    h.destroySession();
    assert(iris.owner.phase == stream::Owner::Idle && iris.closes == 2);
  }
  iris.malformed = false;
  {
    Harness h;
    h.create();
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    // Client death during fragment backpressure joins the worker, returns Iris
    // and releases the IOSurface client without requiring a guest ACK.
    h.stalled();
    h.close();
    assert(iris.owner.phase == stream::Owner::Idle && iris.closes == 3 && surfaceCloses == 3);
  }
  {
    Harness h;
    h.create();
    h.control(cc("epfr"), 0);
    droidvm_vthost_uuid_removed(h.client, WrongID.data());
    assert(iris.owner.phase != stream::Owner::Idle);
    droidvm_vthost_uuid_removed(h.client, SessionID.data());
    h.waitWorker();
    assert(iris.owner.phase == stream::Owner::Idle && iris.closes == 4);
    h.control(cc("epfr"), vtencode::InvalidSession);
    h.create();
    h.control(cc("epfr"), 0);
    h.destroySession();
    h.waitWorker();
    assert(iris.owner.phase == stream::Owner::Idle && iris.closes == 5);
  }
}

Bytes profileRequest(Harness &h, uint32_t op, const char *name = nullptr)
{
  auto b = h.request(op);
  Plist key, value;
  parameter(b, cc(",key"), cc("=pls"), plistBytes(key, key.string("ProfileLevel")));
  if (name) parameter(b, cc(",val"), cc("=pls"), plistBytes(value, value.string(name)));
  return b;
}

void validateHevcSample(const Bytes &bytes, bool sync)
{
  const auto sample = child({0, bytes.data(), uint32_t(bytes.size())}, cc("sbuf"));
  const auto fdsc = child(sample, cc("fdsc"));
  const auto ext = child(child(fdsc, cc("extn")), cc("dict"));
  Atom desc, config;
  assert(vtcontract::dictionaryEntry(ext.body, ext.size, 49, "", desc));
  assert(vtcontract::dictionaryEntry(desc.body, desc.size, 112, "", config) && config.type == cc("datv"));
  const uint8_t *hvcC = nullptr;
  uint32_t n = 0;
  assert(vtcontract::plistData(config.body, config.size, hvcC, n) && n == hevcMain.hvcc.size());
  assert(!memcmp(hvcC, hevcMain.hvcc.data(), n));
  codec::Config parsed;
  assert(codec::parseHevc(hvcC, n, parsed) && parsed.depth == 8 && vtcontract::sampleFormat(fdsc, parsed));
  const auto data = child(sample, cc("sdat"));
  hevc::Picture picture;
  assert(hevc::accessUnit(data.body, data.size, parsed.hevc, &picture) && picture.idr == sync);
  assert(be32(data.body) == data.size - 4); // parameter sets are out-of-band
  const auto timing = child(sample, cc("stia"));
  assert(timing.size == 72);
  assert(e2host::little(timing.body, 8) == uint64_t(Duration.value));
  assert(!memcmp(timing.body + 24, timing.body + 48, 24));
  assert(e2host::little(timing.body + 24, 8) == uint64_t(Pts.value));
  assert(e2host::little(timing.body + 32, 4) == unsigned(Pts.scale));
  assert(e2host::little(timing.body + 40, 8) == unsigned(Pts.epoch));
  const auto dict = child(child(child(sample, cc("sary")), cc("aray")), cc("dict"));
  Atom dependency;
  assert(vtcontract::dictionaryEntry(dict.body, dict.size, UINT16_MAX, "NotSync", dependency) == !sync);
}

void hevcEncode()
{
  const auto before = decoders();
  iris.args = HevcEnabled;
  assert(decoders() == before);
  Harness h, avc;
  inventory(h, 2);
  assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HostID)));
  h.expect(cc("+enc"), vtencode::Unsupported);
  assert(!h.send(h.createRequest(cc("avc1"), vtencode::HevcHostID)));
  h.expect(cc("+enc"), vtencode::Unsupported);
  h.create(true);
  avc.create();
  for (const char *profile : {"HEVC_Main10_AutoLevel", "HEVC_Main42210_AutoLevel", "H264_High_5_0", "HEVC_Main_AutoLevel"}) {
    assert(!h.send(profileRequest(h, cc("eset"), profile)));
    h.expect(cc("eset"), !strcmp(profile, "HEVC_Main_AutoLevel") ? 0 : vtencode::Parameter);
  }
  assert(!h.send(profileRequest(h, cc("ecop"))));
  Message copy;
  const auto rawReply = h.receive();
  assert(copy.read(rawReply));
  const auto value = copy.get(cc(",val"), cc("=pls"));
  assert(value);
  const e2host::PlistView profile(*value);
  assert(profile.string(profile.top) == "HEVC_Main_AutoLevel");
  assert(!h.send(setNumber(h, "AverageBitRate", 25000001)));
  h.expect(cc("eset"), vtencode::Parameter);

  uint32_t decoder = 0, unused = 0;
  assert(!piano_video_native_open(&decoder) && iris.owner.start(decoder));
  const auto reserves = iris.reserves.load(), prepares = iris.prepares.load(), mapsBefore = maps.load();
  h.control(cc("epfr"), vtencode::Busy);
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Busy);
  assert(iris.owner.owns(decoder) && iris.reserves == reserves && iris.prepares == prepares && maps == mapsBefore);
  assert(!piano_video_native_close(decoder));
  avc.control(cc("epfr"), 0);
  h.control(cc("epfr"), vtencode::Busy);
  assert(iris.encoderCodec == enc::CodecEncodeAvc && iris.reserves == reserves + 1 && iris.prepares == prepares + 1);
  avc.control(cc("einv"), 0);
  avc.destroySession();
  avc.create();
  const auto closes = iris.closes.load();

  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  assert(iris.encoderCodec == enc::CodecEncodeHevc && piano_video_native_open(&unused) == -16);
  avc.control(cc("epfr"), vtencode::Busy);
  const auto [firstId, first] = h.emission(0, true);
  validateHevcSample(first, true);
  assert(!h.ack(firstId));
  iris.deferOutput = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  h.flush(Pts);
  const auto [secondId, second] = h.emission(0);
  validateHevcSample(second, false);
  assert(!h.ack(secondId));
  h.expect(cc("ecfr"), 0);
  assert(iris.closes == closes);
  iris.deferOutput = false;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  h.close(); // joins while the output ACK is still outstanding
  assert(iris.closes == closes + 1 && iris.owner.phase == stream::Owner::Idle);
  avc.control(cc("epfr"), 0);
  avc.destroySession();
  avc.waitWorker();
  assert(!piano_video_native_open(&decoder) && !piano_video_native_close(decoder));

  Harness bad;
  bad.create(true);
  sourceFormat = cc("x420");
  const auto preparesBefore = iris.prepares.load(), submitsBefore = iris.submits.load();
  assert(!bad.send(bad.frame(), SurfaceID));
  bad.expect(cc("efrm"), vtencode::Parameter);
  assert(iris.prepares == preparesBefore && iris.submits == submitsBefore && iris.owner.phase == stream::Owner::Idle);
  sourceFormat = cc("420v");
  iris.outputMain10 = true;
  assert(!bad.send(bad.frame(), SurfaceID));
  bad.expect(cc("efrm"), 0);
  const auto [failedId, bytes] = bad.emission(vtencode::Malfunction);
  assert(bytes.empty() && !bad.ack(failedId));
  bad.control(cc("einv"), vtencode::Malfunction);
  bad.destroySession();
  assert(iris.owner.phase == stream::Owner::Idle);
  iris.outputMain10 = false;
}

void forcedKeyFrames()
{
  for (bool hevc : {false, true}) {
    Harness h;
    h.create(hevc);
    for (bool force : {false, true}) {
      auto frame = h.frame();
      appendKeyFrameOption(frame, force);
      assert(!h.send(frame, SurfaceID));
      h.expect(cc("efrm"), 0);
      const auto [id, bytes] = h.emission(0, true);
      if (hevc) validateHevcSample(bytes, true);
      else validateSample(bytes, Pts, true);
      assert(!h.ack(id));
    }
    auto forced = h.frame();
    appendKeyFrameOption(forced, true);
    iris.ignoreKeyFrame = !hevc;
    iris.oversizeOutput = hevc;
    assert(!h.send(forced, SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, bytes] = h.emission(vtencode::Malfunction);
    assert(bytes.empty() && !h.ack(id));
    h.control(cc("einv"), vtencode::Malfunction);
    h.destroySession();
    iris.ignoreKeyFrame = iris.oversizeOutput = false;
  }
}

void invalidateBeforeEmission()
{
  for (bool expires : {false, true}) {
    testClockMs = 1000;
    Harness h;
    h.create();
    h.blockEmits = true;
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    h.stalled();
    assert(!h.send(h.request(cc("einv"))));
    if (expires) testClockMs += encoder::EncoderSession::InvalidateMs + 1;
    {
      std::lock_guard guard(h.mutex);
      h.blockEmits = false;
    }
    if (!expires) {
      const auto [id, bytes] = h.emission(vtencode::Malfunction);
      assert(bytes.empty() && !h.ack(id));
    }
    h.expect(cc("einv"), expires ? vtencode::Malfunction : 0);
    h.destroySession();
    h.empty();
  }
  testClockMs = 0;
}

void abortAndQuarantine()
{
  Harness retiring, next;
  retiring.create();
  next.create(true);
  iris.deferOutput = true;
  assert(!retiring.send(retiring.frame(), SurfaceID));
  retiring.expect(cc("efrm"), 0);
  {
    std::lock_guard guard(iris.lock);
    iris.holdClose = true;
  }
  retiring.destroySession(); // returns even while the native CLOSE is pending
  {
    std::unique_lock guard(iris.lock);
    assert(iris.cv.wait_for(guard, std::chrono::seconds(3), []{return iris.closing;}));
  }
  droidvm_vthost_uuid_removed(retiring.client, SessionID.data());
  retiring.control(cc("epfr"), vtencode::InvalidSession);
  retiring.empty();
  next.control(cc("epfr"), vtencode::Busy);
  {
    std::lock_guard guard(iris.lock);
    iris.holdClose = false;
    iris.cv.notify_all();
  }
  retiring.waitWorker();
  retiring.empty();
  retiring.close();
  assert(iris.owner.phase == stream::Owner::Idle);
  iris.deferOutput = false;

  next.control(cc("epfr"), 0);
  {
    std::lock_guard guard(iris.lock);
    iris.failClose = true;
  }
  next.control(cc("einv"), vtencode::Malfunction);
  next.destroySession();
  next.close();
  assert(iris.owner.phase == stream::Owner::Poisoned);
  uint32_t unused = 0;
  assert(piano_video_native_open(&unused) == -16);
  Harness blocked;
  blocked.create();
  blocked.control(cc("epfr"), vtencode::Malfunction);
  assert(iris.owner.phase == stream::Owner::Poisoned && !iris.owner.id);
}
} // namespace

int main()
{
  auto *root = new SurfaceRoot;
  IOService::matchingService = root;
  IOMemoryDescriptor::readSource = [](uint64_t address, uint64_t bytes, task_t owner) {
    assert(sourceLocked && address == uintptr_t(source.data()) && bytes == source.size() && owner == &task);
    ++maps;
    return true;
  };
  for (unsigned row = 0; row < geometry.height; ++row)
    memset(source.data() + YOffset + row * YPitch, uint8_t(row), geometry.width);
  for (unsigned row = 0; row < geometry.height / 2; ++row)
    memset(source.data() + UVOffset + row * UVPitch, uint8_t(row + 128), geometry.width);

  defaultOff();
  encodeAndFlush();
  appProperties();
  rateControlAndTenBit();
  badOutputAndDeath();
  hevcEncode();
  forcedKeyFrames();
  invalidateBeforeEmission();
  abortAndQuarantine();
  assert(unlocks == locks && releases == leases && !sourceLocked);
  IOService::matchingService = nullptr;
  root->release();
  puts("vt_encode_host: production dispatch, AVC and HEVC samples, flush/resume, contention and teardown PASS");
}
