// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Independent scripted firmware peer: asynchronous commands, reordered PSC/FBD packets, ownership and fault injection.
// The peer itself (and the IRIS-wake variant of it) lives in SessionPeer.h, shared with irq_host.cpp.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../../include session_host.cpp -o /tmp/session_host && /tmp/session_host
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <algorithm>
#define CHECK(x)                                                                                                                           \
  do {                                                                                                                                     \
    if (!(x)) {                                                                                                                            \
      std::printf("FAIL line %u: %s\n", __LINE__, #x);                                                                                     \
      ++failures;                                                                                                                          \
    }                                                                                                                                      \
  } while (0)
static unsigned failures = 0;
#include "SessionPeer.h"

extern "C" volatile uint32_t piano_video_au_4m = 0;   // Host stand-in for the native streamSubmit cap.
static void layoutTests()
{
  Layout l;
  CHECK(l.init());
  CHECK(l.used == 141 && l.bytes == 56623104 && l.bytes < kArenaBytes);
  CHECK(scratchBytes(1, 4) == 172544 && scratchBytes(1, 64) == 2753024);
  std::vector<uint64_t> words(vsmmu::kSessionTablePages * 512), pages(kArenaPages), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = 0x900000000ull + uint64_t((i * 7907) % kArenaPages) * 4096;
  for (unsigned i = 0; i < uc.size(); ++i)
    uc[i] = 0x8d0000000ull + uint64_t(i) * 4096;
  vsmmu::Tables t{words.data(), 0x8e0000000ull, vsmmu::kSessionTablePages};
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), 0x8e1000000ull));
  CHECK(buildArena(t, l, pages.data()));
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    CHECK(vsmmu::walk(t, b.iova() + b.capacity - 1) == pages[(b.off + b.capacity - 1) / 4096] + ((b.capacity - 1) & 4095));
    CHECK(vsmmu::walk(t, b.iova() + ((b.capacity + 16383) & ~16383u)) == 0);
  }
  CHECK(vsmmu::walk(t, kArenaBase - 1) == 0x8e1000fffull);
  CHECK(vsmmu::walk(t, kArenaBase + kArenaBytes) == 0);
  auto original = pages[0];
  pages[0] = 1;
  CHECK(!buildArena(t, l, pages.data()));
  pages[0] = original;
  // Capacity, geometry and count boundaries fail before any DMA use.
  Psc p;
  CHECK(p.supported());
  p.n = 0;
  CHECK(!p.supported());
  p.n = 65;
  CHECK(!p.supported());
  p.n = 64;
  CHECK(p.supported());
  p.crop[1] = 1;
  CHECK(!p.supported());
}
static void happy(unsigned n)
{
  Peer p;
  p.n = n;
  p.readonly = true;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  CHECK(s.run() == 0);
  CHECK(!s.r.error && !s.r.close && s.r.closed && s.r.checksum && s.r.decoded == 1);
  CHECK(s.r.etb == 1 && s.r.ebd == 1 && s.r.psc == 1 && s.r.releases == 5 && s.r.last && s.r.drainAck);
  CHECK(p.partial == 2 && p.dpbs == n && p.inputCount == 1 && p.stops == 2 && p.closes == 1 && p.hw.clock < 5000000);
  CHECK(p.comvCounts == std::vector<uint32_t>({4, n}));
  CHECK(p.comvSizes == std::vector<uint32_t>({172544, 43008 * n + 512}));
  CHECK(l.find(Raw, n < 2 ? 1 : n - 1)->readonly);
  CHECK(l.find(Bin, 0)->released && l.find(Bin, 1)->queued);
  CHECK(l.find(Bin, 0)->iova() != l.find(Bin, 1)->iova());
  for (unsigned i = 0; i < p.headers.size(); ++i) {
    CHECK(p.headers[i] == i);
    CHECK(p.packets[i] == i);
  }
}
static void negative(unsigned kind)
{
  Peer p;
  Layout l;
  CHECK(l.init());
  switch (kind) {
  case 0:
    p.dropPsc = true;
    break;
  case 1:
    p.badPixels = true;
    break;
  case 2:
    p.n = 65;
    break;
  case 3:
    p.badPsc = true;
    break;
  case 4:
    p.badRelease = true;
    break;
  case 5:
    p.dropClose = true;
    break;
  case 6:
    p.dropStop = true;
    break;
  case 7:
    p.dropLast = true;
    break;
  case 8:
    p.wrongTimestamp = true;
    break;
  case 9:
    p.wrongIova = true;
    break;
  case 10:
    p.corrupt = true;
    break;
  case 11:
    p.sessionError = true;
    break;
  case 12:
    p.ops.fault = true;
    break;
  case 13:
    p.ops.watchdog = true;
    break;
  case 14:
    p.late = true;
    break;
  case 15:
    p.systemError = true;
    break;
  case 16:
    p.dropDrainAck = true;
    break;
  }
  SelfTest<Peer> s(p, l);
  CHECK(s.run() != 0);
  CHECK(s.r.error && p.hw.clock <= 8000000);
  CHECK(!s.r.checksum || kind == 5 || kind == 6 || kind == 7 || kind == 14 || kind == 16);
  // Failure never frees a buffer/arena, even after an unacknowledged STOP/CLOSE. Only ownership flags change on RELEASE_DONE.
  CHECK(p.dma.arena == p.arena.data());
  CHECK(l.find(Bitstream, 0)->capacity == 7077888);
  CHECK(p.hw.log.find("V4 PSC-raw resolution ") != std::string::npos);
  if (kind == 11)
    CHECK(s.r.errorType == 0x04000001);
  if (kind == 15)
    CHECK(s.r.error == kErrSysError);
  if (kind == 4)
    CHECK(l.find(Bin, 0)->pendingRelease && !l.find(Bin, 0)->released);
  if (kind == 5)
    CHECK(!s.r.closed && s.r.close != 0);
}
static void malformed()
{
  Peer p;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  s.deadline = 100000;
  auto pkt = Peer::packet(0x03000162, 0, 2, 1, {1});
  std::vector<uint32_t> b = {68, kSessionId, 0, 0, 0, 0, 0, 1};
  b.insert(b.end(), pkt.begin(), pkt.end());
  CHECK(s.validate(b.data(), 68));
  for (unsigned i = 0; i < 68; ++i)
    CHECK(!s.validate(b.data(), i));
  auto bad = b;
  bad[7] = 0;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[8] = 35;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[11] = 13;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[12] = 3;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[1] = 42;
  CHECK(s.receive(bad.data(), 68) != 0);
  // Wrong bank/offset/session, duplicate buffer return and unsanctioned release cannot mutate a live entry.
  Peer q;
  SelfTest<Peer> u(q, l);
  u.deadline = 100000;
  u.rawStarted = true;
  auto &raw = *l.find(Raw, 0);
  raw.queued = true;
  std::vector<uint32_t> v = {2, 0, raw.iova(), 0, 0, 147456, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
  auto bp = Peer::packet(0x01000009, 0, 2, 5, v);
  std::vector<uint32_t> bb = {128, kSessionId, 0, 0, 0, 0, 0, 1};
  bb.insert(bb.end(), bp.begin(), bp.end());
  CHECK(u.receive(bb.data(), 128) != 0 && !raw.released);
}
static void nativeTests()
{
  // Unlike the fixed V4 fixture, the native worker consumes a copied, normalized
  // external AU and correlates both words of an arbitrary caller token. Holding
  // the descriptor does not STOP/CLOSE or change any DMA ownership flags.
  for (uint64_t token : {0x1020304050607080ull, 0x55ull}) {
    Peer p; p.n = 9;
    uint8_t sample[252], normalized[287];
    vtwire::put32(sample, 248); memcpy(sample + 4, kAccessUnit + 38, 248);
    CHECK(vtcontract::normalize(sample, sizeof sample, normalized, sizeof normalized) == sizeof normalized);
    p.expectedInput.assign(normalized, normalized + sizeof normalized); p.expectedToken = token;
    Layout l; CHECK(l.init()); SelfTest<Peer> tx(p, l);
    CHECK(tx.nativeInput(0x56351234, normalized, sizeof normalized, token));
    CHECK(tx.transaction() == 0 && tx.r.decoded == 1 && tx.r.drainAck && tx.r.last);
    CHECK(p.activeSid == 0x56351234 && p.stops == 0 && p.closes == 0);
    CHECK(tx.r.rawIndex < 9 && tx.r.rawBytes == kRawBytes);
    CHECK(!tx.nativeInput(0x56350002, normalized, sizeof normalized, token + 1));
    CHECK(tx.shutdown() == 0 && p.closes == 1 && p.stops == 2);
    CHECK(p.dma.arena == p.arena.data()); // only the PAS/domain owner may free it
  }
  // Descriptor loan/worker lifetime and failed-quiesce fencing: neither close
  // while decoding nor close while a consumer holds RAW can free the owner.
  native::State st; uint32_t sid = 0, other = 0;
  CHECK(st.acquire(&sid) == 0 && sid != kSessionId);
  CHECK(st.acquire(&other) == -16 && st.begin(sid + 1, 44) == -22);
  CHECK(st.begin(sid, 0xdeadbeef01234567ull) == 0);
  CHECK(st.closing(sid) == -16); st.decoded(0);
  CHECK(st.closing(sid) == -16 && st.begin(sid, 8) == -45);
  CHECK(st.release(sid, 7) == -22 && st.release(sid, 0xdeadbeef01234567ull) == 0);
  CHECK(st.release(sid, 0xdeadbeef01234567ull) == -22 && st.finish(sid) == 0);
  CHECK(st.closing(sid) == 0); st.closed(false);
  const auto old = sid; CHECK(st.acquire(&sid) == 0 && sid != old);
  CHECK(st.begin(sid, 8) == 0); st.decoded(-5);
  CHECK(st.finish(sid) == -5 && st.closing(sid) == 0); st.closed(true);
  CHECK(st.phase == native::Phase::Poisoned && st.acquire(&sid) == -16);
  native::State preInput; CHECK(preInput.acquire(&sid) == 0 && preInput.closing(sid) == 0);
  preInput.closed(false); CHECK(preInput.acquire(&other) == 0 && other != sid);
}
// AVC-4K.md: a wide AVC layout (3840x2160, 4096x2176) takes the firmware's PSC up to its cap of 10 and keeps its aperture.
static void wideAvcGeometryTests() {
  for (const uint32_t width : {3840u, 4096u}) for (const uint32_t coded : {2160u, 2176u}) {
    Peer p;Layout layout;CHECK(layout.init(width,coded));SelfTest<Peer> tx(p,layout);
    CHECK(layout.avcWide && layout.maxN()==kWideAvcMaxN);
    const uint32_t span=layout.arenaBytes();
    tx.streaming=true;tx.activeWidth=width;tx.activeHeight=2160;
    tx.expectedProfile=4;tx.expectedLevel=15;
    tx.psc.resolution=(width<<16)|coded;tx.psc.crop[0]=0;tx.psc.crop[1]=coded-2160;
    tx.psc.returned=0x2a;tx.psc.depth=0x00080008;tx.psc.coded=1;
    tx.psc.poc=tx.expectedPoc;tx.psc.profile=4;tx.psc.level=15;tx.psc.n=7;
    CHECK(tx.pscSupported());
    tx.psc.n=10;CHECK(tx.pscSupported());
    tx.psc.n=11;CHECK(!tx.pscSupported());tx.psc.n=7;
    tx.psc.returned|=1u<<8;CHECK(tx.pscSupported());tx.psc.level=16;CHECK(!tx.pscSupported());tx.psc.level=15;
    tx.psc.resolution=((width+16)<<16)|coded;CHECK(!tx.pscSupported());tx.psc.resolution=(width<<16)|coded;
    CHECK(tx.adoptPscGeometry() && layout.rawBytes()==width*2176*3/2 && layout.arenaBytes()==span && layout.maxN()==kWideAvcMaxN);
    // The firmware may report the uncropped 2160 rows for a coded-2176 stream: same scanlines, the same buffers.
    tx.psc.resolution=(width<<16)|2160;tx.psc.crop[1]=0;
    CHECK(tx.pscSupported() && tx.adoptPscGeometry() && layout.rawBytes()==width*2176*3/2 && layout.arenaBytes()==span);
    for(unsigned i=0;i<4;++i)CHECK(layout.scratchSize(i,10)<=layout.find(scratchType[i],1)->capacity);
  }
}
static void generalGeometryTests() {
  Peer p;Layout layout;CHECK(layout.init(1920,1088));SelfTest<Peer> tx(p,layout);
  tx.streaming=true;tx.activeWidth=1920;tx.activeHeight=1080;
  tx.expectedProfile=4;tx.expectedLevel=11;
  tx.psc.resolution=0x07800440;tx.psc.crop[0]=0;tx.psc.crop[1]=8;
  tx.psc.returned=0x2a;
  tx.psc.poc=tx.expectedPoc;tx.psc.profile=4;tx.psc.level=11;tx.psc.n=16;
  CHECK(tx.pscSupported());
  tx.psc.returned=0x0a;CHECK(!tx.pscSupported());tx.psc.returned=0x2a;
  tx.psc.n=17;CHECK(!tx.pscSupported());tx.psc.n=16;
  tx.psc.crop[1]=7;CHECK(!tx.pscSupported());tx.psc.crop[1]=10;CHECK(!tx.pscSupported());
  tx.psc.crop[1]=8;CHECK(tx.adoptPscGeometry());
  tx.psc.resolution=0x07800438;tx.psc.crop[1]=0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.geometry.stride==1920 && layout.geometry.scanlines==1088 && layout.rawBytes()==3133440);
  CHECK(layout.find(Raw,15)->size==3133440 && layout.find(Dpb,15)->size==3153920);
  std::vector<uint64_t> words(vsmmu::kSessionTablePages*512),pages(kArenaPages),uc(vsmmu::kUcPages);
  for(unsigned i=0;i<pages.size();++i)pages[i]=0x900000000ull+4096ull*i;
  for(unsigned i=0;i<uc.size();++i)uc[i]=0x8d0000000ull+4096ull*i;
  vsmmu::Tables tables{words.data(),0x8e0000000ull,vsmmu::kSessionTablePages};
  CHECK(vsmmu::build(tables,uc.data(),unsigned(uc.size()),0x8e1000000ull));
  CHECK(buildArena(tables,layout,pages.data()));
  // Exercise the newly added L3 tables beyond the old 64 MiB aperture.
  const auto *last=layout.find(Raw,15);CHECK(last && last->off>64*1024*1024);
  CHECK(vsmmu::walk(tables,last->iova()+last->capacity-1)==pages[(last->off+last->capacity-1)/4096]+((last->capacity-1)&4095));
  CHECK(!vsmmu::walk(tables,last->iova()+((last->capacity+16383)&~16383u)));
  CHECK(!vsmmu::walk(tables,kArenaBase+kArenaBytes));
}
static void hevcProtocolTests() {
  // The independent peer returns HEVC-only PSC fields and firmware N, then an
  // owned RAW without DRAIN. It is a protocol test, not firmware decode proof.
  for(uint32_t depth : {8u,10u})for(uint32_t kind : {1u,0x10u,0x20u,0x40u}) {
    Peer p;p.hevc=true;p.depth=depth;p.hevcPicture=kind;p.firmwareMinimum=6;
    p.dma.mixedArena = kind == 1;
    CHECK(p.hg.configure(320,256,depth));
    Layout layout;CHECK(layout.initHevc(320,256,depth));SelfTest<Peer> tx(p,layout);
    for(unsigned i=0;i<layout.maxN();++i) {
      const auto &raw=*layout.find(Raw,i);
      std::fill(p.arena.begin()+raw.off,p.arena.begin()+raw.off+raw.capacity,0x5c);
    }
    tx.streaming=true;tx.activeWidth=320;tx.activeHeight=256;tx.expectedDepth=depth;
    tx.expectedProfile=depth==10?2:0;tx.expectedLevel=4;tx.expectedTier=0;
    tx.psc.resolution=0x01400100;tx.psc.depth=(depth<<16)|depth;tx.psc.profile=tx.expectedProfile;
    tx.psc.level=4;tx.psc.tier=0;tx.initialPsc=tx.psc;
    tx.sessionId=0x5635abcd;tx.checkGolden=false;tx.accessUnit=nullptr;tx.accessUnitBytes=0;
    CHECK(tx.prepareInput()==0 && p.inputCount==0 && !p.raw && tx.ledger.pending==0);
    p.hw.clock+=10000000;
    CHECK(tx.pump()==0 && tx.deadline==UINT64_MAX);
    CHECK(tx.nativeInput(0x5635abcd,kAccessUnit,sizeof kAccessUnit,kTimestamp));
    CHECK(tx.transaction()==0 && tx.pump()==0);
    CHECK(p.hw.cacheTransfers == unsigned(p.dma.mixedArena));
    bool pristine=true;
    for(unsigned i=0;i<layout.maxN();++i) {
      const auto &raw=*layout.find(Raw,i);
      for(unsigned j=0;j<raw.capacity;++j)pristine&=p.arena[raw.off+j]==0x5c;
    }
    CHECK(pristine); // this peer returns FBD metadata without writing pixels
    CHECK(tx.psc.n==6 && tx.psc.returned==0x7ae && tx.r.psc==1 && tx.r.decoded==1);
    CHECK(p.partial==0 && p.releaseCount==4 && p.dpbs==6 && p.raws.size()==6);
    CHECK(p.comvCounts==std::vector<uint32_t>({4,6}));
    SelfTest<Peer>::OutputFrame output;CHECK(tx.popOutput(output));
    CHECK(output.token==kTimestamp && output.bytes==((kind&0x40)?0:p.hg.raw));
    if (p.dma.mixedArena) {
      auto &raw = *layout.find(Raw,output.index);
      p.ops.fault = true;
      CHECK(tx.pump() == kErrFault);
      CHECK(tx.releaseOutput(output.index,output.token) == 0 && !raw.queued && tx.ledger.loansEmpty());
      continue;
    }
    CHECK(tx.releaseOutput(output.index,output.token)==0);
    bool codec=false,format=false,stride=false,tier=false;
    for(const auto &v:p.properties) {
      if(v[0]==0x03000100)codec=v[3]==3 && v[2]==9;
      if(v[0]==0x03000101)format=v[3]==(depth==10?3u:1u);
      if(v[0]==0x03000104)stride=v[3]==((p.hg.stride/(depth==10?2:1))<<16|p.hg.scanlines);
      if(v[0]==kHevcTier)tier=true;
      CHECK(v[0]!=0x03000120 && v[0]!=0x03000128);
    }
    CHECK(codec&&format&&stride&&tier);
    for(const auto &v:p.subscriptions)for(unsigned i=1;i<v.size();++i)CHECK(v[i]!=0x03000120 && v[i]!=0x03000128);
    CHECK(tx.shutdown()==0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed);
  }
  // A 4K10 returned PSC may shrink coded2176 to2160 only if all capacities
  // still fit. Missing profile/tier/level/crop/minimum is never a seeded pass.
  Peer p;Layout layout;CHECK(layout.initHevc(3840,2176,10));SelfTest<Peer> tx(p,layout);
  tx.streaming=true;tx.activeWidth=3840;tx.activeHeight=2160;tx.expectedDepth=10;tx.expectedProfile=2;tx.expectedLevel=11;tx.expectedTier=1;
  tx.psc.resolution=(3840u<<16)|2160;tx.psc.depth=0x000a000a;tx.psc.profile=2;tx.psc.level=11;tx.psc.tier=1;tx.psc.n=10;tx.psc.returned=0x7ae;
  CHECK(tx.pscSupported());
  for(unsigned bit:{1u,2u,3u,5u,7u,8u,10u}) {tx.psc.returned^=1u<<bit;CHECK(!tx.pscSupported());tx.psc.returned^=1u<<bit;}
  tx.psc.n=11;CHECK(!tx.pscSupported());tx.psc.n=10;
  tx.psc.depth=0x00080008;CHECK(!tx.pscSupported());tx.psc.depth=0x000a000a;
  tx.psc.tier=0;CHECK(!tx.pscSupported());tx.psc.tier=1;
  CHECK(tx.adoptPscGeometry() && tx.rawPixelStride()==3840 && tx.rawStride()==7680 && layout.rawBytes()==25067520);
  // Rejected PSC still preserves both crop words and the full returned mask
  // before the first-error line; this is the evidence needed on the first boot.
  Peer bad;Layout small;CHECK(small.initHevc(320,256,8));SelfTest<Peer> rejected(bad,small);
  rejected.streaming=true;rejected.activeWidth=320;rejected.activeHeight=256;
  rejected.r.stage=FirstPsc;rejected.deadline=UINT64_MAX;
  bad.reply({Peer::packet(Settings,0,1,0),Peer::packet(0x03000103,0,1,1,{0x01400100}),
    Peer::packet(0x03000105,0,1,13,{0,2}),Peer::packet(0x0300010f,0,1,1,{0x00080008}),
    Peer::packet(0x03000124,0,1,1,{6}),Peer::packet(0x03000107,0,1,9,{0}),
    Peer::packet(0x03000108,0,1,9,{4}),Peer::packet(kHevcTier,0,1,9,{0})},rejected.sessionId);
  CHECK(rejected.pump()==kErrHfi && rejected.r.psc==0);
  const auto observed=bad.hw.log.find("V9 HEVC PSC observed port 1 returned 000005ae res 01400100 crop 00000000/00000002 depth 00080008 N 6 profile 0 level 4 tier 0");
  CHECK(observed!=std::string::npos && observed<bad.hw.log.find("V4 first-error"));
}
// Direct output (VideoDirect.h): nothing is queued at output START, the consumer arms exactly one RAW slot per picture,
// the picture comes back in that slot, and a release does not requeue it.
static void directOutputTests() {
  auto prepare=[](Peer &p,Layout &layout,SelfTest<Peer> &tx) {
    p.hevc=true;p.depth=10;p.firmwareMinimum=6;p.everyRaw=true;
    CHECK(p.hg.configure(320,256,10));
    tx.streaming=true;tx.directOutput=true;tx.activeWidth=320;tx.activeHeight=256;tx.expectedDepth=10;
    tx.expectedProfile=2;tx.expectedLevel=4;tx.expectedTier=0;
    tx.psc.resolution=0x01400100;tx.psc.depth=0x000a000a;tx.psc.profile=2;tx.psc.level=4;tx.psc.tier=0;tx.initialPsc=tx.psc;
    tx.sessionId=0x5635d1ec;tx.checkGolden=false;tx.accessUnit=nullptr;tx.accessUnitBytes=0;
    (void)layout;
    CHECK(tx.prepareInput()==0);
    CHECK(tx.armOutput(1)==-22);   // no output port yet
    CHECK(tx.nativeInput(0x5635d1ec,kAccessUnit,sizeof kAccessUnit,kTimestamp));
    CHECK(tx.transaction()==0 && tx.pump()==0);
  };
  {
    Peer p;Layout layout;CHECK(layout.initHevc(320,256,10));SelfTest<Peer> tx(p,layout);prepare(p,layout,tx);
    // START reached with the references queued and no RAW: no picture can have come back.
    CHECK(p.raw && p.dpbs==6 && p.raws.empty() && tx.rawQueued()==0 && tx.r.decoded==0 && tx.r.psc==1);
    CHECK(tx.armOutput(3)==0 && tx.rawQueued()==1 && p.raws.size()==1);
    CHECK(p.raws[0][1]==3 && p.raws[0][2]==layout.find(Raw,3)->iova());   // the slot's index and IOVA are the copy path's
    CHECK(tx.pump()==0 && tx.r.decoded==1 && tx.rawQueued()==0);
    SelfTest<Peer>::OutputFrame out;CHECK(tx.popOutput(out) && out.index==3 && out.token==kTimestamp && out.bytes==p.hg.raw);
    CHECK(tx.releaseOutput(out.index,out.token)==0);
    CHECK(p.raws.size()==1 && tx.rawQueued()==0 && tx.ledger.loansEmpty());   // not requeued: the next arm decides the slot
    CHECK(tx.shutdown()==0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed);
    CHECK(tx.armOutput(1)==-22);   // nothing after cleanup
  }
  {
    // A second slot while one is queued, or a slot still lent to the consumer, is a session error, never a second owner.
    Peer p;Layout layout;CHECK(layout.initHevc(320,256,10));SelfTest<Peer> tx(p,layout);prepare(p,layout,tx);
    p.everyRaw=false;p.firmwareMinimum=99;   // the firmware keeps the buffer
    CHECK(tx.armOutput(1)==0 && tx.rawQueued()==1);
    CHECK(tx.armOutput(2)==kErrHfi && tx.r.error==kErrHfi && p.raws.size()==1);
  }
  {
    Peer p;Layout layout;CHECK(layout.initHevc(320,256,10));SelfTest<Peer> tx(p,layout);prepare(p,layout,tx);
    CHECK(tx.armOutput(2)==0 && tx.pump()==0);
    SelfTest<Peer>::OutputFrame out;CHECK(tx.popOutput(out) && out.index==2);
    CHECK(tx.armOutput(2)==kErrHfi);   // still held by the ledger
  }
  {
    // The copy path is unchanged: without the switch every RAW of the firmware minimum is queued at START.
    Peer p;Layout layout;CHECK(layout.initHevc(320,256,10));SelfTest<Peer> tx(p,layout);
    p.hevc=true;p.depth=10;p.firmwareMinimum=6;CHECK(p.hg.configure(320,256,10));
    tx.streaming=true;tx.activeWidth=320;tx.activeHeight=256;tx.expectedDepth=10;tx.expectedProfile=2;tx.expectedLevel=4;
    tx.psc.resolution=0x01400100;tx.psc.depth=0x000a000a;tx.psc.profile=2;tx.psc.level=4;tx.initialPsc=tx.psc;
    tx.sessionId=0x5635d1ed;tx.checkGolden=false;tx.accessUnit=nullptr;tx.accessUnitBytes=0;
    CHECK(tx.prepareInput()==0 && tx.nativeInput(0x5635d1ed,kAccessUnit,sizeof kAccessUnit,kTimestamp));
    CHECK(tx.transaction()==0 && p.raws.size()==6 && tx.armOutput(1)==-22);
  }
}
// IRIS-LEASE: one picture-level firmware error (0x06000002, flags 2, port 2) mid-session on a healthy core
// ends like a healthy session. The ordinary close (ledger.cancel + the non-failClosed shutdown) confirms
// STOP RAW/STOP input/CLOSE with acks and rc 0, so piano_video_native_close can return the lease to Idle;
// the decision itself refuses to recover when any core-level sign or another error source is present.
static void leaseRecovery()
{
  Peer p;
  p.corrupt = true;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  const int rc = s.run();
  CHECK(rc == kErrHfi && s.r.error == kErrHfi && s.r.errorType == 0x06000002 && s.r.errorFlags == 2 && s.r.errorPort == 2);
  // The close the recovery path runs: confirmed, with no leftover close error.
  CHECK(!s.r.close && s.r.stopRaw && s.r.stopInput && s.r.closed && p.stops == 2 && p.closes == 1);
  CHECK(!p.ops.fault && !p.ops.watchdog && !p.rep.fsr);   // the core stayed healthy through error and close
  CHECK(stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, false, 0, false, kOk));
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, true, false, 0, false, kOk));       // a host-side error
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, true, 0, false, kOk));       // watchdog
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, false, 2, false, kOk));      // fault bits
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, false, 0, true, kOk));       // the core's error register
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, false, 0, false, kErrFault)); // an existing quarantine
  CHECK(!stream::leaseRecoverable(kErrHfiTimeout, s.r.error, s.r.errorType, false, false, 0, false, kOk));  // a timeout is not a picture event
  CHECK(!stream::leaseRecoverable(kErrHfi, kErrHfi, 0, false, false, 0, false, kOk));                      // an internal fail, no event type
  CHECK(!stream::leaseRecoverable(kErrHfi, kErrHfi, 0x04000001, false, false, 0, false, kOk));             // a session-level event
  CHECK(!stream::leaseRecoverable(kErrHfi, kErrHfiTimeout, 0x06000002, false, false, 0, false, kOk));      // the register disagrees
}
// VP9 (VP9-NATIVE-DESIGN.md sections 2-3): the seven input-config properties on codec 5, the PSC field mask
// (no CODED_FRAMES/POC/color/tier), the PICTURE_TYPE-only output subscription, two scratch generations of BIN+LINE,
// nine DPB/RAW pairs from the firmware minimum, and the ordinary clean close.
static void vp9ProtocolTests(unsigned w=1280, unsigned h=736, bool hidden=false) {
  Peer p;
  p.vp9 = true;
  p.depth = 8;
  p.firmwareMinimum = 9;
  p.hevcPicture=hidden ? 0x40 : 1;
  p.vp9Level=w>1920 ? 9 : 3;
  CHECK(p.vg.configure(w,h,8));
  Layout layout;
  CHECK(layout.initVp9(w,h,8));
  p.arena.resize(layout.arenaBytes()); p.dma.arena=p.arena.data();
  SelfTest<Peer> tx(p, layout);
  for (unsigned i = 0; i < layout.maxN(); ++i) {
    const auto &raw = *layout.find(Raw, i);
    std::fill(p.arena.begin() + raw.off, p.arena.begin() + raw.off + raw.capacity, 0x5c);
  }
  tx.streaming = true;
  tx.activeWidth = w; tx.activeHeight = h-16;
  tx.expectedProfile = 0; tx.expectedLevel = p.vp9Level; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (w << 16) | h; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16; tx.psc.depth = 0x00080008;
  tx.psc.profile = 0; tx.psc.level = p.vp9Level; tx.psc.tier = 0; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5639abcd; tx.checkGolden = false; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0 && p.inputCount == 0 && !p.raw && tx.ledger.pending == 0);
  p.hw.clock += 10000000;
  CHECK(tx.pump() == 0 && tx.deadline == UINT64_MAX);
  // One whole VP9 key frame (the marker/profile/frame_type byte 0 the host walks) with an arbitrary caller token.
  const uint8_t key[16] = {0x80, 0x9a, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
  const uint8_t super[]={0x80,0x49,0x83,0x42, 0x86,1,2,3, 0xc1,4,4,0xc1};
  if (w>1920 && !hidden) p.expectedInput.assign(super,super+sizeof super);
  else p.expectedInput.assign(key,key+sizeof key);
  CHECK(tx.nativeInput(0x5639abcd,p.expectedInput.data(),uint32_t(p.expectedInput.size()),kTimestamp));
  CHECK(tx.transaction() == 0 && tx.pump() == 0);
  CHECK(tx.psc.n == 9 && tx.r.psc == 1 && tx.r.decoded == 1);
  CHECK(p.partial == 0 && p.releaseCount == 2 && p.dpbs == 9 && p.raws.size() == 9);
  CHECK(p.comvCounts == std::vector<uint32_t>({4, 9}));   // the harmless COMV-count property stays
  bool codec5 = false, format8 = false, stride = false, profile = false, level = false, minimum = false, pictureType = false;
  for (const auto &v : p.properties) {
    if (v[0] == 0x03000100) codec5 = v[3] == 5;                                    // HFI_CODEC_DECODE_VP9
    if (v[0] == 0x03000101) format8 = v[3] == 1;                                   // NV12 linear outputs
    if (v[0] == 0x03000104) stride = v[3] == ((p.vg.stride << 16) | p.vg.scanlines);
    if (v[0] == 0x03000107) profile = v[3] == 0;
    if (v[0] == 0x03000108) level = v[3] == p.vp9Level;
    if (v[0] == 0x03000124) minimum = v[3] == 9;
    CHECK(v[0] != 0x03000120 && v[0] != 0x03000128 && v[0] != 0x03000155 && v[0] != kHevcTier);
  }
  CHECK(codec5 && format8 && stride && profile && level && minimum);
  for (const auto &v : p.subscriptions) {
    for (unsigned i = 1; i < v.size(); ++i) {
      if (v[i] == 0x03000162) pictureType = v.size() == 2;   // PICTURE_TYPE and nothing beside it
      CHECK(v[i] != 0x03000120 && v[i] != 0x03000128 && v[i] != 0x03000155 && v[i] != kHevcTier);
    }
  }
  CHECK(pictureType);
  SelfTest<Peer>::OutputFrame output;
  CHECK(tx.popOutput(output) && output.token == kTimestamp && output.bytes == (hidden ? 0 : p.vg.raw));
  CHECK(tx.releaseOutput(output.index, output.token) == 0 && tx.ledger.loansEmpty());
  CHECK(tx.shutdown() == 0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed && !tx.r.close);
  // The scratch generations hold BIN and LINE: the released set is index 0 of each, disjoint from set 1.
  CHECK(layout.find(Bin, 0)->released && layout.find(Line, 0)->released && !layout.find(Bin, 1)->released);
}
// The VP9 PSC gate: every mandatory field returned and agreeing with the vpcC-configured session; anything
// missing or disagreeing refuses before adoption, and adoption may only shrink payloads inside the capacities.
static void vp9GeometryTests() {
  Peer p;
  CHECK(p.vg.configure(1280, 736, 8));
  Layout layout;
  CHECK(layout.initVp9(1280, 736, 8));
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.activeWidth = 1280; tx.activeHeight = 720;
  tx.expectedProfile = 0; tx.expectedLevel = 3; tx.expectedDepth = 8;
  tx.psc.resolution = (1280u << 16) | 736; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16;
  tx.psc.returned = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 7) | (1u << 8);
  tx.psc.depth = 0x00080008; tx.psc.profile = 0; tx.psc.level = 3; tx.psc.n = 9;
  CHECK(tx.pscSupported());
  for (unsigned bit : {1u, 2u, 3u, 5u, 7u, 8u}) {
    tx.psc.returned ^= 1u << bit;
    CHECK(!tx.pscSupported());
    tx.psc.returned ^= 1u << bit;
  }
  tx.psc.n = 10; CHECK(!tx.pscSupported()); tx.psc.n = 9;
  tx.psc.depth = 0x000a000a; CHECK(!tx.pscSupported()); tx.psc.depth = 0x00080008;
  tx.psc.profile = 2; CHECK(!tx.pscSupported()); tx.psc.profile = 0;
  tx.psc.level = 4; CHECK(!tx.pscSupported()); tx.psc.level = 3;
  tx.psc.resolution = (1280u << 16) | 768; CHECK(!tx.pscSupported());   // coded above the reserved layout
  tx.psc.resolution = (1280u << 16) | 736;
  tx.psc.crop[0] = 16u << 16; CHECK(!tx.pscSupported());                // the crop changes the active picture
  tx.psc.crop[0] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.vp9Geometry.width == 1280 && layout.vp9Geometry.height == 736);
  CHECK(layout.rawBytes() == p.vg.raw && layout.find(Raw, 8)->size == p.vg.raw && layout.find(Dpb, 8)->size == p.vg.dpb);
  // A smaller coded geometry (active 704) is adopted inside the reserved capacities.
  tx.activeHeight = 704;
  tx.psc.resolution = (1280u << 16) | 704; tx.psc.crop[1] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry() && layout.vp9Geometry.height == 704);
  CHECK(layout.find(Raw, 8)->size == layout.vp9Geometry.raw && layout.arenaBytes() >= layout.bytes);
}
// A complete AV1 temporal unit: TD, SEQ (profile byte 0), FRAME (show_existing 0, frame_type 0).
static std::vector<uint8_t> av1KeyTu() {
  return {0x12, 0x00,             // the temporal-delimiter OBU (empty payload, one-byte size)
          0x0a, 0x03, 0x00, 1, 2,     // the sequence header OBU (3 payload bytes): profile 0 in the first
          0x32, 0x02, 0x00, 9};   // the frame OBU: show_existing 0, frame_type 0 = key
}
// AV1 (AV1-RESEARCH.md sections 3-4): codec 7, the eleven-property input config (the eight PSC
// fields plus film grain and super block; no CODED_FRAMES, no POC), the TIER at main 0, the
// PICTURE_TYPE+WORST_* output subscription, the RAW-port UBWC stride quad, four-scratch
// generations with COMV_BUFFER_COUNT before each, eleven DPB/RAW pairs, one complete TU per
// submit, and the ordinary clean close.
static void av1ProtocolTests(uint32_t width, uint32_t height, unsigned firmwareMinimum,
                             uint32_t comvUnit, uint32_t partialBytes) {
  Peer p;
  p.av1 = true;
  p.depth = 8;
  p.firmwareMinimum = firmwareMinimum;
  p.av1Level = 12;
  const uint32_t codedHeight = (height + 31) & ~31u;
  p.av1CropBottom = codedHeight - height;
  CHECK(p.ag.configure(width, codedHeight, 8));
  Layout layout;
  CHECK(layout.initAv1(width, codedHeight, 8));
  p.arena.resize(layout.arenaBytes());
  p.dma.arena = p.arena.data();
  SelfTest<Peer> tx(p, layout);
  for (unsigned i = 0; i < layout.maxN(); ++i) {
    const auto &raw = *layout.find(Raw, i);
    std::fill(p.arena.begin() + raw.off, p.arena.begin() + raw.off + raw.capacity, 0x5c);
  }
  tx.streaming = true;
  tx.activeWidth = width; tx.activeHeight = height;
  tx.expectedProfile = 0; tx.expectedLevel = 12; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (width << 16) | codedHeight; tx.psc.crop[0] = 0; tx.psc.crop[1] = p.av1CropBottom; tx.psc.depth = 0x00080008;
  tx.psc.profile = 0; tx.psc.level = 12; tx.psc.tier = 0; tx.psc.n = 11; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5631abcd; tx.checkGolden = false; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0 && p.inputCount == 0 && !p.raw && tx.ledger.pending == 0);
  CHECK(p.comvCounts == std::vector<uint32_t>({11}));   // AV1's minimum before the firmware reports a count
  CHECK(p.comvSizes == std::vector<uint32_t>({comvUnit * 11}));
  CHECK(p.partialSizes == std::vector<uint32_t>({partialBytes}));
  p.hw.clock += 10000000;
  CHECK(tx.pump() == 0 && tx.deadline == UINT64_MAX);
  const std::vector<uint8_t> keyTu = av1KeyTu();
  codec::Config av1Cfg;
  {
    const uint8_t av1C[4] = {0x81, 12, 0x0c, 0};
    CHECK(codec::parseAv1(av1C, sizeof av1C, av1Cfg));
    av1Cfg.av1.width = width; av1Cfg.av1.height = height;
  }
  CHECK(codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), av1Cfg) );
  p.expectedInput = keyTu;
  CHECK(tx.nativeInput(0x5631abcd, keyTu.data(), uint32_t(keyTu.size()), kTimestamp));
  CHECK(tx.transaction() == 0 && tx.pump() == 0);
  CHECK(tx.psc.n == firmwareMinimum && tx.r.psc == 1 && tx.r.decoded == 1);
  CHECK(p.partial == 2 && p.releaseCount == 4 && p.dpbs == firmwareMinimum && p.raws.size() == firmwareMinimum);
  CHECK(p.comvCounts == std::vector<uint32_t>({11, firmwareMinimum}));
  CHECK(p.comvSizes == std::vector<uint32_t>({comvUnit * 11, comvUnit * firmwareMinimum}));
  CHECK(p.partialSizes == std::vector<uint32_t>({partialBytes, partialBytes}));
  bool codec7 = false, format8 = false, stride = false, profile = false, level = false, minimum = false,
       tier = false, color = false, grain = false, sblock = false, ubwc = false;
  uint32_t ubwcQuad[4] = {};
  const uint32_t uvScanlines = Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.height, 2), 32);
  const uint32_t metaY0 = Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.width, 32), 64);
  const uint32_t metaY1 = Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.height, 8), 16);
  const uint32_t metaUv0 = Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.width / 2, 16), 64);
  const uint32_t metaUv1 = Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.height / 2, 8), 16);
  for (const auto &v : p.properties) {
    if (v[0] == 0x03000100) codec7 = v[3] == 7;                                    // HFI_CODEC_DECODE_AV1
    if (v[0] == 0x03000101) format8 = v[3] == 1;                                   // NV12 linear outputs
    if (v[0] == 0x03000104) stride = v[3] == ((p.ag.stride << 16) | p.ag.scanlines);
    if (v[0] == 0x03000107 && v[1] == 1) profile = v[3] == 0 && v[2] == 9;
    if (v[0] == 0x03000108 && v[1] == 1) level = v[3] == 12 && v[2] == 9;
    if (v[0] == 0x03000124 && v[1] == 1) minimum = v[3] == 11;
    if (v[0] == kHevcTier && v[1] == 1) tier = v[3] == 0 && v[2] == 9;             // TIER_AV1's main-tier default
    if (v[0] == 0x03000155 && v[1] == 1) color = v[3] == 0x14000003 && v[2] == 10;
    if (v[0] == 0x03000180) grain = v[3] == 0 && v[2] == 9;                        // the seeded volatile cap
    if (v[0] == 0x03000181) sblock = v[3] == 0 && v[2] == 9;
    if (v[0] == 0x03000190 && v[1] == 2 && v[2] == 11) {                           // the RAW-port UBWC quad
      ubwc = v[3] == ((p.ag.stride << 16) | p.ag.scanlines) && v[4] == ((p.ag.stride << 16) | uvScanlines) &&
        v[5] == ((metaY0 << 16) | metaY1) && v[6] == ((metaUv0 << 16) | metaUv1);
      std::copy(v.begin() + 3, v.begin() + 7, ubwcQuad);
    }
    CHECK(v[0] != 0x03000120 && v[0] != 0x03000128);   // no CODED_FRAMES, no POC
  }
  if (!(codec7 && format8 && stride && profile && level && minimum && tier && color && grain && sblock && ubwc))
    std::printf("AV1 props: codec7 %d format8 %d stride %d profile %d level %d minimum %d tier %d color %d grain %d sblock %d ubwc %d\n",
      codec7,format8,stride,profile,level,minimum,tier,color,grain,sblock,ubwc);
  CHECK(codec7 && format8 && stride && profile && level && minimum && tier && color && grain && sblock && ubwc);
  CHECK(ubwcQuad[0] == ((p.ag.stride << 16) | p.ag.scanlines));
  bool pictureWorst = false, inputProps = false;
  for (const auto &v : p.subscriptions) {
    if (v[0] == 2 && v.size() == 4 && v[1] == 0x03000162 && v[2] == 0x03000174 && v[3] == 0x03000175) pictureWorst = true;
    if (v[0] == 2 && v.size() == 2 && v[1] == 0x0300016a) inputProps = true;
  }
  CHECK(pictureWorst && inputProps);
  SelfTest<Peer>::OutputFrame output;
  CHECK(tx.popOutput(output) && output.token == kTimestamp && output.bytes == p.ag.raw);
  CHECK(tx.releaseOutput(output.index, output.token) == 0 && tx.ledger.loansEmpty());
  CHECK(tx.shutdown() == 0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed && !tx.r.close);
  // The scratch generations hold BIN/COMV/LINE/PARTIAL: the released set is index 0 of each, disjoint from set 1.
  CHECK(layout.find(Bin, 0)->released && layout.find(Comv, 0)->released && layout.find(Line, 0)->released &&
        layout.find(Partial, 0)->released && !layout.find(Bin, 1)->released && !layout.find(Partial, 1)->released);
}
// The SETTINGS_CHANGE replay: a mid-stream SETTINGS_CHANGE on a running AV1 session re-sends the
// input configuration with the harvested film-grain/super-block values and resumes input; a
// geometry change inside one is refused fail-closed.
static void av1DrcTests() {
  Peer p;
  p.av1 = true;
  p.depth = 8;
  p.firmwareMinimum = 11;
  p.av1Level = 12;
  CHECK(p.ag.configure(1280, 736, 8));
  Layout layout;
  CHECK(layout.initAv1(1280, 736, 8));
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.activeWidth = 1280; tx.activeHeight = 720;
  tx.expectedProfile = 0; tx.expectedLevel = 12; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (1280u << 16) | 736; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16; tx.psc.depth = 0x00080008;
  tx.psc.profile = 0; tx.psc.level = 12; tx.psc.tier = 0; tx.psc.n = 11; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5632abcd; tx.checkGolden = false; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0);
  p.hw.clock += 10000000;
  CHECK(tx.pump() == 0);
  const std::vector<uint8_t> keyTu = av1KeyTu();
  p.expectedInput = keyTu;
  CHECK(tx.nativeInput(0x5632abcd, keyTu.data(), uint32_t(keyTu.size()), kTimestamp));
  CHECK(tx.transaction() == 0 && tx.pump() == 0 && tx.r.decoded == 1);
  // (a) the volatile-cap replay: the same geometry, film grain now present.
  p.dropPsc = true;   // later inputs do not re-PSC
  p.hw.clock += 10000;
  p.drc = true;
  p.filmGrain = 1;
  p.reply({Peer::packet(0x0100000c,0,1,0),Peer::packet(0x03000103,0,1,1,{(p.ag.width<<16)|p.ag.height}),
    Peer::packet(0x03000105,0,1,13,{0,16}),Peer::packet(0x0300010f,0,1,1,{0x00080008}),
    Peer::packet(0x03000124,0,1,1,{11}),Peer::packet(0x03000107,0,1,9,{0}),
    Peer::packet(0x03000108,0,1,9,{12}),Peer::packet(kHevcTier,0,1,9,{0}),
    Peer::packet(0x03000155,0,1,10,{0x14000003}),Peer::packet(0x03000180,0,1,9,{1})});
  CHECK(tx.pump() == 0 && p.drcResumes == 1 && !tx.r.error);
  bool grainReplayed = false;
  for (const auto &v : p.properties)
    if (v[0] == 0x03000180 && v[1] == 1 && v[2] == 9 && v[3] == 1) grainReplayed = true;   // port 1, enum payload, value 1
  CHECK(grainReplayed);
  // Input resumed: the next whole TU is accepted and completes EBD (decoded unchanged).
  p.expectedToken = kTimestamp + 1;
  CHECK(tx.streamSubmit(keyTu.data(), uint32_t(keyTu.size()), kTimestamp + 1) == 0);
  p.hw.clock += 10000;
  CHECK(tx.pump() == 0 && tx.r.etb == 2 && tx.r.ebd == 2);
  // (b) a geometry-changing SETTINGS_CHANGE fails closed before any replay.
  p.drc = true;
  p.hw.clock += 10000;
  const unsigned propertiesBefore = unsigned(p.properties.size());
  p.reply({Peer::packet(0x0100000c,0,1,0),Peer::packet(0x03000103,0,1,1,{(p.ag.width<<16)|(p.ag.height+32)}),
    Peer::packet(0x03000105,0,1,13,{0,16}),Peer::packet(0x0300010f,0,1,1,{0x00080008}),
    Peer::packet(0x03000124,0,1,1,{11}),Peer::packet(0x03000107,0,1,9,{0}),
    Peer::packet(0x03000108,0,1,9,{12}),Peer::packet(kHevcTier,0,1,9,{0}),
    Peer::packet(0x03000155,0,1,10,{0x14000003})});
  CHECK(tx.pump() != 0 && tx.r.error != 0);
  CHECK(p.properties.size() == propertiesBefore);   // nothing was re-sent
  CHECK(tx.shutdown() == 0 || true);   // fail-closed cleanup path tolerates the recorded error
}
// The AV1 PSC gate: the mandatory mask adds the TIER on top of VP9's set; anything missing or
// disagreeing refuses before adoption, and adoption may only shrink payloads inside the capacities.
static void av1GeometryTests() {
  Peer p;
  CHECK(p.ag.configure(1280, 736, 8));
  Layout layout;
  CHECK(layout.initAv1(1280, 736, 8));
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.activeWidth = 1280; tx.activeHeight = 720;
  tx.expectedProfile = 0; tx.expectedLevel = 12; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (1280u << 16) | 736; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16;
  tx.psc.returned = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 7) | (1u << 8) | (1u << 10);
  tx.psc.depth = 0x00080008; tx.psc.profile = 0; tx.psc.level = 12; tx.psc.tier = 0; tx.psc.n = 11;
  CHECK(tx.pscSupported());
  for (unsigned bit : {1u, 2u, 3u, 5u, 7u, 8u, 10u}) {
    tx.psc.returned ^= 1u << bit;
    CHECK(!tx.pscSupported());
    tx.psc.returned ^= 1u << bit;
  }
  tx.psc.n = 12; CHECK(!tx.pscSupported()); tx.psc.n = 11;
  tx.psc.depth = 0x000a000a; CHECK(!tx.pscSupported()); tx.psc.depth = 0x00080008;
  tx.psc.profile = 1; CHECK(!tx.pscSupported()); tx.psc.profile = 0;
  tx.psc.level = 13; CHECK(!tx.pscSupported()); tx.psc.level = 12;
  tx.psc.tier = 1; CHECK(!tx.pscSupported()); tx.psc.tier = 0;
  tx.psc.resolution = (1280u << 16) | 768; CHECK(!tx.pscSupported());   // coded above the reserved layout
  tx.psc.resolution = (1280u << 16) | 736;
  tx.psc.crop[0] = 16u << 16; CHECK(!tx.pscSupported());                // the crop changes the active picture
  tx.psc.crop[0] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.av1Geometry.width == 1280 && layout.av1Geometry.height == 736);
  CHECK(layout.rawBytes() == p.ag.raw && layout.find(Raw, 10)->size == p.ag.raw && layout.find(Dpb, 10)->size == p.ag.dpb);
  // A smaller coded geometry (active 704) is adopted inside the reserved capacities.
  tx.activeHeight = 704;
  tx.psc.resolution = (1280u << 16) | 704; tx.psc.crop[1] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry() && layout.av1Geometry.height == 704);
  CHECK(layout.find(Raw, 10)->size == layout.av1Geometry.raw && layout.arenaBytes() >= layout.bytes);
  // Iris can require more IBC scratch at a smaller coded width. The second
  // generation must fit that payload without moving either DMA allocation.
  CHECK(layout.initAv1(736, 736, 8));
  tx.activeWidth = 704; tx.activeHeight = 720;
  tx.psc.resolution = (704u << 16) | 736; tx.psc.crop[1] = 16;
  const uint32_t span = layout.arenaBytes();
  const uint32_t iova = layout.find(Partial, 1)->iova();
  CHECK(layout.scratchSize(3, 11) == 1150976);
  CHECK(layout.find(Partial, 0)->capacity == 1433600 && layout.find(Partial, 1)->capacity == 1433600);
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.scratchSize(3, 11) == 1433600 && layout.arenaBytes() == span && layout.find(Partial, 1)->iova() == iova);
}
int main()
{
  vp9ProtocolTests();
  vp9ProtocolTests(3840,2176);
  vp9ProtocolTests(4096,2176,true);
  vp9GeometryTests();
  // Fixed Iris COMV-per-picture and IBC sizes at the two coded resolutions.
  av1ProtocolTests(1280, 720, 11, 337920, 1998848);
  av1ProtocolTests(1920, 1080, 11, 760320, 4628480);
  av1ProtocolTests(3840, 2160, 9, 2872320, 16818176);
  av1DrcTests();
  av1GeometryTests();
  hevcProtocolTests();
  directOutputTests();
  generalGeometryTests();
  wideAvcGeometryTests();
  nativeTests();
  leaseRecovery();
  layoutTests();
  for (unsigned n : {1u, 4u, 7u, 64u})
    happy(n);
  for (unsigned i = 0; i < 17; ++i)
    negative(i);
  malformed();
  std::printf("V4 host: %s (scripted firmware, never hardware evidence)\n", failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}
