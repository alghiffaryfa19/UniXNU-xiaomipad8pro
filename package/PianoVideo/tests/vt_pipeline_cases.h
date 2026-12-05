// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by the production-worker harness. Drive real PV start/ingress/worker
// paths; only the DMA peer and guest are scripted.
static constexpr const char *pipelineScenarios[]={
  "window","copy","direct","same-surface","fault","invalidate","loan-flush","close","armed-close",
  "bad-ack","slow-sync","park","webkit","reordered-fbd","throughput"
};
template<class F> static void awaitPipeline(F ready){
  const auto until=std::chrono::steady_clock::now()+std::chrono::milliseconds(650);
  while(!ready()){
    assert(std::chrono::steady_clock::now()<until);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}
static void pipelineCase(const char *scenario){
  const auto is=[&](const char *name){return !std::strcmp(scenario,name);};
  const bool webkit=is("webkit"),direct=is("direct")||is("fault")||is("close")||is("armed-close");
  if(is("slow-sync"))testClockMs=10000;
  const uint32_t originalPark=piano_video_vt_park_ms;
  Harness h(false,webkit?vtclient::Identity{vtclient::Kind::WebKitGpu,true}:vtclient::Identity{});
  native.reset();native.direct=direct;native.plan=0;native.copyImages=!direct;native.submitLimit=100;
  IOMemoryDescriptor::allowInOut=true;
  {
    std::lock_guard<std::mutex> l(lookup.mutex);
    lookup.proceed=true;lookup.locked=false;
    lookup.held=lookup.released=lookup.invalidated=lookup.locks=lookup.unlocks=lookup.closed=0;
  }
  wideHeld=webkit;
  const hevcfixture::Fixture hevc(8,true,320,240);
  assert(!h.createDecoder(webkit?cc("hvc1"):cc("avc1")));
  assert(!(webkit?h.startAvc(320,240,hevc.hvcc.data(),unsigned(hevc.hvcc.size()),true):h.startDecoder()));
  auto *s=h.session();
  assert(s&&s->workerRunning);
  auto *surfaces=new TestSurface;surfaces->pooled=true;
  IOLockLock(s->lock);s->surfaces=surfaces;s->surfaceOpens=1;IOLockUnlock(s->lock);
  assert(h.messages.size()==3&&replyStatus(h)==0);h.messages.clear();
  h.distinctSurfaces=!is("same-surface");h.holdAck=true;
  const auto hevcAU=avcfixture::lengthPrefixed({hevc.slice()});
  auto submit=[&](unsigned i,unsigned flags){
    return webkit?h.submitLargeFrame(s->uuid,h.token(i),i,hevcAU,flags):h.submitFrame(s->uuid,h.token(i),i,flags);
  };

  // Window and teardown exercise synchronous callers. The delivery regressions
  // use existing async credits so they fail independently on the serial parent.
  const bool synchronous=is("window")||is("slow-sync")||is("invalidate")||is("close")||webkit;
  // Hold the first FBD when testing firmware ordering. Both tokens must be in
  // hardware before the peer deliberately reports the second one first.
  if(is("reordered-fbd"))native.copyImages=false;
  for(unsigned i=1;i<=5;++i)assert(!submit(i,synchronous?0:1));
  {
    std::lock_guard<std::mutex> lock(h.queueMutex);
    unsigned successes=0;
    for(const auto &message:h.messages){
      Header head;assert(header(message.data(),unsigned(message.size()),head));
      if(head.type!=cc("dfrm"))continue;
      int32_t value=-1;assert(paramS32(message.data(),unsigned(message.size()),cc(",err"),value)&&!value);
      Param info;assert(param(message.data(),unsigned(message.size()),cc(",inf"),info)&&be32(info.value)==1);
      ++successes;
    }
    assert(successes==4); // before the guest has serviced any host request
  }
  if(is("reordered-fbd")){
    awaitPipeline([&]{return native.submits>=4;});
    // Install the fault on the worker at its next native poll.
    // Its shim delivers lastSubmit rather than the oldest live token.
    h.invalidating=true;h.holdAck=false;native.drop=true;
    while(h.errors+h.originalErrors<5)h.pump();
    h.workerThread.join();assert(s->firstError&&native.closes==1&&!native.loans&&h.originalErrors==1);
    assert(h.emitOrder.size()==4);
    for(unsigned i=0;i<4;++i)assert(h.emitOrder[i]==h.token(i+1));
  }else{
    // Leave the guest ACK for picture one pending. Publication credit five
    // must stay held, yet output two must reach Dbuf (and copy or direct arm).
    while(h.images==0)h.pump();
    assert(h.admissions==4&&h.images==1&&h.emitOrder[0]==h.token(1));
    const Header first=h.lastImageAck;
    h.requestType(cc("dfin"),350);
    if(is("armed-close"))native.hold=true;
    if(is("loan-flush")){
      // Keep N+1's RAW loan *and* its unanswered Dbuf across invalidate.
      Header stale{};
      awaitPipeline([&]{
        std::lock_guard<std::mutex> lock(h.queueMutex);
        if(h.messages.empty())return false;
        const auto &b=h.messages.front();
        assert(header(b.data(),unsigned(b.size()),stale)&&stale.type==cc("Dbuf"));
        h.messages.pop_front();return true;
      });
      assert(native.loans==1);
      h.invalidating=true;h.requestType(cc("dinv"),351);
      awaitPipeline([&]{return native.closes==1;});
      assert(h.acknowledge(stale,kDecodeError)==-1);
    }else awaitPipeline([&]{h.drain();return h.dbufs==2;});
    if(is("armed-close")){
      awaitPipeline([&]{return native.arms==2;});
      std::lock_guard<std::mutex> l(lookup.mutex);
      assert(lookup.held==1&&lookup.locked&&native.releases==1);
    }else if(is("same-surface")){
      // Both Dbuf grants name the same live image. The second lookup/write
      // must wait until the first ACK, even though its Dbuf was answered.
      assert(native.releases==1);
    }else if(!is("loan-flush")){
      awaitPipeline([&]{return native.releases==2;});
      assert(!native.loans);
      std::lock_guard<std::mutex> l(lookup.mutex);
      assert(lookup.released==2&&!lookup.held&&!lookup.locked);
      if(direct)assert(native.armsDirect==2);
      else for(unsigned i=1;i<=2;++i){
        const auto &data=surfaces->pixels.at(68+i);
        assert(std::all_of(data.begin(),data.end(),[=](uint8_t byte){return byte==i;}));
      }
    }
    h.drain();assert(h.images==1&&h.admissions==4&&!h.dfinReplies);
    if(is("slow-sync")){
      testClockMs=11200; // over the async hold budget, within sync and Demt deadlines
      const auto polls=native.polls.load();
      awaitPipeline([&]{return native.polls>=polls+3;});
      assert(!native.cancelled&&h.admissions==4);
    }
    // Wrong type/ID and a duplicate ACK cannot free credit or emit.
    Header wrong=first;wrong.request+=900;assert(h.acknowledge(wrong)==-1);
    if(is("park")){
      const uint32_t park=piano_video_vt_park_ms,wait=piano_video_vt_retire_wait_ms;
      piano_video_vt_park_ms=1;piano_video_vt_retire_wait_ms=15;
      assert(!h.createDecoder());assert(replyStatus(h)==kUnsupported&&h.session()==s&&!s->parked);
      h.drain();piano_video_vt_park_ms=park;piano_video_vt_retire_wait_ms=wait;
    }
    if(is("close")||is("armed-close")){
      if(is("armed-close"))native.beforeClose=[]{
        std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.locked&&lookup.held==1);
      };
      h.closeClient();h.workerThread.join();
      assert(native.closes==1&&!native.loans&&lookup.locks==lookup.unlocks);
    }else if(is("fault")||is("invalidate")||is("loan-flush")||is("bad-ack")){
      h.invalidating=true;
      if(is("fault"))native.failPoll=1;
      else if(is("bad-ack")){h.holdAck=false;assert(!h.acknowledge(first,kDecodeError));}
      else if(is("invalidate"))h.requestType(cc("dinv"),351);
      awaitPipeline([&]{return native.closes==1;});
      assert(!h.dinvReplies);h.holdAck=false;if(!is("bad-ack"))assert(!h.acknowledge(first));
      while(h.errors+h.originalErrors<4||((is("invalidate")||is("loan-flush"))&&!h.dinvReplies))h.pump();
      h.workerThread.join();h.drain();
      assert(!h.pending&&h.errors==3&&h.originalErrors==1&&h.dfinStatus==kDecodeError);
      if(is("fault"))assert(s->firstError==-19);
      else if(is("bad-ack"))assert(s->firstError==kDecodeError&&s->completionError);
      else assert(h.dinvStatus==0);
    }else{
      if(webkit){
        // A real per-sample envelope refusal occurs while four published
        // pictures plus one held admission are still owed to this GPU client.
        std::vector<uint8_t> oversized(contract::auCapBytes()+1);
        assert(h.submitLargeFrame(s->uuid,h.token(8),8,oversized)==kBadState&&s->admissionDecline);
      }
      if(is("throughput")){
        // Fixed-cost model driven by the observed worker dependencies:
        // preparation costs 8 ticks and an ACK costs 12. For each of the
        // four successors insist on a completed preparation BEFORE its
        // predecessor's ACK, then advance the simulated ACK clock.
        unsigned ticks=8;
        for(unsigned frame=1;frame<5;++frame){
          awaitPipeline([&]{h.drain();return native.releases>=frame+1;});
          assert(h.images==frame&&h.emitOrder.back()==h.token(frame)&&!h.dfinReplies);
          ticks+=12;assert(!h.acknowledge(h.lastImageAck));
          while(h.images==frame)h.pump();
        }
        ticks+=12;assert(ticks==68&&ticks<5*(8+12));
        char state[3072];piano_video_vt_report(state,sizeof state);
        const auto *counters=std::strstr(state,"in-flight-max ");
        unsigned high=0;unsigned long long replies=0,prevented=0;
        assert(counters&&std::sscanf(counters,"in-flight-max %u replies-at-accept %llu out-of-order-prevented %llu",
                                    &high,&replies,&prevented)==3);
        assert(high==4&&replies>=4&&prevented>=4);
        h.holdAck=false;assert(!h.acknowledge(h.lastImageAck));
        std::printf("5-frame dependency model: %u ticks vs 100 serial; 4/4 successor releases before prior ACK\n",ticks);
      }else{
        h.holdAck=false;assert(!h.acknowledge(first)&&h.acknowledge(first)==-1);
      }
      while(!h.dfinReplies)h.pump();
      assert(!h.dfinStatus&&!h.pending&&h.admissions==5&&h.images==5&&h.errors==0);
      for(unsigned i=0;i<5;++i)assert(h.emitOrder.at(i)==h.token(i+1));
      if(webkit){
        h.workerThread.join();assert(!s->firstError&&native.opens==native.closes);
        ++h.epoch;assert(!h.createDecoder(cc("hvc1"))&&replyStatus(h)==kDecoderUnavailable);h.drain();
        ++h.epoch;assert(!h.createDecoder(cc("hvc1"))&&replyStatus(h)==0);
      }else if(is("park")){
        piano_video_vt_park_ms=1;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        ++h.epoch;assert(!h.createDecoder()&&replyStatus(h)==0);h.workerThread.join();
        assert(h.client->parked[0]==s&&s->parked);
        piano_video_vt_park_ms=originalPark;
      }else{
        h.requestType(cc("dinv"),352);while(!h.dinvReplies)h.pump();h.workerThread.join();
        assert(!h.dinvStatus);
      }
    }
  }
  assert(native.closes==1&&!native.loans&&!lookup.held&&!lookup.locked&&lookup.locks==lookup.unlocks);
  IOMemoryDescriptor::allowInOut=false;wideHeld=false;testClockMs=0;
  std::printf("pipeline %s PASS\n",scenario);
}

// The script has checked each tightly packed P010 picture against its committed
// digest. Insert those bytes in the padded firmware layout, then compare the
// real worker's destination for each Demt against that token's complete image.
static void pipelineGolden(const char *samplesPath,const char *pixelsPath){
  constexpr unsigned width=3840,height=2160,stride=width*2,active=stride*height*3/2;
  auto *samples=std::fopen(samplesPath,"rb");
  auto *pixels=std::fopen(pixelsPath,"rb"),*expected=std::fopen(pixelsPath,"rb");
  assert(samples&&pixels&&expected);
  auto readEntry=[&]{
    uint8_t size[4];assert(std::fread(size,1,4,samples)==4);
    std::vector<uint8_t> data(be32(size));assert(data.size()<=contract::auCapBytes());
    assert(std::fread(data.data(),1,data.size(),samples)==data.size());return data;
  };
  const auto config=readEntry();
  std::vector<std::vector<uint8_t>> aus;
  for(unsigned i=0;i<12;++i)aus.push_back(readEntry());
  assert(std::fgetc(samples)==EOF);std::fclose(samples);
  native.reset();native.copyImages=true;native.submitLimit=36;
  native.fillRaw=[&](Frame &f){
    auto &l=f.layout;l.width=l.codedWidth=width;l.height=l.codedHeight=height;
    l.format=cc("x420");l.codec=cc("hvc1");l.bitdepth=10;l.stride=stride;l.scanlines=2176;
    l.uvOffset=stride*l.scanlines;l.bytes=l.uvOffset*3/2;
    native.raw.resize(l.bytes);
    assert(std::fread(native.raw.data(),stride,height,pixels)==height);
    assert(std::fread(native.raw.data()+l.uvOffset,stride,height/2,pixels)==height/2);
  };
  IOMemoryDescriptor::allowInOut=true;wideHeld=true;
  Harness h(false);h.distinctSurfaces=h.holdAck=true;
  std::vector<uint8_t> reference(active);
  for(unsigned pass=0;pass<3;++pass){
    std::rewind(pixels);std::rewind(expected);++h.epoch;
    assert(!h.createDecoder(cc("hvc1"))&&!h.startAvc(width,height,config.data(),unsigned(config.size()),true));
    assert(h.messages.size()==3&&replyStatus(h)==0);h.messages.clear();
    auto *s=h.session();auto *surfaces=new TestSurface(width,height);
    surfaces->pooled=surfaces->tenBit=true;
    IOLockLock(s->lock);s->surfaces=surfaces;s->surfaceOpens=1;IOLockUnlock(s->lock);
    {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
    const auto submit=[&](unsigned i){
      assert(!h.submitLargeFrame(s->uuid,h.token(i),i,aus.at(i-1),0,i-1,30,1));
    };
    for(unsigned i=1;i<=4;++i)submit(i);
    for(unsigned i=1;i<=12;++i){
      const unsigned image=pass*12+i;
      awaitPipeline([&]{h.drain();return h.images==image&&native.releases>=image+unsigned(i<12);});
      assert(h.emitOrder.back()==h.token(i)&&h.admissions>=pass*12+4);
      assert(std::fread(reference.data(),1,active,expected)==active);
      {
        std::lock_guard<std::mutex> lock(lookup.mutex);
        assert(surfaces->pixels.at(69+(image-1)%4)==reference);
      }
      if(i==12)h.requestType(cc("dfin"),600+pass);
      assert(!h.acknowledge(h.lastImageAck));
      if(i+4<=12)submit(i+4);
    }
    while(h.dfinReplies<=pass)h.pump();
    assert(!h.pending&&!h.dfinStatus&&!h.errors&&!native.loans);
    h.requestType(cc("dinv"),610+pass);while(h.dinvReplies<=pass)h.pump();
    h.workerThread.join();assert(!h.dinvStatus&&native.closes==pass+1);
    h.requestType(cc("-dec"),620+pass);h.drain();h.target=true;
  }
  std::fclose(pixels);std::fclose(expected);
  native.fillRaw={};wideHeld=false;IOMemoryDescriptor::allowInOut=false;
  std::puts("pipeline golden PASS: 36/36 token-ordered 4K Main10 P010 images identical to 12 pinned SHA-256 references over three opens");
}
