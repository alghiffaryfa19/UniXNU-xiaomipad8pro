// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// G16 (AVC-4K.md section 1.7): piano-video-au-4m raises the one-access-unit bound from 1 MiB to 4 MiB; the default 0 keeps
// today's narrow path exactly. c++ -std=c++20 -O2 -Wall -Wextra -Werror -I.. -I../vt -I../../include au_4m_host.cpp -o /tmp/au_4m_host && /tmp/au_4m_host
#include "PianoVideoVTContract.h"
#include "AvcFixture.h"
#include "HEVCFixture.h"
#include "VideoSession.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>
#include <array>
#include <CommonCrypto/CommonDigest.h>

// The 10-bit lane gate: the host tests run it closed (default 0).
extern "C" volatile uint32_t piano_video_enc_10bit;
volatile uint32_t piano_video_enc_10bit = 0;
using namespace pianovideo;
using namespace pianovideo::session;
using namespace vtwire;
using Bytes = std::vector<uint8_t>;
static int checks, failures;
#define CHECK(x) do { if(!(x)){std::printf("FAIL line %d: %s\n",__LINE__,#x); ++failures;} else ++checks; } while(0)
extern "C" volatile uint32_t piano_video_au_4m = 0;   // the host stand-in for vt/PianoVideoVTHost.cpp's definition

static_assert(vtcontract::kMaxAuBytes == 1048576 && avc::MaxAu == vtcontract::kMaxAuBytes && hevc::MaxAu == vtcontract::kMaxAuBytes &&
              vtcontract::kMaxAuBytesWide == 4194304 && avc::kAuWide == 4194304 && hevc::kAuWide == 4194304);

// dfrm message carrying one sample, as in main8_4k_contract_host.cpp (header + para/sbuf with nsmp/ssiz/stia/sdat).
static size_t appendAtom(Bytes &out, uint32_t type, uint32_t size) {
  const auto at = out.size();
  out.resize(at + 8 + size);
  put32(out.data() + at, 8 + size);
  put32(out.data() + at + 4, type);
  return at + 8;
}

static Bytes frameMessage(const Bytes &sample) {
  uint8_t uuid[16]{};
  Bytes request(128);
  Writer w(request.data(), uint32_t(request.size()));
  w.header(cc("dfrm"), FlagRequest, uuid, 2);
  w.s64(cc(",frm"), 109);
  w.u32(cc(",dfl"), 1);
  request.resize(w.size());
  const auto param = appendAtom(request, cc("para"), 8);
  put32(request.data() + param, cc(",sbf"));
  put32(request.data() + param + 4, cc("=sbf"));
  const auto sbuf = appendAtom(request, cc("sbuf"), 0);
  const auto count = appendAtom(request, cc("nsmp"), 4);
  const auto size = appendAtom(request, cc("ssiz"), 4);
  const auto timing = appendAtom(request, cc("stia"), 72);
  const auto data = appendAtom(request, cc("sdat"), uint32_t(sample.size()));
  const uint32_t one = 1, sampleSize = uint32_t(sample.size()), scale = 90000;
  memcpy(request.data() + count, &one, 4);
  memcpy(request.data() + size, &sampleSize, 4);
  memcpy(request.data() + timing + 24 + 8, &scale, 4);
  memcpy(request.data() + timing + 24 + 12, &one, 4);
  memcpy(request.data() + data, sample.data(), sample.size());
  put32(request.data() + param - 8, uint32_t(request.size() - param + 8));
  put32(request.data() + sbuf - 8, uint32_t(request.size() - sbuf + 8));
  return request;
}

// The NAL size grows one byte per payload byte (0x80 never needs emulation prevention), so the small probe gives the offset.
static unsigned payloadFor(unsigned target, size_t headBytes) {
  return unsigned(target - headBytes);
}

static void avcCase() {
  const avcfixture::Stream stream(1920, 1080, 42);
  codec::Config cfg;
  CHECK(codec::parseAvc(stream.avcc.data(), uint32_t(stream.avcc.size()), cfg));
  const Bytes idr = stream.idr(0, 1400000);
  const Bytes au = avcfixture::lengthPrefixed({stream.sps, stream.pps, idr});
  CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
  codec::Picture picture;
  CHECK(!codec::accessUnit(au.data(), uint32_t(au.size()), cfg, &picture));   // today's 1 MiB bound refuses the realistic IDR
  CHECK(codec::accessUnit(au.data(), uint32_t(au.size()), cfg, &picture, vtcontract::kMaxAuBytesWide) && picture.idr);
  Bytes wide(vtcontract::kMaxAuBytesWide, 0xa5);
  const uint32_t bytes = codec::normalize(au.data(), uint32_t(au.size()), wide.data(), vtcontract::kMaxAuBytesWide, cfg, true);
  CHECK(bytes == cfg.parameterBytes() + au.size());
  CHECK(avc::normalized(wide.data(), bytes, cfg.avc, nullptr, vtcontract::kMaxAuBytesWide));
  CHECK(!avc::normalized(wide.data(), bytes, cfg.avc));   // the narrow default refuses the same normalized AU
  Bytes narrow(vtcontract::kMaxAuBytes, 0xa5);
  CHECK(codec::normalize(au.data(), uint32_t(au.size()), narrow.data(), vtcontract::kMaxAuBytes, cfg, true) == 0);   // today's refusal
  // Exactly 4 MiB + 1 is refused with both caps, in the walk and in the normalize.
  const Bytes probe = stream.idr(0, 0);
  const Bytes over = avcfixture::lengthPrefixed({stream.sps, stream.pps,
      stream.idr(0, payloadFor(vtcontract::kMaxAuBytesWide + 1, 4 + stream.sps.size() + 4 + stream.pps.size() + 4 + probe.size()))});
  CHECK(over.size() == vtcontract::kMaxAuBytesWide + 1);
  CHECK(!codec::accessUnit(over.data(), uint32_t(over.size()), cfg));
  CHECK(!codec::accessUnit(over.data(), uint32_t(over.size()), cfg, nullptr, vtcontract::kMaxAuBytesWide));
  CHECK(codec::normalize(over.data(), uint32_t(over.size()), wide.data(), vtcontract::kMaxAuBytesWide, cfg, true) == 0);
  CHECK(codec::normalize(over.data(), uint32_t(over.size()), narrow.data(), vtcontract::kMaxAuBytes, cfg, true) == 0);
  // The wire path: the message bound is 4 MiB either way, so the larger message arrives whole; the sample bound gates it.
  const Bytes message = frameMessage(au);
  CHECK(vtcontract::message(message.data(), uint32_t(message.size())));
  piano_video_au_4m = 1;
  CHECK(vtcontract::message(message.data(), uint32_t(message.size())));   // the message bound does not move with the switch
  piano_video_au_4m = 0;
  vtcontract::InputReport report;
  CHECK(!vtcontract::inputRequest(message.data(), uint32_t(message.size()), report, &cfg));
  CHECK(!strcmp(report.decision, "sample-not-qualified") && !report.transportReject);
  CHECK(vtcontract::inputRequest(message.data(), uint32_t(message.size()), report, &cfg, nullptr, vtcontract::kMaxAuBytesWide) &&
        report.bytes == uint32_t(au.size()) && report.picture.idr);
  const Bytes overMessage = frameMessage(over);
  CHECK(!vtcontract::message(overMessage.data(), uint32_t(overMessage.size())));   // the message itself is above 4 MiB
  CHECK(!vtcontract::inputRequest(overMessage.data(), uint32_t(overMessage.size()), report, &cfg));
  CHECK(!vtcontract::inputRequest(overMessage.data(), uint32_t(overMessage.size()), report, &cfg, nullptr, vtcontract::kMaxAuBytesWide));
  // The no-config wire form (the sample contract) threads the same bound through sample/normalize/normalizedAu.
  const Bytes wire = avcfixture::lengthPrefixed({stream.idr(0, 1400000)});
  CHECK(!vtcontract::sample(wire.data(), uint32_t(wire.size())));   // today's 1 MiB sample bound
  CHECK(vtcontract::sample(wire.data(), uint32_t(wire.size()), vtcontract::kMaxAuBytesWide));
  CHECK(vtcontract::normalize(wire.data(), uint32_t(wire.size()), wide.data(), vtcontract::kMaxAuBytesWide) ==
        wire.size() + vtcontract::kParameterBytes);
  CHECK(vtcontract::normalize(wire.data(), uint32_t(wire.size()), narrow.data(), vtcontract::kMaxAuBytes) == 0);
  const uint32_t wireBytes = uint32_t(wire.size()) + vtcontract::kParameterBytes;
  CHECK(vtcontract::normalizedAu(wide.data(), wireBytes, vtcontract::kMaxAuBytesWide));
  CHECK(!vtcontract::normalizedAu(wide.data(), wireBytes));   // the narrow default still refuses the same bytes
}

static void hevcCase() {
  const hevcfixture::Fixture fixture(8, true, 1920, 1080, 120);
  codec::Config cfg;
  CHECK(codec::parseHevc(fixture.hvcc.data(), uint32_t(fixture.hvcc.size()), cfg));
  const Bytes idr = fixture.slice(20, 2, 0, 0, 1400000);
  Bytes au;
  for (const auto &nal : {fixture.vps, fixture.sps, fixture.pps, idr}) hevcfixture::append(au, nal);
  CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
  codec::Picture picture;
  CHECK(!codec::accessUnit(au.data(), uint32_t(au.size()), cfg, &picture));
  CHECK(codec::accessUnit(au.data(), uint32_t(au.size()), cfg, &picture, vtcontract::kMaxAuBytesWide) && picture.idr);
  Bytes wide(vtcontract::kMaxAuBytesWide, 0xa5);
  const uint32_t bytes = codec::normalize(au.data(), uint32_t(au.size()), wide.data(), vtcontract::kMaxAuBytesWide, cfg, true);
  CHECK(bytes == cfg.parameterBytes() + au.size());
  CHECK(hevc::normalized(wide.data(), bytes, cfg.hevc, nullptr, vtcontract::kMaxAuBytesWide));
  CHECK(!hevc::normalized(wide.data(), bytes, cfg.hevc));
  Bytes narrow(vtcontract::kMaxAuBytes, 0xa5);
  CHECK(codec::normalize(au.data(), uint32_t(au.size()), narrow.data(), vtcontract::kMaxAuBytes, cfg, true) == 0);
  const Bytes probe = fixture.slice(20, 2, 0, 0, 0);
  Bytes over;
  for (const auto &nal : {fixture.vps, fixture.sps, fixture.pps}) hevcfixture::append(over, nal);
  hevcfixture::append(over, fixture.slice(20, 2, 0, 0,
      payloadFor(vtcontract::kMaxAuBytesWide + 1, 4 + fixture.vps.size() + 4 + fixture.sps.size() + 4 + fixture.pps.size() + 4 + probe.size())));
  CHECK(over.size() == vtcontract::kMaxAuBytesWide + 1);
  CHECK(!codec::accessUnit(over.data(), uint32_t(over.size()), cfg));
  CHECK(!codec::accessUnit(over.data(), uint32_t(over.size()), cfg, nullptr, vtcontract::kMaxAuBytesWide));
  CHECK(codec::normalize(over.data(), uint32_t(over.size()), wide.data(), vtcontract::kMaxAuBytesWide, cfg, true) == 0);
  CHECK(codec::normalize(over.data(), uint32_t(over.size()), narrow.data(), vtcontract::kMaxAuBytes, cfg, true) == 0);
}

// The kernel's native submit path, end to end: the VT host's staging walk (contract::normalize with the cap, which
// prepends the parameter sets) feeding piano_video_native_submit's admission sequence (nativeAdmitted, then the
// normalized walk). The c14t 4K boot ran with piano-video-au-4m=1, but the submit's walk kept the narrow default, so
// the 1394590 B IDR that staging had accepted died at stage 70 (-22) and every later frame fell over with the session
// dead. This is not only the parser: the same bytes the kernel submits are re-walked the way the kernel walks them.
static void submitGate() {
  piano_video_au_4m = 1;   // the arg on, as the c14t boots ran
  CHECK(vtcontract::auCapBytes() == vtcontract::kMaxAuBytesWide);
  {
    const avcfixture::Stream stream(3840, 2160, 51);   // avc4k30-l51, the c14t stream's shape
    codec::Config cfg;
    CHECK(codec::parseAvc(stream.avcc.data(), uint32_t(stream.avcc.size()), cfg, true));   // the wide envelope parses 4K
    const Bytes idr = stream.idr(0, 1400000);
    const Bytes au = avcfixture::lengthPrefixed({stream.sps, stream.pps, idr});
    CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
    CHECK(codec::nativeAdmitted(cfg, true));   // the 4K wide admission the submit gate requires first
    Bytes staging(vtcontract::kMaxAuBytesWide, 0xa5);
    const uint32_t bytes = codec::normalize(au.data(), uint32_t(au.size()), staging.data(),
                                            vtcontract::auCapBytes(), cfg, true);   // the staging walk, cap in force
    CHECK(bytes == cfg.parameterBytes() + au.size());
    codec::Picture picture;
    CHECK(!codec::normalized(staging.data(), bytes, cfg, &picture));   // the c14t walk (narrow default): stage 70 -22
    CHECK(codec::normalized(staging.data(), bytes, cfg, &picture, vtcontract::auCapBytes()) && picture.idr);
  }
  {
    const hevcfixture::Fixture fixture(8, true, 1920, 1080, 120);
    codec::Config cfg;
    CHECK(codec::parseHevc(fixture.hvcc.data(), uint32_t(fixture.hvcc.size()), cfg));
    const Bytes idr = fixture.slice(20, 2, 0, 0, 1400000);
    Bytes au;
    for (const auto &nal : {fixture.vps, fixture.sps, fixture.pps, idr}) hevcfixture::append(au, nal);
    CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
    CHECK(codec::nativeAdmitted(cfg, true));
    Bytes staging(vtcontract::kMaxAuBytesWide, 0xa5);
    const uint32_t bytes = codec::normalize(au.data(), uint32_t(au.size()), staging.data(),
                                            vtcontract::auCapBytes(), cfg, true);
    CHECK(bytes == cfg.parameterBytes() + au.size());
    codec::Picture picture;
    CHECK(!codec::normalized(staging.data(), bytes, cfg, &picture));
    CHECK(codec::normalized(staging.data(), bytes, cfg, &picture, vtcontract::auCapBytes()) && picture.idr);
  }
  piano_video_au_4m = 0;
  CHECK(vtcontract::auCapBytes() == vtcontract::kMaxAuBytes);
}

// The stream submit path itself (session::streamSubmit, VideoSession.h): the scripted firmware peer of
// stream_host.cpp, so the whole persistent HFI state machine runs against the realistic 1.4 MiB AUs. The
// c14t clip's FIRST IDR went through nativeInput (the 7 MiB slot bound) but its SECOND, after the finish
// barrier, hit streamSubmit's narrow constant and ended the session at stage 70 (-22).
struct StreamHardware {
  uint64_t clock=0;
  std::string log;
  void barrier() {}
  void cleanToPoc(const void *, uint64_t) {}
  void stage(int,const char *) {}
  void sleepMs(unsigned n) {clock+=uint64_t(n)*1000;}
  uint64_t nowUs() const {return clock;}
  void note(const char *fmt,...) {
    char line[1024];va_list ap;va_start(ap,fmt);vsnprintf(line,sizeof line,fmt,ap);va_end(ap);
    log+=line;log+='\n';
  }
  void hashActive(const volatile uint8_t *base,char text[65]) {
    CC_SHA256_CTX ctx;CC_SHA256_Init(&ctx);
    activeRows(base,[&](const uint8_t *p,unsigned n){CC_SHA256_Update(&ctx,p,n);});
    uint8_t digest[32];CC_SHA256_Final(digest,&ctx);hexDigest(digest,text);
  }
};
struct StreamRegisters {
  bool fault=false,watchdog=false;
  uint32_t rd(uint64_t pa) {return pa==kIris+kWrapperIntrStatus?(watchdog?8:0):(fault&&(pa&4095)==vsmmu::kFsr?2:0);}
};
using StreamWords=std::vector<uint32_t>;
struct StreamPeer {
  StreamHardware hw;StreamRegisters ops;vsmmu::Plan plan;hfi::Mem mem;hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords]={},rx[hfi::kBufferWords]={};
  struct {volatile uint8_t *arena=nullptr;bool mixedArena=false;} dma;
  struct {uint32_t fsr=0;} rep;
  unsigned watchdogSamples=0,watchdogSeen=0,rxEvents=0;
  std::vector<uint32_t> uc;
  std::vector<uint8_t> arena;
  std::array<StreamWords,2> inputs;
  std::array<bool,2> inputPending={};
  std::array<StreamWords,64> raws;
  std::array<bool,64> rawPending={};
  std::vector<StreamWords> releasePending;
  std::vector<uint32_t> headers,packets;
  uint32_t sid=0;
  unsigned n=4,etbs=0,ftbs=0,dpbs=0,opens=0,closes=0,stops=0,drains=0;
  unsigned decodeOrderProperties=0;
  bool autoEbd=true;
  StreamPeer():uc(kUcBytes/4),arena(kArenaBytes) {mem.uc=uc.data();dma.arena=arena.data();hfi::initQueues(mem);plan.bank=3;plan.pages=128;}
  static StreamWords packet(uint32_t type,uint32_t flags,uint32_t port,uint32_t payload,const StreamWords &data={}) {
    StreamWords p={uint32_t(32+4*data.size()),type,flags,payload,port,0x1234,0,0};p.insert(p.end(),data.begin(),data.end());return p;
  }
  void reply(const std::vector<StreamWords> &parts,uint32_t session=0) {
    StreamWords b={32,session?session:sid,0xabc,0,0,0,0,uint32_t(parts.size())};
    for(const auto &p:parts)b.insert(b.end(),p.begin(),p.end());b[0]=uint32_t(4*b.size());
    CHECK(hfi::write(mem,hfi::kMsgq,b.data(),b[0],[]{})==0);
  }
  void psc() {
    std::vector<StreamWords> parts={packet(Settings,0,1,0),packet(0x03000103,0,1,1,{0x014000f0}),packet(0x03000105,0,1,13,{0,0}),
      packet(0x0300010f,0,1,1,{0x00080008}),packet(0x03000120,0,1,1,{1}),packet(0x03000124,0,1,1,{n}),
      packet(0x03000128,0,1,1,{0}),packet(0x03000107,0,1,1,{2}),packet(0x03000108,0,1,1,{4}),
      packet(0x03000155,0,1,1,{0x14000003})};
    reply(parts);
  }
  void ebd(unsigned index,bool duplicate=false) {
    CHECK(index<inputs.size()&&!inputs[index].empty());
    if(index>=inputs.size()||inputs[index].empty())return;
    CHECK(inputPending[index]||duplicate);auto b=inputs[index];b[7]=b[8]=b[9]=0;b[10]=0;
    inputPending[index]=false;reply({packet(Buffers,0,1,5,b)});
  }
  unsigned freeRaw() const {for(unsigned i=0;i<n;++i)if(rawPending[i])return i;return 64;}
  void output(uint64_t token,uint32_t picture=2,uint32_t flags=0,unsigned index=64) {
    if(index==64)index=freeRaw();
    CHECK(index<raws.size()&&!raws[index].empty());
    if(index>=raws.size()||raws[index].empty())return;
    CHECK(rawPending[index]);auto b=raws[index];rawPending[index]=false;
    b[7]=kRawBytes;b[8]=uint32_t(token);b[9]=uint32_t(token>>32);b[10]=flags;
    auto *base=arena.data()+b[2]-kArenaBase;
    for(unsigned y=0;y<240;++y)for(unsigned x=0;x<320;++x)base[y*384+x]=uint8_t(token+x+y);
    for(unsigned y=0;y<120;++y)for(unsigned x=0;x<320;++x)base[kUvOffset+y*384+x]=uint8_t((token>>8)+x+y);
    reply({packet(Buffers,0,2,5,b),packet(0x03000162,0,2,1,{picture})});
  }
  void emptyLast() {
    const unsigned index=freeRaw();CHECK(index<raws.size());if(index>=raws.size())return;
    auto b=raws[index];rawPending[index]=false;b[7]=b[8]=b[9]=0;b[10]=0x10000000;
    reply({packet(Buffers,0,2,5,b)});
  }
  void packetTrace(const char *,unsigned,const uint32_t *,unsigned) {}
  void drainDebug() {}
  int send(unsigned bytes,const char *) {
    CHECK(hfi::write(mem,hfi::kCmdq,tx,bytes,[]{})==0);
    uint32_t data[hfi::kBufferWords],got=0;
    CHECK(hfi::read(mem,hfi::kCmdq,data,sizeof data,&got,[]{})==0);
    CHECK(got==bytes&&data[7]==1);
    const auto *p=data+8;const auto type=p[1],flags=p[2],port=p[4],payload=p[3];
    headers.push_back(data[2]);packets.push_back(p[5]);
    if(type==Open){CHECK(data[1]==0&&flags==3&&payload==1);sid=p[8];++opens;return 0;}
    CHECK(data[1]==sid);
    if(type==Start){CHECK(flags==3&&payload==0&&(port==1||port==2));return 0;}
    if(type==Resume){CHECK(flags==3&&payload==1);return 0;}
    if(type==Buffers){
      CHECK(payload==5&&p[0]==96);StreamWords b(p+8,p+24);CHECK((b[10]&0x200)&&!b[3]&&!b[4]&&!b[6]);
      if(b[10]&1){CHECK(flags==3);b[10]=1;reply({packet(Buffers,0,1,5,b)});return 0;}
      CHECK(flags==1);
      if(b[0]==Bitstream){
        CHECK(b[1]<2&&!inputPending[b[1]]&&b[7]&&b[7]<=vtcontract::auCapBytes());
        inputs[b[1]]=b;inputPending[b[1]]=true;++etbs;
        if(autoEbd)ebd(b[1]);if(etbs==1)psc();
      } else if(b[0]==Raw){CHECK(b[1]<64&&!rawPending[b[1]]&&b[7]==0);raws[b[1]]=b;rawPending[b[1]]=true;++ftbs;}
      else if(b[0]==Dpb){CHECK(b[1]<n);++dpbs;}
      return 0;
    }
    if(type==Drain){
      CHECK(flags==7&&port==1&&payload==0);++drains;
      reply({packet(Drain,1,1,0)});emptyLast();
      return 0;
    }
    if(type==Stop){CHECK(flags==7);++stops;reply({packet(Stop,1,port,0)});return 0;}
    if(type==Close){CHECK(flags==7&&port==0);++closes;reply({packet(Close,1,0,0)});return 0;}
    if(type==0x0300015b&&port==1){CHECK(p[8]==1&&payload==1&&etbs==0);++decodeOrderProperties;}
    if(type==Subscribe)CHECK(flags==3&&payload==11);
    else CHECK(type>0x03000000&&type<0x03ffffff&&flags==0);
    return 0;
  }
};
struct StreamFixture {
  StreamPeer peer;Layout layout;SelfTest<StreamPeer> tx;
  uint32_t sid=0x56361234;
  StreamFixture():tx(peer,layout) {CHECK(layout.init());tx.streaming=true;tx.checkGolden=false;tx.expectedPoc=0;tx.expectedProfile=2;tx.expectedLevel=4;tx.psc.poc=0;tx.psc.profile=2;tx.psc.level=4;}
  void pump() {CHECK(tx.pump()==0);}
  void releaseAll() {SelfTest<StreamPeer>::OutputFrame f;while(tx.popOutput(f))CHECK(tx.releaseOutput(f.index,f.token)==0);}
  void drain() {CHECK(tx.beginDrain()==0);pump();CHECK(tx.drainStatus()==1);}
  void close() {CHECK(tx.shutdown()==0);CHECK(peer.stops==2&&peer.closes==1&&tx.r.closed);}
};
// The G16 stream submit: the first IDR still enters through nativeInput (its 7 MiB slot bound), then TWO
// consecutive 1.4 MiB IDRs go through streamSubmit, the second only after the first's completion (EBD+FBD
// settled and the input slot freed), both succeeding where the c14t session died. 4 MiB + 1 is still refused,
// without mutating the session; with the arg off the narrow default refuses the same IDR as today.
static void streamSubmitGate() {
  const avcfixture::Stream stream(3840, 2160, 51);   // avc4k30-l51, the c14t stream's shape
  const Bytes au = avcfixture::lengthPrefixed({stream.sps, stream.pps, stream.idr(0, 1400000)});
  CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
  const Bytes over(vtcontract::kMaxAuBytesWide + 1, 0x65);   // refused on size before any walk
  piano_video_au_4m = 1;   // the arg on, as the c14t boots ran
  {
    StreamFixture f;
    CHECK(f.tx.nativeInput(f.sid, au.data(), uint32_t(au.size()), 59));
    CHECK(f.tx.transaction() == 0 && f.tx.rawStarted && f.peer.decodeOrderProperties == 1);
    f.peer.output(59);f.pump();
    SelfTest<StreamPeer>::OutputFrame frame;
    CHECK(f.tx.popOutput(frame) && frame.token == 59 && f.tx.releaseOutput(frame.index, frame.token) == 0);
    CHECK(f.tx.r.etb == 1 && f.tx.r.ebd == 1 && f.tx.r.decoded == 1 && !f.tx.ledger.inputOwned[0]);
    CHECK(f.tx.streamSubmit(au.data(), uint32_t(au.size()), 61) == 0);   // the c14t token 61: was stage 70 -22
    f.peer.output(61);f.pump();
    CHECK(f.tx.popOutput(frame) && frame.token == 61 && f.tx.releaseOutput(frame.index, frame.token) == 0);
    CHECK(f.tx.r.etb == 2 && f.tx.r.ebd == 2 && f.tx.r.decoded == 2 && !f.tx.ledger.inputOwned[0]);
    CHECK(f.tx.streamSubmit(au.data(), uint32_t(au.size()), 62) == 0);   // the second after the first's completion
    f.peer.output(62);f.pump();
    CHECK(f.tx.popOutput(frame) && frame.token == 62 && f.tx.releaseOutput(frame.index, frame.token) == 0);
    CHECK(f.tx.r.etb == 3 && f.tx.r.ebd == 3 && f.tx.r.decoded == 3 && !f.tx.ledger.pending);
    CHECK(f.tx.streamSubmit(over.data(), uint32_t(over.size()), 63) == -22);
    CHECK(f.tx.r.etb == 3 && !f.tx.r.error && !f.tx.ledger.pending);
    f.drain();f.close();
    CHECK(f.peer.etbs == 3 && f.tx.ledger.inputsEmpty() && f.tx.ledger.loansEmpty());
  }
  piano_video_au_4m = 0;   // the narrow default keeps today's refusal on the stream path
  {
    StreamFixture f;
    CHECK(f.tx.nativeInput(f.sid, kAccessUnit, sizeof kAccessUnit, 59));
    CHECK(f.tx.transaction() == 0);
    f.peer.output(59);f.pump();
    SelfTest<StreamPeer>::OutputFrame frame;
    CHECK(f.tx.popOutput(frame) && f.tx.releaseOutput(frame.index, frame.token) == 0);
    CHECK(f.tx.streamSubmit(au.data(), uint32_t(au.size()), 61) == -22);   // today's 1 MiB bound
    CHECK(f.tx.streamSubmit(over.data(), uint32_t(over.size()), 61) == -22);
    CHECK(f.tx.r.etb == 1 && !f.tx.r.error && !f.tx.ledger.pending);
    f.drain();f.close();
  }
}

int main() {
  CHECK(piano_video_au_4m == 0 && vtcontract::auCapBytes() == vtcontract::kMaxAuBytes);   // the default is today's path
  piano_video_au_4m = 1;
  CHECK(vtcontract::auCapBytes() == vtcontract::kMaxAuBytesWide);
  piano_video_au_4m = 0;
  avcCase();
  hevcCase();
  submitGate();
  streamSubmitGate();
  if (failures) { std::printf("PianoVideo G16 au-4m host FAIL (%d failures)\n", failures); return 1; }
  std::printf("PianoVideo G16 au-4m host PASS (%d checks)\n", checks);
  return 0;
}
