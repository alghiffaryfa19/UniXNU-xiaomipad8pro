// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Execute the production worker/ingress/emitter with scripted IOKit and native
// ownership. The peer models the 27.3 Demt callback target and dinv reply race;
// it is not an Apple userspace or firmware integration test.
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I. -I.. -I../vt -I../../common -I../../include vt_cancel_host.cpp -o /tmp/vt_cancel_host && /tmp/vt_cancel_host
#include "vt_cancel_kernel_shim.h"
#include "AvcFixture.h"
#include "VTFrameFixture.h"
#include "../VideoEncode.h"
#include <algorithm>
#include <deque>
#include <map>
#include <vector>
#define PIANO_VIDEO_VT_HOST_TEST
#include "../vt/PianoVideoVTHost.cpp"

// The 10-bit lane gate: the host tests run it closed (default 0).
extern "C" volatile uint32_t piano_video_enc_10bit;
volatile uint32_t piano_video_enc_10bit = 0;
#undef PIANO_VIDEO_VT_HOST_TEST

#ifdef __APPLE__
#include <VideoToolbox/VTErrors.h>
static_assert(kBadState == kVTInvalidSessionErr);
static_assert(kDecoderUnavailable == kVTVideoDecoderNotAvailableNowErr);
static_assert(kUnsupported == kVTVideoDecoderUnsupportedDataFormatErr);
#endif

struct NativeScript {
  std::atomic<unsigned> loans{0},releases{0},closes{0},submits{0},opens{0},prepares{0},polls{0};
  std::atomic<int> failPoll{0};   // IRIS-LEASE: surface one picture-level HFI error (-19) through the next poll
  std::atomic<bool> cancelled{false};
  std::atomic<unsigned> copyFbdBudget{UINT32_MAX};
  bool copyNoShow=false,copyImages=false;
  std::vector<uint8_t> raw;
  std::function<void(Frame &)> fillRaw;
  std::function<void()> beforeClose;
  bool dmaStopped=true;
  int closeStatus=0;
  // Row 66 v3: each modelled picture belongs to the session that submitted it. A poll of another session never takes it,
  // as the firmware returns a RAW slot to its own session; the copy lanes carry (session, token).
  std::atomic<uint32_t> submitSession{0},armedSession{0};
  std::deque<std::pair<uint32_t,uint64_t>> copyTokens;
  unsigned submitLimit=0;
  // Direct output (directCases): the model arms one picture and returns it on the next poll.
  std::atomic<bool> direct{false},noShow{false},armed{false},armedDirect{false},dbufAnswered{false},hold{false};
  std::atomic<bool> drop{false};   // the attributed corrupt drop: one memory-less no-output completion
  std::atomic<int> plan{1};
  std::atomic<unsigned> arms{0},armsDirect{0},plans{0};
  std::atomic<uint64_t> armedToken{0},lastSubmit{0};
  void reset(){copyFbdBudget=UINT32_MAX;fillRaw={};beforeClose={};dmaStopped=true;closeStatus=0;loans=0;releases=0;closes=0;submits=0;opens=0;prepares=0;polls=0;failPoll=0;cancelled=false;submitLimit=0;copyNoShow=copyImages=false;copyTokens.clear();submitSession=0;armedSession=0;
    direct=false;noShow=false;armed=false;armedDirect=false;dbufAnswered=false;hold=false;drop=false;plan=1;arms=0;armsDirect=0;plans=0;armedToken=0;lastSubmit=0;}
} native;
static bool wideHeld = false;
static thread_local std::function<void()> beforeNativePoll;
extern "C" {
bool piano_video_native_ready(){return true;}
bool piano_video_native_wide_hevc(){return wideHeld;}
bool piano_video_native_wide_avc(){return wideHeld;}
int piano_video_native_open(uint32_t *s){++native.opens;*s=0x56360020+unsigned(native.opens);return 0;}   // fresh ids: the second of two sessions is 0x56360022
int piano_video_native_prepare(uint32_t,const pianovideo::codec::Config *,bool){++native.prepares;return 0;}
int piano_video_native_submit(uint32_t sid,const uint8_t *au,uint32_t bytes,uint64_t token,const pianovideo::codec::Config *cfg,pianovideo::timing::Submission){
  if(++native.submits>native.submitLimit)return 1;
  assert(token&&pianovideo::codec::normalized(au,bytes,*cfg,nullptr,contract::auCapBytes()));   // G16: the cap in force
  if(native.direct)assert(!native.armed);
  if(native.copyNoShow||native.copyImages)native.copyTokens.emplace_back(sid,token);
  native.lastSubmit=token;native.submitSession=sid;
  return 0;
}
int piano_video_native_poll(uint32_t sid,pianovideo::native::Frame *f){
  ++native.polls;
  if(native.failPoll.exchange(0)>0)return -19;   // kErrHfi: the session's error register, exactly the tablet's stage-70 site
  if(beforeNativePoll)beforeNativePoll();
  if(!f||f->noOutput)return 1;
  if(native.drop&&!f->memory&&sid==(native.direct?uint32_t(native.armedSession):uint32_t(native.submitSession))&&(native.direct?bool(native.armed):native.submits>0)){
    // The attributed corrupt drop: the picture never comes back, so the completion is the memory-less
    // no-output record (no RAW loan behind it). Direct mode consumes the armed slot with it.
    native.drop=false;
    if(native.direct)native.armed=false;
    *f={};f->token=native.direct?native.armedToken:native.lastSubmit;f->noOutput=true;return 0;
  }
  if(native.copyImages&&native.copyFbdBudget&&!native.copyTokens.empty()&&!f->memory&&sid==native.copyTokens.front().first){
    --native.copyFbdBudget;
    // Fill the modeled HFI RAW slot; the production row copy, write lock,
    // cache publication, disposal and Demt all run against this descriptor.
    *f={};f->fbdUs=nowUs();f->token=native.copyTokens.front().second;native.copyTokens.pop_front();
    if(native.fillRaw)native.fillRaw(*f);
    else native.raw.assign(f->layout.bytes,uint8_t(f->token));
    f->length=f->layout.bytes;
    f->cpu=native.raw.data();
    f->memory=IOMemoryDescriptor::withAddressRange(uintptr_t(f->cpu),f->length,kIODirectionInOut,kernel_task);
    ++native.loans;return 0;
  }
  if(native.copyNoShow && !native.copyTokens.empty() && !f->memory && sid==native.copyTokens.front().first) {
    *f={};f->memory=new IOMemoryDescriptor;f->token=native.copyTokens.front().second;
    native.copyTokens.pop_front();f->noOutput=true;++native.loans;return 0;
  }
  if(native.direct&&native.armed&&!native.hold&&!f->memory&&sid==uint32_t(native.armedSession)){
    native.armed=false;*f={};f->fbdUs=nowUs();f->token=native.armedToken;f->index=1;
    if(!native.armedDirect&&native.fillRaw){
      native.fillRaw(*f);f->length=f->layout.bytes;f->cpu=native.raw.data();
      f->memory=IOMemoryDescriptor::withAddressRange(uintptr_t(f->cpu),f->length,kIODirectionInOut,kernel_task);
    }else f->memory=new IOMemoryDescriptor;
    f->direct=native.armedDirect&&!native.noShow;f->noOutput=native.noShow;++native.loans;return 0;
  }
  return 1;
}
int piano_video_native_frame_release(uint32_t,pianovideo::native::Frame *f){
  assert(f->memory&&native.loans==1);--native.loans;++native.releases;
  f->memory->release();*f={};return 0;
}
bool piano_video_native_direct(uint32_t){return native.direct;}
int piano_video_native_direct_plan(uint32_t,uint64_t size,const uint64_t *offset,const uint64_t *stride,uint64_t *planeOffset,uint64_t *bytes){
  ++native.plans;assert(offset[0]==0 && stride[0]==stride[1] && size==offset[1]*3/2);
  assert((stride[0]==320 && offset[1]==76800) || (stride[0]==3840 && offset[1]==3840*2160));
  if(native.plan)return 1;
  *planeOffset=0;*bytes=4096;return 0;
}
int piano_video_native_output_arm(uint32_t sid,uint64_t token,IOMemoryDescriptor *memory,uint32_t id){
  // After the picture's submit, never twice, and its destination was fetched before it entered the hardware.
  assert(native.direct&&token==native.lastSubmit&&sid==uint32_t(native.submitSession)&&!native.armed);
  ++native.arms;if(memory){assert(id>=69&&native.dbufAnswered);++native.armsDirect;}
  native.armedToken=token;native.armedSession=sid;native.armedDirect=memory!=nullptr;native.armed=true;return memory?0:1;
}
void piano_video_native_cancel(uint32_t){native.cancelled=true;}
int piano_video_native_close(uint32_t,bool *dmaStopped){
  assert(native.cancelled&&!native.loans);
  if(native.beforeClose)native.beforeClose();
  if(dmaStopped)*dmaStopped=native.dmaStopped;
  ++native.closes;return native.closeStatus;
}
// K11 #32: the model has no live IRQ line, so the wait is exactly the old one-millisecond poll.
uint32_t piano_video_native_arm(void){return 0;}
bool piano_video_native_wait(uint32_t,uint32_t,bool){IOSleep(1);return false;}
void piano_video_native_wake(void){}
}

struct LookupGate {
  std::mutex mutex;
  std::condition_variable cv;
  bool entered=false,proceed=false,locked=false;
  unsigned held=0,invalidated=0,released=0,closed=0,locks=0,unlocks=0;
} lookup;
struct TestSurface:IOUserClient {
  uint32_t width=320, height=240;
  uint32_t lookupID=69;
  bool pooled=false,tenBit=false,refuseLookup=false;
  unsigned stride()const{return width*(tenBit?2:1);}
  std::map<uint32_t,std::vector<uint8_t>> pixels;
  TestSurface() = default;
  TestSurface(uint32_t w,uint32_t h) : width(w), height(h) {}
  IOReturn callExternalMethod(uint32_t selector,IOExternalMethodArguments *a) override {
    std::unique_lock<std::mutex> l(lookup.mutex);
    auto describe=[&]{
      assert(a->structureOutput&&a->structureOutputSize==0xc68);
      auto *b=static_cast<uint8_t *>(a->structureOutput);std::memset(b,0,0xc68);
      auto put=[&](unsigned at,uint64_t v,unsigned n=8){std::memcpy(b+at,&v,n);};
      put(0,pooled?uintptr_t(pixels.at(lookupID).data()):1);put(0x18,lookupID,4);put(0x20,stride()*height*3/2);put(0x48,tenBit?cc("x420"):cc("420v"),4);put(0x58,2,4);
      put(0x88,width);put(0x90,height);put(0xa8,stride());
      put(0x120,width/2);put(0x128,height/2);put(0x138,stride()*height);put(0x140,stride());
    };
    if(selector==2||selector==3){   // the writable lock pair of the direct output
      pianovideo::vtsurface::WriteRequest input{};
      assert(a->structureInput&&a->structureInputSize==sizeof input);
      std::memcpy(&input,a->structureInput,sizeof input);
      assert(input.id==lookupID&&input.options==0&&lookup.held==1);
      if(selector==2){assert(!lookup.locked);lookup.locked=true;++lookup.locks;describe();}
      else{assert(lookup.locked&&a->structureOutput&&a->structureOutputSize==4);lookup.locked=false;++lookup.unlocks;
        const uint32_t seed=lookup.unlocks;std::memcpy(a->structureOutput,&seed,4);}
      return 0;
    }
    assert(a->scalarInputCount==1);
    if(selector==4&&pooled){
      lookupID=uint32_t(a->scalarInput[0]);
      pixels[lookupID].resize(stride()*height*3/2);
    }
    assert(a->scalarInput[0]==lookupID);
    if(selector==4){
      if(refuseLookup)return kIOReturnNotPermitted;
      lookup.entered=true;lookup.cv.notify_all();
      assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.proceed;}));
      assert(!lookup.held);++lookup.held;
      describe();
    }else if(selector==56){assert(lookup.held==1&&!lookup.locked);++lookup.invalidated;}
    else if(selector==1){assert(lookup.held==1&&lookup.invalidated==lookup.released+1);--lookup.held;++lookup.released;}
    else std::abort();
    return 0;
  }
  IOReturn clientClose() override {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held&&!lookup.locked);++lookup.closed;return 0;}
};

struct WorkerSleepGate {
  std::mutex mutex;
  std::condition_variable cv;
  bool waiting=false,resumed=false;
  void pause(){
    std::unique_lock<std::mutex> lock(mutex);waiting=true;cv.notify_one();
    assert(cv.wait_for(lock,std::chrono::seconds(3),[&]{return resumed;}));
  }
  void wait(){
    std::unique_lock<std::mutex> lock(mutex);
    assert(cv.wait_for(lock,std::chrono::seconds(3),[&]{return waiting;}));
  }
  void resume(){std::lock_guard<std::mutex> lock(mutex);resumed=true;cv.notify_one();}
};

struct Harness {
  std::mutex queueMutex,selector;
  std::condition_variable cv;
  std::deque<std::vector<uint8_t>> messages;
  Client *client=nullptr;
  std::map<uint64_t,unsigned> completions;
  std::map<uint64_t,int> invalidateReplies;
  std::vector<Header> terminalHeaders;
  unsigned pending=0,admissions=0,images=0,errors=0,dinvReplies=0,dfinReplies=0,originalErrors=0;
  unsigned dbufs=0,empties=0;
  bool allowEmpty=false,distinctSurfaces=false;
  int dbufError=0;
  std::vector<uint64_t> emitOrder;
  Header lastImageAck{};
  int dinvStatus=999,dfinStatus=999;
  bool target=true,invalidating=false,holdAck=false,dropAck=false,failSend=false;
  // Row 66: synchronous originals (the aerials client's session). An image Demt then carries ,inf 0, and an
  // original that fails after its Demt is released by one error dfrm reply behind that error Demt.
  bool syncOriginals=false;
  uint32_t dropMessageType=0;
  uint64_t epoch=20;
  std::thread workerThread;
  explicit Harness(bool createSession=true, vtclient::Identity identity={}){
    client=static_cast<Client *>(droidvm_vthost_client_open(this,enqueue,nullptr,1,identity));assert(client);
    if(createSession)create();
  }
  ~Harness(){assert(!workerThread.joinable());droidvm_vthost_client_close(client);}
  Session *session(){return client->session;}
  static bool enqueue(void *p,const uint8_t *b,uint32_t n){
    auto &h=*static_cast<Harness *>(p);Header header;assert(vtwire::header(b,n,header));
    if(h.failSend&&header.type==cc("Demt"))return false;
    if(h.dropMessageType==header.type)return false;
    std::lock_guard<std::mutex> l(h.queueMutex);h.messages.emplace_back(b,b+n);h.cv.notify_all();return true;
  }
  int ingress(const uint8_t *b,uint32_t n){
    // Models Apple's global send mutex and the UC's selector lock. The real
    // dinv handler must return without waiting for worker/guest reentry.
    std::lock_guard<std::mutex> l(selector);return droidvm_vthost_message(client,b,n,nullptr,0);
  }
  int ingress(const Writer &w,const uint8_t *b){return ingress(b,w.size());}
  void requestType(uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,session()->uuid,id);assert(!ingress(w,b));
  }
  int createDecoder(){
    uint8_t b[128],uuid[16]={};std::memcpy(uuid,&epoch,sizeof epoch);Writer w(b,sizeof b);
    w.header(cc("+dec"),FlagRequest,uuid,1);w.s32(cc(",cod"),int32_t(cc("avc1")));return ingress(w,b);
  }
  int createDecoder(uint32_t codec){
    uint8_t b[128],uuid[16]={};std::memcpy(uuid,&epoch,sizeof epoch);Writer w(b,sizeof b);
    w.header(cc("+dec"),FlagRequest,uuid,1);w.s32(cc(",cod"),int32_t(codec));return ingress(w,b);
  }
  // The dcap ,cod query; the answer is the reply this call enqueues.
  void codecQuery(uint32_t codec,uint64_t id=10){
    uint8_t b[128],uuid[16]={};Writer w(b,sizeof b);
    w.header(cc("dcap"),FlagRequest,uuid,id);w.s32(cc(",cod"),int32_t(codec));w.u32(cc(",ver"),6);
    assert(!ingress(w,b));
  }
  // dsta for a stub fourcc: a bare image description (86-byte header, no configuration atom).
  int startStub(uint32_t codec,uint32_t width,uint32_t height){
    uint8_t b[256]={};Writer w(b,sizeof b);w.header(cc("dsta"),FlagRequest,session()->uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;
    constexpr uint32_t bytes=86;
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,codec);
    d[32]=uint8_t(width>>8);d[33]=uint8_t(width);d[34]=uint8_t(height>>8);d[35]=uint8_t(height);
    return ingress(b,uint32_t(w.size()+16+bytes));
  }
  // dsta for the native vp09 lane: a profile-0 8-bit limited-range 4:2:0 vpcC v1 (level 21) beside the dimensions.
  int startVp9(uint32_t width,uint32_t height,uint32_t profile=0,uint32_t depth=8,uint32_t levelByte=21,
               uint32_t request=cc("dsta")){
    uint8_t b[256]={};Writer w(b,sizeof b);w.header(request,FlagRequest,session()->uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;
    const uint8_t vpcc[12]={1,0,0,0,uint8_t(profile),uint8_t(levelByte),uint8_t(depth<<4|2),1,1,1,0,0};
    constexpr uint32_t extBytes=8+sizeof vpcc,bytes=86+extBytes;
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,cc("vp09"));
    d[32]=uint8_t(width>>8);d[33]=uint8_t(width);d[34]=uint8_t(height>>8);d[35]=uint8_t(height);
    put32(d+86,extBytes);put32(d+90,cc("vpcC"));std::memcpy(d+94,vpcc,sizeof vpcc);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&workerThread;
    const int rc=ingress(b,uint32_t(w.size()+16+bytes));
    kernelThreadJoinTarget=nullptr;return rc;
  }

  // dsta for the native av01 lane: a Main-0 8-bit 4:2:0 main-tier av1C v1 (level byte) beside the dimensions.
  int startAv1(uint32_t width,uint32_t height,uint32_t level=12,uint32_t csp=0xc){
    uint8_t b[256]={0};Writer w(b,sizeof b);w.header(cc("dsta"),FlagRequest,session()->uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;
    const uint8_t av1c[4]={0x81,uint8_t(level&31),uint8_t(csp),0};
    constexpr uint32_t extBytes=8+4,bytes=86+extBytes;
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,cc("av01"));
    d[32]=uint8_t(width>>8);d[33]=uint8_t(width);d[34]=uint8_t(height>>8);d[35]=uint8_t(height);
    put32(d+86,extBytes);put32(d+90,cc("av1C"));std::memcpy(d+94,av1c,sizeof av1c);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&workerThread;
    const int rc=ingress(b,uint32_t(w.size()+16+bytes));
    kernelThreadJoinTarget=nullptr;return rc;
  }
  static void avcConfig(uint8_t (&avcc)[38]){
    const uint8_t prefix[]={1,66,0xc0,13,0xff,0xe1,0,22};
    std::memset(avcc,0,sizeof avcc);std::memcpy(avcc,prefix,sizeof prefix);
    const auto *au=pianovideo::session::kAccessUnit;
    std::memcpy(avcc+8,au+4,22);
    avcc[30]=1;avcc[32]=5;std::memcpy(avcc+33,au+30,5);
  }
  void create(){
    assert(!createDecoder());
    auto *s=session();assert(s);s->started=true;s->native=0x56360020+uint32_t(epoch-20);
    uint8_t avcc[38];avcConfig(avcc);
    assert(pianovideo::codec::parseAvc(avcc,sizeof avcc,s->config));
  }
  int startDecoder(){
    uint8_t avcc[38];avcConfig(avcc);
    return startAvc(320,240,avcc,sizeof avcc);
  }
  int startAvc(unsigned width,unsigned height,const uint8_t *avcc,unsigned configBytes,bool hevc=false,uint32_t request=cc("dsta")){
    uint8_t b[512]={};
    Writer w(b,sizeof b);w.header(request,FlagRequest,session()->uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;
    const uint32_t bytes=86+8+configBytes;
    assert(w.size()+16+bytes<=sizeof b);
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,hevc?cc("hvc1"):cc("avc1"));put32(d+32,width<<16|height);
    put32(d+86,8+configBytes);put32(d+90,hevc?cc("hvcC"):cc("avcC"));std::memcpy(d+94,avcc,configBytes);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&workerThread;
    const int rc=ingress(b,uint32_t(w.size()+16+bytes));
    kernelThreadJoinTarget=nullptr;return rc;
  }
  void removeUuid(const uint8_t *uuid){
    std::lock_guard<std::mutex> l(selector);droidvm_vthost_uuid_removed(client,uuid);
  }
  void closeClient(){
    std::lock_guard<std::mutex> l(selector);droidvm_vthost_client_close(std::exchange(client,nullptr));
  }
  uint64_t token(unsigned i)const{return (epoch<<32)|i;}
  // sizeDelta shifts the ssiz value off the sdat length (nonzero must be refused);
  // timingBytes sets the stia atom size (only 72 is byte-exact).
  int submitFrame(const uint8_t *uuid,uint64_t t,unsigned i,uint32_t flags=9,unsigned sizeDelta=0,unsigned timingBytes=72){
    uint8_t b[512];Writer w(b,sizeof b);
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=252;
    uint8_t timing[72]={};timing[32]=timing[36]=1;
    uint8_t avc[bytes];put32(avc,bytes-4);
    std::memcpy(avc+4,pianovideo::session::kAccessUnit+38,bytes-4);
    const uint32_t ssiz=bytes+sizeDelta;
    append(cc("nsmp"),&count,sizeof count);append(cc("ssiz"),&ssiz,sizeof ssiz);
    append(cc("stia"),timing,timingBytes);append(cc("sdat"),avc,sizeof avc);
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b,uint32_t(out-b));
    stubAdmissionHash=false;
    if(!rc){assert(completions.emplace(t,0).second);++pending;}
    return rc;
  }
  // The VP9 lane's sample: one whole key frame, walked through the byte-0 prefix only.
  int submitFrameVp9(const uint8_t *uuid,uint64_t t,unsigned i,uint32_t flags=9){
    uint8_t b[512];Writer w(b,sizeof b);
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=32;
    uint8_t timing[72]={};timing[32]=timing[36]=1;
    uint8_t vp9[bytes]={};vp9[0]=0x80;vp9[1]=0x9a;
    append(cc("nsmp"),&count,sizeof count);append(cc("ssiz"),&bytes,sizeof bytes);
    append(cc("stia"),timing,sizeof timing);append(cc("sdat"),vp9,sizeof vp9);
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b,uint32_t(out-b));
    stubAdmissionHash=false;
    if(!rc){assert(completions.emplace(t,0).second);++pending;}
    return rc;
  }

  // The AV1 lane's sample: one complete temporal unit (TD, SEQ profile 0, FRAME key), OBU headers only.
  int submitFrameAv1(const uint8_t *uuid,uint64_t t,unsigned i,uint32_t flags=9){
    uint8_t b[512];Writer w(b,sizeof b);
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=11;
    uint8_t timing[72]={0};timing[32]=timing[36]=1;
    const uint8_t tu[11]={0x12,0x00,0x0a,0x03,0x00,1,2,0x32,0x02,0x00,9};
    append(cc("nsmp"),&count,sizeof count);append(cc("ssiz"),&bytes,sizeof bytes);
    append(cc("stia"),timing,sizeof timing);append(cc("sdat"),tu,sizeof tu);
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b,uint32_t(out-b));
    stubAdmissionHash=false;
    if(!rc){assert(completions.emplace(t,0).second);++pending;}
    return rc;
  }
  // IINA.md: FFmpeg/mpv (libavcodec videotoolbox) build every sample buffer with 0 size and
  // 0 timing entries, so Apple's serializer sends nsmp+sdat only — no ssiz, no stia.
  int submitFrameNoTable(const uint8_t *uuid,uint64_t t,unsigned i,uint32_t flags=9){
    uint8_t b[512];Writer w(b,sizeof b);
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=252;
    uint8_t avc[bytes];put32(avc,bytes-4);
    std::memcpy(avc+4,pianovideo::session::kAccessUnit+38,bytes-4);
    append(cc("nsmp"),&count,sizeof count);append(cc("sdat"),avc,sizeof avc);
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b,uint32_t(out-b));
    stubAdmissionHash=false;
    if(!rc){assert(completions.emplace(t,0).second);++pending;}
    return rc;
  }
  // G16 (au4mCases): the same dfrm layout carrying a caller-sized length-prefixed AU (a realistic 1.4 MiB IDR).
  int submitLargeFrame(const uint8_t *uuid,uint64_t t,unsigned i,const std::vector<uint8_t> &au,uint32_t flags=9,int64_t pts=0,int32_t scale=1,int64_t duration=0){
    std::vector<uint8_t> b(256+au.size());
    Writer w(b.data(),uint32_t(b.size()));
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b.data()+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=uint32_t(au.size());
    uint8_t timing[72]={};
    if(duration){std::memcpy(timing,&duration,8);std::memcpy(timing+8,&scale,4);timing[12]=1;}
    std::memcpy(timing+24,&pts,8);std::memcpy(timing+32,&scale,4);timing[36]=1;
    append(cc("nsmp"),&count,sizeof count);append(cc("ssiz"),&bytes,sizeof bytes);
    append(cc("stia"),timing,sizeof timing);append(cc("sdat"),au.data(),uint32_t(au.size()));
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b.data(),uint32_t(out-b.data()));
    stubAdmissionHash=false;
    if(!rc){assert(completions.emplace(t,0).second);++pending;}
    return rc;
  }
  void admit(unsigned i,uint32_t flags=9,bool held=false){
    auto *s=session();IOLockLock(s->lock);auto *f=s->frames.accept(token(i),flags,false);assert(f);
    f->completion.begin(flags,100+i,nowMs());++pending;completions[token(i)]=0;
    if(flags&1){if(held){auto &in=s->inputs[unsigned(f-s->frames.frames)];in.reply=100+i;in.deadline=nowMs()+900;}
      else assert(answerAdmission(s,*f,100+i));}
    IOLockUnlock(s->lock);
  }
  int acknowledge(const Header &h,int error=0){
    uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagGuestReply,h.uuid,h.request);
    if(error!=INT32_MAX)w.s32(cc(",err"),error);return ingress(w,b);
  }
  bool pump(bool wait=true,int ackError=0){
    std::vector<uint8_t> b;
    {std::unique_lock<std::mutex> l(queueMutex);
      if(wait)assert(cv.wait_for(l,std::chrono::seconds(3),[&]{return !messages.empty();}));
      if(messages.empty())return false;b=std::move(messages.front());messages.pop_front();}
    Header h;assert(header(b.data(),uint32_t(b.size()),h));
    if(h.type==cc("Dbuf")){
      // Direct output asks for the destination while the picture is only pending: answer as the guest's pool would.
      int64_t t=0;assert(h.flags==FlagHostRequest&&paramS64(b.data(),uint32_t(b.size()),cc(",frm"),t));
      assert(completions.count(uint64_t(t))&&!completions[uint64_t(t)]);++dbufs;
      uint8_t r[128];Writer w(r,sizeof r);w.header(h.type,FlagGuestReply,h.uuid,h.request);
      const uint8_t uuid[16]={uint8_t(dbufs),0x44};const uint32_t ids[1]={distinctSurfaces?69+(dbufs-1)%4:69};
      w.s32(cc(",err"),dbufError);if(!dbufError)w.uuid(cc(",uui"),uuid);
      native.dbufAnswered=true;
      std::lock_guard<std::mutex> l(selector);
      assert(!droidvm_vthost_message(client,r,w.size(),dbufError?nullptr:ids,dbufError?0:1));return true;
    }
    int32_t status=0;assert(paramS32(b.data(),uint32_t(b.size()),cc(",err"),status));
    Param emptyProbe;
    if(h.type==cc("Demt")&&allowEmpty&&!invalidating&&(status||!param(b.data(),uint32_t(b.size()),cc(",uui"),emptyProbe))){
      // A picture without an image (do-not-output, firmware NOSHOW) or with a failed destination: completed once, no UUID.
      int64_t t=0;assert(paramS64(b.data(),uint32_t(b.size()),cc(",frm"),t));
      assert(completions.count(uint64_t(t))&&completions[uint64_t(t)]++==0&&pending);--pending;++empties;
      if(status)++errors;
      assert(!acknowledge(h));return true;
    }
    if(h.type==cc("Demt")){
      int64_t t=0;int32_t flags=0;Param uuid;
      assert(h.flags==FlagHostRequest&&paramS64(b.data(),uint32_t(b.size()),cc(",frm"),t));
      assert(paramS32(b.data(),uint32_t(b.size()),cc(",inf"),flags));
      emitOrder.push_back(uint64_t(t));
      const bool image=param(b.data(),uint32_t(b.size()),cc(",uui"),uuid);
      assert(!std::memcmp(h.uuid,session()->uuid,16)&&(uint64_t(t)>>32)==epoch);
      assert(target&&completions.count(uint64_t(t))&&completions[uint64_t(t)]++==0&&pending);--pending;
      if(status){
        assert(invalidating&&status==kDecodeError&&flags==3&&!image&&b.size()==112);
        assert(native.cancelled&&native.closes==1&&!native.loans);
        {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held);}
        ++errors;terminalHeaders.push_back(h);
      }else{assert(!invalidating&&image&&(flags==1||(syncOriginals&&!flags)));lastImageAck=h;++images;}
      if(holdAck||dropAck)return true;
      assert(!acknowledge(h,ackError));
    }else if(h.type==cc("dinv")){
      assert(h.flags==FlagReply);++dinvReplies;dinvStatus=status;
      assert(invalidateReplies.emplace(h.request,status).second);
      if(!status)assert(!pending);
      if(status!=kBadState)target=false; // A duplicate reply does not own the callback target.
    }else if(h.type==cc("dfin")){++dfinReplies;dfinStatus=status;}
    else if(h.type==cc("dfrm")){
      assert(h.flags==FlagReply&&!std::memcmp(h.uuid,session()->uuid,16)&&h.request>100);
      if(status){
        assert(status==kDecodeError);
        const auto t=token(unsigned(h.request-100));assert(completions.count(t));
        // A synchronous original released behind its own error Demt: that Demt already counted the completion.
        const bool afterErrorDemt=syncOriginals&&completions[t]==1;
        assert(afterErrorDemt||(completions[t]++==0&&pending));
        if(!afterErrorDemt)--pending;
        ++originalErrors;
      }else ++admissions;
    }
    return true;
  }
  void drain(){while(pump(false)){};}
  void prime(unsigned i){
    admit(i);auto *s=session();s->current=s->currentAccepted=true;s->currentToken=token(i);
    const uint8_t uuid[16]={1};emitFrame(s,0,uuid);drain();
    IOLockLock(s->lock);assert(s->frames.find(token(i))->completion.ack());IOLockUnlock(s->lock);settleCurrent(s);
  }
  void boundary(bool midLookup){
    native.reset();{std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=lookup.proceed=false;lookup.held=lookup.invalidated=lookup.released=lookup.closed=0;}
    for(unsigned i=1;i<=4;++i)prime(i);
    for(unsigned i=5;i<=8;++i)admit(i);
    auto *s=session();assert(s->frames.accepted==8&&s->frames.pending==4&&images==4&&pending==4);
    for(unsigned i=5;i<=7;++i)s->frames.find(token(i))->phase=pianovideo::stream::Phase::Submitted;
    // Token 8 is accepted/published but still queued in software, never ETBed.
    auto *f=s->frames.find(token(8));auto &in=s->inputs[unsigned(f-s->frames.frames)];
    in.bytes=static_cast<uint8_t *>(IOMalloc(contract::kMaxAuBytes));assert(in.bytes);in.size=64;
    if(midLookup){
      s->surfaces=new TestSurface;s->surfaceOpens=1;s->current=s->currentAccepted=true;s->currentToken=token(5);
      s->frames.find(token(5))->phase=pianovideo::stream::Phase::Delivering;
      s->frame.memory=new IOMemoryDescriptor;s->frame.token=token(5);native.loans=1;
      assert(s->guest.begin(s->client->takeRequest(),cc("Dbuf"),nowMs()));
      assert(s->guest.reply(s->guest.request,cc("Dbuf")));s->replyError=0;s->replyHasSurface=true;s->replySurfaceID=69;
    }
  }
  void launch(){auto *s=session();s->workerRunning=true;workerThread=std::thread([s]{worker(s,0);});}
  void invalidate(bool midLookup){
    if(midLookup){launch();std::unique_lock<std::mutex> l(lookup.mutex);assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.entered;}));}
    invalidating=true;holdAck=true;
    if(!midLookup)session()->workerRunning=true; // queue dinv before worker runs
    requestType(cc("dinv"),115);assert(!dinvReplies);
    const uint8_t lateUuid[16]={1};emitFrame(session(),0,lateUuid); // fenced even during Dbuf
    // The selector is available even while invalidate is waiting on the guest.
    assert(selector.try_lock());selector.unlock();
    if(midLookup){std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.cv.notify_all();}
    else workerThread=std::thread([this]{worker(session(),0);});
    while(terminalHeaders.empty())pump();
    drain();assert(!dinvReplies);holdAck=false;
    assert(!acknowledge(terminalHeaders.front()));
    while(!dinvReplies)pump();workerThread.join();drain();
    assert(dinvStatus==0&&!pending&&errors==4&&native.submits==0&&native.closes==1);
    assert(!session()->workerRunning&&session()->frames.pending==0&&session()->frames.cancelled==4);
    for(const auto &[t,n]:completions){(void)t;assert(n==1);}
    assert(acknowledge(terminalHeaders.front())==-1); // duplicate cannot re-retire
    requestType(cc("dfin"),116);drain();assert(dfinStatus==kBadState);
    requestType(cc("dinv"),117);drain();assert(dinvReplies==2&&errors==4); // repeat is idempotent
    if(midLookup){std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.invalidated==1&&lookup.released==1&&lookup.closed==1&&native.releases==1);}
  }
  void reopen(){
    const Header old=terminalHeaders.front();nextEpoch(118);
    assert(acknowledge(old)==-1);const unsigned before=images;prime(1);assert(images==before+1&&!pending);
    invalidating=true;session()->workerRunning=true;requestType(cc("dinv"),119);
    workerThread=std::thread([this]{worker(session(),0);});const unsigned beforeReplies=dinvReplies;
    while(dinvReplies==beforeReplies)pump();workerThread.join();assert(dinvStatus==0&&!pending);
  }
  void nextEpoch(uint64_t closeRequest){
    requestType(cc("-dec"),closeRequest);assert(!client->session);
    ++epoch;target=true;invalidating=false;holdAck=false;native.reset();create();drain();
  }
};

static void epochCases(){
  using pianovideo::stream::Credits;
  using pianovideo::stream::Phase;
  using pianovideo::stream::PublishedWindow;
  Harness h;native.reset();h.drain();
  auto beginInvalidate=[&](uint64_t id){
    h.invalidating=true;
    if(!h.workerThread.joinable())h.session()->workerRunning=true;
    h.requestType(cc("dinv"),id);
    assert(!h.invalidateReplies.count(id));
  };
  auto finishInvalidate=[&](uint64_t id,unsigned submitted=0){
    while(!h.invalidateReplies.count(id))h.pump();
    h.workerThread.join();h.drain();
    assert(h.invalidateReplies.at(id)==0&&!h.pending&&native.cancelled&&native.closes==1&&native.submits==submitted);
    auto *s=h.session();assert(!s->workerRunning&&!s->native&&!s->frames.pending&&!s->guest.type);
    for(const auto &in:s->inputs)assert(!in.bytes&&!in.reply&&!in.deadline);
  };

  beginInvalidate(200);h.launch();finishInvalidate(200);
  assert(!h.errors&&!h.originalErrors&&!h.session()->frames.cancelled);

  h.nextEpoch(201);
  auto *s=h.session();
  for(unsigned i=1;i<=Credits;++i)assert(!h.submitFrame(s->uuid,h.token(i),i));
  h.drain();
  assert(s->frames.pending==Credits&&s->frames.highWater==Credits&&s->frames.published()==PublishedWindow&&h.admissions==PublishedWindow);
  assert(h.submitFrame(s->uuid,h.token(Credits+1),Credits+1)==kBadState);
  assert(s->frames.accepted==Credits&&h.pending==Credits);
  WorkerSleepGate gate;
  native.submitLimit=2;
  s->workerRunning=true;
  h.workerThread=std::thread([&]{
    beforeKernelSleep=[&]{if(native.submits==2)gate.pause();};
    worker(s,0);
  });
  gate.wait();
  for(unsigned i=1;i<=2;++i){
    auto *record=s->frames.find(h.token(i));assert(record&&record->phase==Phase::Submitted);
    assert(!s->inputs[unsigned(record-s->frames.frames)].bytes);
  }
  h.holdAck=true;
  beginInvalidate(202);h.requestType(cc("dinv"),203);h.drain();
  assert(h.invalidateReplies.at(203)==kBadState&&h.target&&s->invalidateRequest==202);
  gate.resume();while(h.terminalHeaders.empty())h.pump();
  const Header old=h.terminalHeaders.front();
  assert(!h.invalidateReplies.count(202)&&h.originalErrors==Credits-PublishedWindow&&h.pending==PublishedWindow-1);
  h.holdAck=false;assert(!h.acknowledge(old));finishInvalidate(202,2);
  assert(h.errors==PublishedWindow&&s->frames.cancelled==Credits);
  for(unsigned i=1;i<=Credits;++i)assert(h.completions.at(h.token(i))==1);
  const uint64_t oldToken=h.token(1);

  h.nextEpoch(204);s=h.session();
  assert(!s->frames.accepted&&!s->frames.find(oldToken));
  assert(h.submitFrame(old.uuid,oldToken,1)==kBadState);
  assert(!h.submitFrame(s->uuid,h.token(1),1));h.drain();
  assert(s->frames.accepted==1&&s->frames.pending==1&&h.pending==1&&h.admissions==PublishedWindow+1&&!s->frames.find(oldToken));
  h.holdAck=true;beginInvalidate(205);h.launch();
  while(h.terminalHeaders.size()==PublishedWindow)h.pump();
  const Header fresh=h.terminalHeaders.back();
    assert(old.request<fresh.request&&std::memcmp(old.uuid,fresh.uuid,16));
  assert(h.acknowledge(old)==-1);
  IOLockLock(s->lock);assert(s->guest.matches(fresh.request,fresh.type));IOLockUnlock(s->lock);
  assert(!h.invalidateReplies.count(205));
  h.holdAck=false;assert(!h.acknowledge(fresh));finishInvalidate(205);
  assert(h.errors==PublishedWindow+1&&s->frames.cancelled==1&&h.completions.at(h.token(1))==1);
}

static void sameUuidEpochCase(){
  Harness h;h.drain();
  const auto sendFrame=[&] {
    auto *s=h.session();s->native=0;s->current=true;s->currentToken=h.token(1);
    emitFrame(s,kDecodeError);
    Header reply={cc("Demt"),FlagGuestReply,{},s->guest.request};
    std::memcpy(reply.uuid,s->uuid,16);
    assert(reply.request);
    return reply;
  };
  const Header old=sendFrame();
  assert(!h.acknowledge(old));
  h.requestType(cc("-dec"),120);h.create();
  const Header fresh=sendFrame();
  assert(h.acknowledge(old)==-1);
  assert(!h.acknowledge(fresh));
}

static void borrowedSurfaceCleanupCase(){
  struct BorrowedSurface : IOUserClient {
    unsigned invalidates=0,releases=0,closes=0;
    IOReturn callExternalMethod(uint32_t selector,IOExternalMethodArguments *) override {
      if(selector==pianovideo::vtsurface::Invalidate){++invalidates;return 0;}
      assert(selector==pianovideo::vtsurface::Release);
      return ++releases==1?kIOReturnNotPermitted:0;
    }
    IOReturn clientClose() override {++closes;return 0;}
  };
  Harness h;auto *s=h.session();s->native=0;
  auto *surface=new BorrowedSurface;
  surface->retain();s->surfaces=surface;s->surfacesBorrowed=true;
  assert(s->surfaceLease.acquire(69) && !releaseSurface(s));
  closeSurface(s);
  assert(surface->invalidates==1 && surface->releases==2 && !surface->closes);
  assert(!s->surfaces && !s->surfaceLease.held() && !s->surfaceCloses);
  surface->release();
}

static unsigned abandonedDecoderCases(){
  // A lost create reply leaves the UUID free for retry and never takes Iris.
  {
    Harness h(false);native.reset();const uint32_t count=droidvm_vthost_sessions;
    h.dropMessageType=cc("+dec");
    for(unsigned i=0;i<2;++i)assert(h.createDecoder()==kDecodeError&&!h.session()&&h.messages.empty());
    assert(droidvm_vthost_sessions==count&&!native.opens);
    h.dropMessageType=0;
    assert(!h.createDecoder()&&h.session()&&droidvm_vthost_sessions==count+1);
  }
  // Removing an unstarted UUID is immediate. Another UUID leaves it alone.
  {
    Harness h(false);native.reset();assert(!h.createDecoder());
    uint8_t uuid[16],other[16]={};std::memcpy(uuid,h.session()->uuid,sizeof uuid);
    h.removeUuid(other);assert(h.session());
    h.removeUuid(uuid);h.removeUuid(uuid);assert(!h.session()&&!native.opens&&!native.closes);
    assert(!h.createDecoder()&&h.session()&&!std::memcmp(uuid,h.session()->uuid,sizeof uuid));
  }
  // UUID removal and wire finalization both return while lookup owns a RAW loan.
  // The same slot stays occupied until the worker releases both kinds of loan.
  for(bool finalize:{false,true}){
    Harness h;h.boundary(true);h.admit(9,9,true);h.admit(10,0);h.drain();
    auto *s=h.session();uint8_t uuid[16];std::memcpy(uuid,s->uuid,sizeof uuid);
    s->workerRunning=true;h.requestType(cc("dfin"),200);assert(s->finishWanted);h.launch();
    {
      std::unique_lock<std::mutex> l(lookup.mutex);
      assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.entered;}));
    }
    if(finalize)h.requestType(cc("-dec"),202);
    h.removeUuid(uuid);h.removeUuid(uuid);
    assert(h.session()==s&&native.loans==1&&!native.closes);
    assert(h.submitFrame(uuid,h.token(11),11)==kBadState);
    h.requestType(cc("dfin"),201);
    assert(!h.createDecoder()&&h.session()==s&&h.messages.size()==2);
    int32_t err=0;
    assert(paramS32(h.messages.front().data(),uint32_t(h.messages.front().size()),cc(",err"),err)&&err==kBadState);
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)&&err==kUnsupported);
    h.drain();
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.cv.notify_all();}
    h.workerThread.join();
    assert(native.cancelled&&native.closes==1&&native.releases==1&&!native.loans&&!native.submits);
    assert(!s->workerRunning&&!s->native&&!s->frames.pending&&!s->guest.type&&h.messages.empty());
    for(const auto &in:s->inputs)assert(!in.bytes&&!in.reply&&!in.deadline);
    assert(lookup.invalidated==1&&lookup.released==1&&lookup.closed==1&&!lookup.held);
    assert(!h.createDecoder()&&h.session()&&!h.session()->started&&h.messages.size()==1);
  }
  // A poll dispatched before removal can finish, but cannot start another AU.
  // Client close joins that worker while selectors for this transport are excluded.
  for(bool closeClient:{false,true}){
    Harness h;native.reset();auto *s=h.session();
    uint8_t uuid[16];std::memcpy(uuid,s->uuid,sizeof uuid);
    assert(!h.submitFrame(uuid,h.token(1),1));h.drain();
    WorkerSleepGate gate;
    s->workerRunning=true;
    h.workerThread=std::thread([&]{beforeNativePoll=[&]{gate.pause();};worker(s,0);});
    gate.wait();
    h.requestType(cc("dfin"),210);h.removeUuid(uuid);
    assert(h.submitFrame(uuid,h.token(2),2)==kBadState);
    std::thread closer;
    if(closeClient){
      closer=std::thread([&]{h.closeClient();});
      const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
      while(std::unique_lock<std::mutex>(h.selector,std::try_to_lock).owns_lock()){
        assert(std::chrono::steady_clock::now()<deadline);IOSleep(1);
      }
    }
    assert(native.polls==1&&!native.closes&&!native.submits);
    gate.resume();h.workerThread.join();
    if(closeClient){closer.join();assert(!h.client);}
    else{assert(!h.createDecoder()&&h.session()&&!h.session()->started);h.drain();}
    assert(native.cancelled&&native.closes==1&&!native.submits&&h.messages.empty());
  }
  // A previously delivered terminal Demt can lose its ACK when the guest
  // removes the UUID. Drop the pending dinv reply and finish without a timeout.
  {
    Harness h;native.reset();testClockMs=1000;h.admit(1);h.drain();h.invalidating=true;h.holdAck=true;
    auto *s=h.session();s->workerRunning=true;h.requestType(cc("dinv"),115);
    WorkerSleepGate gate;
    h.workerThread=std::thread([&]{beforeKernelSleep=[&]{gate.pause();};worker(s,0);});
    while(h.terminalHeaders.empty())h.pump();
    gate.wait();const Header old=h.terminalHeaders.front();
    h.removeUuid(old.uuid);assert(h.acknowledge(old)==-1);gate.resume();h.workerThread.join();testClockMs=0;
    assert(!s->invalidateRequest&&!s->workerRunning&&!s->completionError&&h.messages.empty()&&native.closes==1);
    h.create();assert(h.acknowledge(old)==-1); // Reuse the UUID while the transport's request IDs advance.
    h.session()->native=0;
  }
  // A lost error reply still releases the unstarted slot for another create.
  {
    Harness h(false);native.reset();assert(!h.createDecoder());h.drain();
    h.dropMessageType=cc("dsta");
    uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dsta"),FlagRequest,h.session()->uuid,2);
    assert(h.ingress(w,b)==kDecodeError&&!h.session()&&!native.opens&&h.messages.empty());
    assert(!h.createDecoder()&&h.session());
  }
  // Both startup messages are needed. A dropped Dpba can leave room for a
  // dsta reply, which must report failure and retire the native lease.
  for(uint32_t dropped:{0u,cc("dsta"),cc("Dpba")}){
    Harness h(false);native.reset();assert(!h.createDecoder());h.drain();
    h.dropMessageType=dropped;
    assert(h.startDecoder()==(dropped==cc("dsta")?kDecodeError:0));
    assert(native.opens==1&&native.prepares==1&&h.workerThread.joinable());
    if(!dropped){assert(!native.closes);h.removeUuid(h.session()->uuid);}
    if(dropped==cc("Dpba")){
      assert(h.messages.size()==1);
      const auto &b=h.messages.front();Header reply;int32_t error=0;
      assert(header(b.data(),uint32_t(b.size()),reply)&&reply.type==cc("dsta")&&reply.flags==FlagReply);
      assert(paramS32(b.data(),uint32_t(b.size()),cc(",err"),error)&&error==kDecodeError);
    }
    h.workerThread.join();
    assert(native.cancelled&&native.closes==1&&!native.loans);
    assert(h.messages.size()==(dropped?1u:2u));
    if(dropped)assert(!native.polls);
    assert(!h.createDecoder()&&h.session()&&!h.session()->started);
  }
  return 11;
}

// Fake the two pinned IOSurface layouts consumed by kernelSurfaceFor and copyFrameKernel.
struct KernelSurfaceFixture {
  struct Surface : OSObject { alignas(8) uint8_t fields[0x190] = {}; } surface;
  struct Root : IOService { alignas(8) uint8_t fields[0x148] = {}; } root;
  IOLock lock;
  OSObject *table[70] = {};
  uint64_t planes[14] = {320,240,0,0,320,0,0,160,120,0,76800,320,0,0};
  std::vector<uint8_t> pixels = std::vector<uint8_t>(115200);
  IOMemoryDescriptor *memory;

  template <typename Object, typename Value>
  static void write(Object &object, unsigned offset, Value value){
    auto *bytes=reinterpret_cast<uint8_t *>(&object);
    std::memcpy(bytes+offset,&value,sizeof value);
  }
  KernelSurfaceFixture(){
    memory=IOMemoryDescriptor::withAddressRange(uintptr_t(pixels.data()),pixels.size(),kIODirectionInOut,kernel_task);
    table[69]=&surface;
    write(root,0xd0,table+0);write(root,0xd8,70u);write(root,0x140,&lock);
    write(surface,0x10,69u);write(surface,0x30,memory);write(surface,0x80,cc("420v"));
    write(surface,0x90,uint64_t(pixels.size()));write(surface,0x98,2u);write(surface,0x180,planes+0);
    IOService::matchingService=&root;
  }
  ~KernelSurfaceFixture(){IOService::matchingService=nullptr;memory->release();}
};

static void borrow3CopyCase(){
  native.reset();native.direct=true;native.plan=0;native.submitLimit=1;
  native.fillRaw=[](Frame &f){native.raw.assign(f.layout.bytes,0x69);};
  IOMemoryDescriptor::allowInOut=true;
  KernelSurfaceFixture kernel;
  Harness h;h.drain();
  auto *s=h.session();s->direct=true;
  auto *user=new TestSurface;user->refuseLookup=true;s->surfaces=user;
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.launch();
  while(h.images<1)h.pump();
  assert(native.arms==1&&native.armsDirect==0&&s->directCopies==1);
  assert(std::all_of(kernel.pixels.begin(),kernel.pixels.end(),[](uint8_t b){return b==0x69;}));
  h.closeClient();h.workerThread.join();
  IOMemoryDescriptor::allowInOut=false;
  std::puts("VT borrow-3 PASS: refused lookup, arena arm, copied pixels, one successful image");
}

// Direct output: Dbuf (the destination) before the AU enters the hardware, one armed slot, no copy, one Demt per picture.
static unsigned long long latencyCount(const timing::Histogram &latency,timing::Stage stage){
  timing::Histogram snapshot;
  latency.snapshot(snapshot);
  uint64_t total=0;
  for(auto n:snapshot.counts[stage]) total+=n;
  return total;
}
static void directCases(vtclient::Identity identity){
  Harness h(true,identity);
  const auto before=h.client->stats().frames;native.reset();h.drain();
  native.direct=true;native.plan=0;native.submitLimit=1000;IOMemoryDescriptor::allowInOut=true;IOMemoryDescriptor::inOut=0;
  {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
   lookup.held=lookup.invalidated=lookup.released=lookup.closed=lookup.locks=lookup.unlocks=0;}
  auto *s=h.session();s->direct=true;s->surfaces=new TestSurface;s->surfaceOpens=1;h.allowEmpty=true;
  auto held=[]{std::lock_guard<std::mutex> l(lookup.mutex);return lookup.held;};
  // 1: in place. The lookup, the lock and the arm all precede the picture; unlock and release precede Demt.
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.launch();
  while(h.images<1)h.pump();
  assert(h.dbufs==1&&native.submits==1&&native.arms==1&&native.armsDirect==1&&native.plans==1&&IOMemoryDescriptor::inOut==1);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.locks==1&&lookup.unlocks==1&&lookup.released==1&&!lookup.held&&!lookup.locked);}
  assert(native.releases==1&&s->directPictures==1&&s->directCopies==0);
  // 2: the same surface again, a second complete cycle.
  assert(!h.submitFrame(s->uuid,h.token(2),2));
  while(h.images<2)h.pump();
  assert(h.dbufs==2&&native.arms==2&&native.armsDirect==2&&native.releases==2&&s->directPictures==2);
  // 3: do-not-output: no destination is fetched, the arena slot is armed, the picture completes without an image.
  assert(!h.submitFrame(s->uuid,h.token(3),3,11));
  while(h.empties<1)h.pump();
  assert(h.dbufs==2&&native.arms==3&&native.armsDirect==2&&native.plans==2&&native.releases==3&&!held());
  // 4: NOSHOW returns a RAW loan. End its write lock at FBD and keep the lookup for reuse.
  native.noShow=true;
  assert(!h.submitFrame(s->uuid,h.token(4),4));
  while(h.empties<2)h.pump();
  assert(h.dbufs==3&&native.arms==4&&native.armsDirect==3&&h.images==2&&held()==1&&s->directHeld);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.locked&&lookup.locks==3&&lookup.unlocks==3);}
  // 5: the next picture takes that destination with a fresh write lock and no second Dbuf.
  native.noShow=false;
  assert(!h.submitFrame(s->uuid,h.token(5),5));
  while(h.images<3)h.pump();
  assert(h.dbufs==3&&native.arms==5&&native.armsDirect==4&&!held()&&!s->directHeld&&s->directPictures==3);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.locked&&lookup.locks==4&&lookup.unlocks==4&&lookup.released==3);}
  // 6: the attributed corrupt drop: no FBD ever comes, so the completion is the memory-less no-output
  // record (no loan, frame_release never runs) and the armed slot is consumed with it. The held
  // destination and its write lock survive for the next picture.
  native.drop=true;
  assert(!h.submitFrame(s->uuid,h.token(6),6));
  while(h.empties<3)h.pump();
  assert(h.dbufs==4&&native.arms==6&&native.armsDirect==5&&native.releases==5&&!native.loans&&h.images==3);
  assert(s->directHeld&&held()==1);   // the drop keeps its fetched destination, exactly like NOSHOW
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.locked&&lookup.locks==5&&lookup.unlocks==4);}
  // 7: the next picture takes that held destination: no second Dbuf, no second lock, arming proceeds.
  native.drop=false;
  assert(!h.submitFrame(s->uuid,h.token(7),7));
  while(h.images<4)h.pump();
  assert(h.dbufs==4&&native.arms==7&&native.armsDirect==6&&native.releases==6&&!held()&&!s->directHeld&&s->directPictures==4);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.locked&&lookup.locks==5&&lookup.unlocks==5&&lookup.released==4);}
  // 8: the layout is refused: the arena slot is armed; this model has no pixels to copy, so stop before the FBD.
  native.plan=1;native.hold=true;   // the picture never comes back
  assert(!h.submitFrame(s->uuid,h.token(8),8));
  while(native.arms<8){h.pump(false);std::this_thread::yield();}
  assert(h.dbufs==5&&native.armsDirect==6&&native.plans==7);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.locked&&lookup.held==1);}   // looked up for the copy, not locked
  // Invalidate with a destination held and a picture in the hardware: one terminal error, everything released.
  h.invalidating=true;h.allowEmpty=false;h.requestType(cc("dinv"),140);
  while(!h.dinvReplies){if(h.pump(false)){}else std::this_thread::yield();}
  h.workerThread.join();h.drain();
  assert(h.dinvStatus==0&&!h.pending&&h.errors==1&&native.closes==1&&!native.loans&&native.cancelled);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held&&!lookup.locked&&lookup.closed==1);}
  for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
  assert(h.client->stats().frames == before+4);
  assert(latencyCount(s->latency,timing::FbdDirect)==4 && latencyCount(s->latency,timing::FbdCopy)==0);
  assert(latencyCount(s->latency,timing::ReadyAck)==4);
  IOMemoryDescriptor::allowInOut=false;
  std::printf("VT direct host PASS real-worker Dbuf-before-submit in-place %u no-output %u kept-destination 1 refused-layout 1 "
              "cancel-with-destination 1 arms %u Dbuf %u\n",s->directPictures,s->directEmpty,unsigned(native.arms),h.dbufs);
}

static void retainedPoolCase(bool direct){
  Harness h;h.drain();native.reset();
  native.direct=direct;native.plan=0;native.copyImages=!direct;native.submitLimit=3;
  IOMemoryDescriptor::allowInOut=true;
  {
    std::lock_guard<std::mutex> l(lookup.mutex);
    lookup.proceed=true;lookup.locked=false;
    lookup.held=lookup.invalidated=lookup.released=lookup.closed=lookup.locks=lookup.unlocks=0;
  }
  auto *s=h.session();s->direct=direct;s->pipeline=true;
  auto *surfaces=new TestSurface;surfaces->pooled=true;s->surfaces=surfaces;
  h.allowEmpty=true;
  const auto pressure=__atomic_load_n(&piano_video_direct_pool_pressure,__ATOMIC_RELAXED);
  const auto unavailable=__atomic_load_n(&piano_video_direct_dbuf_unavailable,__ATOMIC_RELAXED);
  const auto missing=__atomic_load_n(&piano_video_direct_missing_destination,__ATOMIC_RELAXED);

  h.dbufError=kPoolAllocationThreshold;
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.launch();
  // Empty completions ACK in Harness::pump, so pressure removes one credit normally.
  while(h.empties<1)h.pump();
  h.dbufError=kDecodeError;
  assert(!h.submitFrame(s->uuid,h.token(2),2));
  while(h.empties<2)h.pump();
  h.dbufError=0;
  assert(!h.submitFrame(s->uuid,h.token(3),3));
  while(!h.images)h.pump();
  h.closeClient();h.workerThread.join();

  assert(h.dbufs==3&&h.errors==2&&native.submits==3&&native.closes==1);
  assert(__atomic_load_n(&piano_video_direct_pool_pressure,__ATOMIC_RELAXED)==pressure+1);
  assert(__atomic_load_n(&piano_video_direct_dbuf_unavailable,__ATOMIC_RELAXED)==unavailable+2);
  assert(__atomic_load_n(&piano_video_direct_missing_destination,__ATOMIC_RELAXED)==missing+2);
  IOMemoryDescriptor::allowInOut=false;
  std::printf("VT retained pool PASS: %s, threshold 1, unavailable 2, missing 2, recovered 1 image\n",direct?"direct":"copy");
}

static void serialDirectCloseCase(bool confirmed=true,bool invalidate=false,bool restoreFailed=false){
  Harness h;h.drain();native.reset();
  native.direct=true;native.plan=0;native.hold=true;native.submitLimit=1;
  native.dmaStopped=confirmed;
  native.closeStatus=confirmed&&!restoreFailed?0:-1;
  IOMemoryDescriptor::allowInOut=true;
  {
    std::lock_guard<std::mutex> l(lookup.mutex);
    lookup.proceed=true;lookup.locked=false;
    lookup.held=lookup.invalidated=lookup.released=lookup.closed=lookup.locks=lookup.unlocks=0;
  }
  auto *s=h.session();s->direct=true;s->pipeline=false;s->surfaces=new TestSurface;
  native.beforeClose=[]{
    std::lock_guard<std::mutex> l(lookup.mutex);
    assert(native.armedDirect&&lookup.held==1&&lookup.locked&&lookup.unlocks==0);
  };
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.launch();
  while(!h.dbufs)h.pump();
  const auto deadline=nowMs()+3000;
  while(!native.armed){assert(nowMs()<deadline);std::this_thread::yield();}
  if(invalidate){
    h.invalidating=true;h.requestType(cc("dinv"),140);
    while(!h.dinvReplies)h.pump();
    assert(h.dinvStatus==(restoreFailed?kDecodeError:0));
  }else h.closeClient();
  h.workerThread.join();
  assert(native.closes==1);
  if(confirmed){
    assert(lookup.unlocks==1&&!lookup.locked&&!lookup.held&&lookup.closed==1);
  }else{
    assert(quarantinedSurfaceClient&&!lookup.unlocks&&lookup.held==1&&lookup.locked&&!lookup.closed);
    // The model ends at reboot and can discard its retained client.
    OSSafeReleaseNULL(quarantinedSurfaceClient);
  }
  IOMemoryDescriptor::allowInOut=false;
  std::printf("VT serial direct close PASS: %s mid-DMA, CLOSE confirmed %u, restore failed %u\n",
              invalidate?"invalidate":"client death",unsigned(confirmed),unsigned(restoreFailed));
}

// The attributed corrupt drop reaches the non-direct worker as the memory-less no-output completion:
// the NULL-image Demt completes the picture exactly once, frame_release never runs (no RAW loan exists),
// and the session ledger retires through the ordinary Demt ACK.
static void corruptDropCases(){
  Harness h;native.reset();native.submitLimit=1000;h.drain();
  auto *s=h.session();h.allowEmpty=true;
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.drain();
  h.launch();
  while(native.submits<1){h.pump(false);std::this_thread::yield();}
  for(;;){IOLockLock(s->lock);auto *f=s->frames.find(h.token(1));const bool submitted=f&&f->phase==pianovideo::stream::Phase::Submitted;
    IOLockUnlock(s->lock);if(submitted)break;std::this_thread::yield();}
  native.drop=true;
  while(h.empties<1){h.pump(false);std::this_thread::yield();}
  assert(native.releases==0&&!native.loans&&h.dbufs==0&&h.images==0&&h.errors==0&&!h.pending);
  assert(h.completions.at(h.token(1))==1);
  // the Demt ACK round-trips before the ledger record retires
  for(;;){IOLockLock(s->lock);const bool retired=!s->frames.find(h.token(1));IOLockUnlock(s->lock);if(retired)break;std::this_thread::yield();}
  h.invalidating=true;
  h.requestType(cc("dinv"),310);
  while(!h.dinvReplies){h.pump(false);std::this_thread::yield();}
  h.workerThread.join();h.drain();
  assert(h.dinvStatus==0&&native.closes==1&&!native.loans);
  std::printf("VT corrupt-drop host PASS real-worker memory-less no-output non-direct release-skipped ack-retired\n");
}

// Parking (piano_video_vt_park_ms): a client that creates a second decoder while its first is open and idle gets the new
// one (the first stops its worker with the ordinary close and stays addressable); without the switch, or while the first
// has a picture pending, the new decoder is refused as before.
static void parkCases(){
  auto sendTo=[](Harness &h,const uint8_t *uuid,uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);return h.ingress(w,b);
  };
  {
    // Off (piano-video-vt-park=0 or the live switch at 0): refused, counted, the open decoder untouched.
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=0;
    Session *first=h.session();const uint64_t refused=gVt.refusedBusy;
    ++h.epoch;assert(!h.createDecoder());h.drain();
    assert(h.client->session==first&&gVt.refusedBusy==refused+1&&!h.client->parked[0]&&native.closes==0);
    --h.epoch;first->native=0;   // never started natively in this model: nothing to close
    h.requestType(cc("-dec"),160);assert(!h.client->session);
  }
  {
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=1;
    Session *first=h.session();uint8_t old[16];std::memcpy(old,first->uuid,16);
    h.launch();
    // A picture pending: not idle, so the new decoder is refused and the first keeps decoding.
    h.admit(1);const uint64_t refused=gVt.refusedBusy;
    ++h.epoch;assert(!h.createDecoder());
    assert(h.client->session==first&&gVt.refusedBusy==refused+1&&!first->parked);
    --h.epoch;
    {auto *s=first;IOLockLock(s->lock);assert(s->frames.retire(h.token(1)));IOLockUnlock(s->lock);--h.pending;h.completions.erase(h.token(1));}
    h.drain();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    // Idle now: the first decoder parks (worker joined, native session closed once) and the new one is created.
    const uint64_t parked=gVt.parked,created=gVt.created;
    ++h.epoch;assert(!h.createDecoder());h.drain();
    assert(h.workerThread.joinable());h.workerThread.join();
    Session *second=h.client->session;
    assert(second&&second!=first&&h.client->parked[0]==first&&first->parked&&!first->workerRunning&&!first->native);
    assert(gVt.parked==parked+1&&gVt.created==created+1&&native.closes==1&&native.cancelled);
    // The parked decoder: a picture fails alone, capabilities say no, invalidate and -dec are answered and free it.
    const uint64_t frames=gVt.parkedFrames;
    assert(h.submitFrame(old,(uint64_t(h.epoch-1)<<32)|7,7)==kBadState&&gVt.parkedFrames==frames+1);
    h.invalidating=true;
    assert(!sendTo(h,old,cc("dinv"),161));h.drain();
    assert(h.invalidateReplies.count(161)&&h.invalidateReplies[161]==0&&h.client->parked[0]==first);
    assert(!sendTo(h,old,cc("-dec"),162));assert(!h.client->parked[0]&&h.client->session==second);
    // The new decoder is an ordinary one.
    h.requestType(cc("-dec"),163);assert(!h.client->session);
  }
  piano_video_vt_park_ms=0;
  char text[768];piano_video_vt_report(text,sizeof text);
  assert(std::strstr(text,"refused-client-busy")&&std::strstr(text,"parked"));
  std::printf("VT park host PASS off-refused pending-refused idle-parked parked-frame-fails dinv/-dec answered; %s",text);
}

// IRIS-2SESSION (b, machdep.piano_video_retire_wait_ms): a client's second +dec gives its healthy started predecessor up to
// retire-wait ms to go QUIET (nothing pending, owed or rejected, idle >= 100) and then takes the lease through the ordinary
// park; a predecessor that never goes quiet is refused -12910 after the budget; the switch at 0 is today's behaviour.
static void retireWaitCases(){
  auto sendTo=[](Harness &h,const uint8_t *uuid,uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);return h.ingress(w,b);
  };
  auto replyErr=[](Harness &h){
    int32_t err=-1;assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err));return err;
  };
  auto msSince=[](std::chrono::steady_clock::time_point t){
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-t).count();
  };
  {
    // QuickTime-like: the pre-roll decoder holds one pending picture when the second +dec arrives; it drains during
    // the wait, the park runs (worker joined, one close) and the new decoder takes the lease before the budget ends.
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=500;piano_video_vt_retire_wait_ms=250;
    Session *first=h.session();first->leased=first->native;uint8_t old[16];std::memcpy(old,first->uuid,16);
    h.launch();
    h.admit(1);h.drain();   // accepted, answered, pending 1 (the model never delivers it)
    const uint64_t t=h.token(1),parked=gVt.parked,retired2=gVt.retired2nd;
    std::thread drain([&]{
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      IOLockLock(first->lock);assert(first->frames.retire(t));IOLockUnlock(first->lock);
    });
    std::vector<std::string> captured;ioLogCapture=&captured;
    ++h.epoch;const auto begin=std::chrono::steady_clock::now();
    assert(!h.createDecoder());h.drain();
    drain.join();ioLogCapture=nullptr;
    const long long waited=msSince(begin);
    assert(waited<240);   // the wait earned the park; the budget was never hit
    assert(h.workerThread.joinable());h.workerThread.join();
    Session *second=h.client->session;
    assert(second&&second!=first&&h.client->parked[0]==first&&first->parked&&!first->workerRunning);
    assert(gVt.parked==parked+1&&gVt.retired2nd==retired2+1&&native.closes==1&&native.cancelled);
    bool line=false;
    for(const auto &l:captured)
      if(l.rfind("vt: client 1 second +dec: retired quiet session ",0)==0&&l.find(" ms\n")!=std::string::npos)line=true;
    assert(line);
    char report[1024];piano_video_vt_report(report,sizeof report);
    char expect[96];
    std::snprintf(expect,sizeof expect,"retired-on-second-dec %llu quiet-wait-timeouts %llu",
      (unsigned long long)gVt.retired2nd,(unsigned long long)gVt.quietTimeouts);
    assert(std::strstr(report,expect));
    // cleanup: the parked predecessor is -dec'd away, the new decoder is an ordinary one.
    assert(!sendTo(h,old,cc("-dec"),164));assert(!h.client->parked[0]);
    h.requestType(cc("-dec"),165);assert(!h.client->session);
  }
  {
    // Never quiet: the pre-roll picture stays pending; the budget expires and the second +dec is refused -12910,
    // counted, with the predecessor untouched (it still owns the slot and the lease).
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=500;piano_video_vt_retire_wait_ms=250;
    Session *first=h.session();first->leased=first->native;
    h.launch();h.admit(1);h.drain();
    const uint64_t t=h.token(1),refused=gVt.refusedBusy,timeouts=gVt.quietTimeouts,parked=gVt.parked;
    ++h.epoch;const auto begin=std::chrono::steady_clock::now();
    assert(!h.createDecoder());
    const long long waited=msSince(begin);
    assert(waited>=240&&waited<3000);   // the full budget (ms truncation costs one poll granule), then the refusal
    assert(replyErr(h)==kUnsupported);
    assert(h.client->session==first&&!first->parked&&!first->stopping&&
      gVt.refusedBusy==refused+1&&gVt.quietTimeouts==timeouts+1&&gVt.parked==parked&&native.closes==0);
    // cleanup: -dec fences the running worker; the removal reaps it once the worker has joined.
    h.removeUuid(first->uuid);assert(h.client->session==first);
    h.workerThread.join();h.drain();
    h.removeUuid(first->uuid);assert(!h.client->session);
    (void)t;
  }
  {
    // The switch at 0: today's behaviour exactly. While park-ms is unmet the second +dec is refused at once
    // (no 250 ms wait, no counter); once the predecessor is idle past park-ms it parks through the old log line.
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=60;piano_video_vt_retire_wait_ms=0;
    Session *first=h.session();first->leased=first->native;uint8_t old[16];std::memcpy(old,first->uuid,16);
    h.launch();h.admit(1);h.drain();
    const uint64_t t=h.token(1),refused=gVt.refusedBusy,timeouts=gVt.quietTimeouts,retired2=gVt.retired2nd;
    ++h.epoch;const auto begin=std::chrono::steady_clock::now();
    assert(!h.createDecoder());
    assert(msSince(begin)<100&&replyErr(h)==kUnsupported);   // immediate, no drain wait
    assert(gVt.refusedBusy==refused+1&&gVt.quietTimeouts==timeouts&&gVt.retired2nd==retired2&&!first->parked);
    --h.epoch;
    {IOLockLock(first->lock);assert(first->frames.retire(t));IOLockUnlock(first->lock);}
    h.drain();
    std::this_thread::sleep_for(std::chrono::milliseconds(70));
    const uint64_t parked=gVt.parked;
    std::vector<std::string> captured;ioLogCapture=&captured;
    ++h.epoch;assert(!h.createDecoder());h.drain();
    ioLogCapture=nullptr;
    assert(h.workerThread.joinable());h.workerThread.join();
    assert(h.client->parked[0]==first&&gVt.parked==parked+1&&gVt.quietTimeouts==timeouts&&gVt.retired2nd==retired2);
    bool oldLine=false;
    for(const auto &l:captured)
      if(l.find("decoder parked after ")!=std::string::npos&&l.find("second +dec")==std::string::npos)oldLine=true;
    assert(oldLine);
    assert(!sendTo(h,old,cc("-dec"),166));assert(!h.client->parked[0]);
    h.requestType(cc("-dec"),167);assert(!h.client->session);
  }
  piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;   // the defaults the rest of the suite runs against
  std::printf("VT retire-wait host PASS drain-accepted-before-budget never-quiet-refused-%d-after-budget sysctl0-immediate-refuse-old-park-line; "
    "retired-on-second-dec %llu quiet-wait-timeouts %llu\n",kUnsupported,(unsigned long long)gVt.retired2nd,(unsigned long long)gVt.quietTimeouts);
}

// IRIS-LEASE: a decoder whose worker self-exited on a session error must not hold the client's
// one-decoder slot forever. The client's next +dec reclaims the dead session like an abandoned one
// (independent of park-ms, which is 0 here) and the new decoder is created against the freed lease.
static void erroredRetireCase(){
  Harness h;native.reset();h.drain();
  Session *first=h.session();first->leased=first->native;   // dsta records it in the real path
  const uint64_t retired=gVt.retired,created=gVt.created;
  h.launch();
  native.failPoll=1;   // one kErrHfi through the poll: the worker fails at stage 70 and runs its epilogue
  h.workerThread.join();
  IOLockLock(first->lock);
  assert(first->firstError==-19&&!first->workerRunning&&!first->native);
  IOLockUnlock(first->lock);
  assert(h.client->session==first&&native.closes==1);   // the dead session still holds the slot
  ++h.epoch;
  assert(!h.createDecoder());h.drain();
  Session *second=h.client->session;
  // The freed first may be reused for second at the same address; the fresh fields prove the replacement.
  assert(second&&!second->started&&!second->leased&&!second->native&&second->firstError==0);
  assert(gVt.retired==retired+1&&gVt.created==created+1);
  char text[768];piano_video_vt_report(text,sizeof text);
  assert(std::strstr(text,"lease-recovered 0"));   // the lease decision belongs to the kernel close; the stub never recovers one
  h.requestType(cc("-dec"),170);assert(!h.client->session);
}

// G16 (piano_video_au_4m): the real worker path refuses a realistic 1.4 MiB AVC IDR at the 1 MiB AU cap (counted au-over-cap,
// the size recorded as largest-au). With the switch on the same AU is accepted: the 4 MiB staging holds the normalized AU and
// the model's submit checks it at the cap in force before submitting it.
static void au4mCases(){
  Harness h;native.reset();
  auto *s=h.session();
  struct SliceBits {
    std::vector<uint8_t> raw;unsigned bit=0;
    void put(uint32_t value,unsigned n){for(unsigned i=n;i;--i){if(!bit)raw.push_back(0);raw.back()|=((value>>(i-1))&1)<<(7-bit);bit=(bit+1)&7;}}
    void ue(uint32_t value){++value;unsigned bits=0;for(auto v=value;v;v>>=1)++bits;put(0,bits-1);put(value,bits);}
    std::vector<uint8_t> nal(uint8_t header){put(1,1);while(bit)put(0,1);
      std::vector<uint8_t> out{header};unsigned zeros=0;
      for(auto b:raw){if(zeros>=2&&b<=3){out.push_back(3);zeros=0;}out.push_back(b);zeros=b?0:zeros+1;}return out;}
  };
  auto largeAu=[&](const pianovideo::avc::Config &c){   // SPS/PPS of the session plus one IDR NAL with a 1.4 MB slice payload
    SliceBits bits;bits.ue(0);bits.ue(7);bits.ue(0);bits.put(0,c.s.frameBits);bits.ue(0);if(!c.s.pocType)bits.put(0,c.s.pocBits);
    for(unsigned i=0;i<1400000;++i)bits.put(0x80,8);
    auto idr=bits.nal(0x65);
    std::vector<uint8_t> au;
    auto push=[&](const uint8_t *p,uint32_t n){au.push_back(uint8_t(n>>24));au.push_back(uint8_t(n>>16));au.push_back(uint8_t(n>>8));au.push_back(uint8_t(n));au.insert(au.end(),p,p+n);};
    push(c.sps,c.spsBytes);push(c.pps,c.ppsBytes);push(idr.data(),uint32_t(idr.size()));
    return au;
  };
  const auto au=largeAu(s->config.avc);
  assert(au.size()>contract::kMaxAuBytes&&au.size()<contract::kMaxAuBytesWide);
  const uint64_t overCap=gVt.refusedAuCap;
  piano_video_au_4m=0;
  assert(h.submitLargeFrame(s->uuid,h.token(9),9,au)==kBadData);   // today: the 1 MiB bound refuses the realistic IDR
  assert(gVt.largestAu==au.size()&&gVt.refusedAuCap==overCap+1);
  piano_video_au_4m=1;
  assert(!h.submitLargeFrame(s->uuid,h.token(10),10,au));
  h.drain();assert(h.admissions==1);   // the selector returned the accept reply itself (window open, oldest admission)
  const unsigned submits=unsigned(native.submits);
  h.launch();
  while(unsigned(native.submits)==submits){h.pump(false);std::this_thread::yield();}
  h.invalidating=true;h.requestType(cc("dinv"),141);
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();h.drain();
  assert(h.dinvStatus==0&&!h.pending&&h.errors==1&&native.closes==1&&!native.loans&&native.cancelled);
  assert(h.acknowledge(h.terminalHeaders.front())==-1);
  char wideText[1024];piano_video_vt_report(wideText,sizeof wideText);   // the cap in force while the switch is on
  assert(std::strstr(wideText,"au-cap 4194304"));
  // The message-size gate is its own counter, counted before the header parse.
  const uint64_t messageRefused=gVt.refusedMessage;
  const std::vector<uint8_t> huge(size_t(contract::kMaxMessageBytes)+1,0);
  assert(h.ingress(huge.data(),uint32_t(huge.size()))==-1&&gVt.refusedMessage==messageRefused+1);
  piano_video_au_4m=0;
  char text[1024];piano_video_vt_report(text,sizeof text);
  assert(std::strstr(text,"au-cap 1048576")&&std::strstr(text,"au-refused-over-cap 1")&&std::strstr(text,"message-refused 1"));
  std::printf("VT au-4m host PASS narrow-refused-counted largest-au %llu wide-accepted worker-submitted-normalized wide-cap-reported message-refused-counted; %s",
    (unsigned long long)gVt.largestAu,text);
}

// IINA.md: FFmpeg/mpv dfrms carry no ssiz/stia (their sample buffers have 0 size and 0 timing
// entries, so Apple's serializer sends nsmp+sdat only). They are admitted through the production
// ingress and taken by the worker like the QuickTime shape; the acceptance note is logged once
// per session; present-but-wrong atoms keep their byte-exact refusals.
static void ffmpegSampleCases(){
  Harness h;native.reset();native.submitLimit=1000;h.drain();
  auto *s=h.session();
  std::vector<std::string> captured;ioLogCapture=&captured;
  auto noteCount=[&]{return unsigned(std::count(captured.begin(),captured.end(),
    "vt: dfrm without ssiz/stia (FFmpeg-style sample): accepted\n"));};
  assert(!h.submitFrameNoTable(s->uuid,h.token(1),1));
  assert(!h.submitFrameNoTable(s->uuid,h.token(2),2));
  h.drain();
  assert(s->frames.accepted==2&&s->frames.pending==2&&h.admissions==2&&h.pending==2);
  assert(noteCount()==1);   // once per session, not at the picture rate
  // The byte-exact refusals stay: ssiz above the sdat length, stia with a wrong length.
  assert(h.submitFrame(s->uuid,h.token(3),3,9,1,72)==kBadData);
  assert(h.submitFrame(s->uuid,h.token(4),4,9,0,71)==kBadData);
  assert(unsigned(std::count_if(captured.begin(),captured.end(),[](const std::string &l){
    return l.find("decision sample-metadata status -12909")!=std::string::npos;}))==2);
  // The scripted native peer takes both AUs: the worker submits them normalized at the cap
  // in force, exactly as it does for the QuickTime shape.
  h.launch();
  // Wait for the phases, not the submit count alone: the worker re-acquires the
  // session lock after the native call and marks Submitted, so a submit-count
  // wait can observe the window in between.
  for (;;) {
    IOLockLock(s->lock);
    const bool done = unsigned(native.submits)>=2 &&
      s->frames.find(h.token(1))->phase==pianovideo::stream::Phase::Submitted &&
      s->frames.find(h.token(2))->phase==pianovideo::stream::Phase::Submitted;
    IOLockUnlock(s->lock);
    if (done) break;
    h.pump(false);std::this_thread::yield();
  }
  IOLockLock(s->lock);
  assert(s->frames.find(h.token(1))->phase==pianovideo::stream::Phase::Submitted);
  assert(s->frames.find(h.token(2))->phase==pianovideo::stream::Phase::Submitted);
  IOLockUnlock(s->lock);
  h.invalidating=true;h.holdAck=true;
  h.requestType(cc("dinv"),200);
  while(h.terminalHeaders.empty())h.pump();
  assert(native.cancelled&&native.closes==1&&!native.loans&&native.submits==2);
  h.holdAck=false;
  assert(!h.acknowledge(h.terminalHeaders.front()));   // releases the worker; pump ACKs the rest
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();h.drain();
  assert(h.dinvStatus==0&&!h.pending&&h.errors==2);
  for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
  // The note belongs to the session: a new session logs it again for its own FFmpeg-shaped dfrm.
  h.nextEpoch(220);
  assert(!h.submitFrameNoTable(h.session()->uuid,h.token(5),5));h.drain();
  assert(noteCount()==2&&h.session()->frames.accepted==1&&h.admissions==3);
  h.session()->native=0;   // the model's placeholder handle: nothing to close at teardown
  ioLogCapture=nullptr;
}

static void deadlineCases(){
  for(bool expired:{false,true}){
    Harness h;native.reset();testClockMs=1000;h.admit(1);h.drain();h.invalidating=true;h.holdAck=true;
    auto *s=h.session();s->workerRunning=true;h.requestType(cc("dinv"),115);
    assert(s->invalidateDeadline==1900);
    WorkerSleepGate gate;
    h.workerThread=std::thread([&]{
      beforeKernelSleep=[&]{gate.pause();};
      worker(s,0);
    });
    while(h.terminalHeaders.empty())h.pump();
    gate.wait();
    testClockMs=s->invalidateDeadline-(expired?0:1);
    assert(!h.acknowledge(h.terminalHeaders.front()));
    IOLockLock(s->lock);assert(s->guest.replied&&!s->replyError);IOLockUnlock(s->lock);
    gate.resume();
    while(!h.dinvReplies)h.pump();
    h.workerThread.join();h.drain();testClockMs=0;
    assert(h.dinvStatus==(expired?kDecodeError:0)&&h.errors==1&&!h.pending&&s->frames.cancelled==1);
    assert(h.acknowledge(h.terminalHeaders.front())==-1&&native.closes==1);
  }
}

static void failureCases(){
  // An image already delivered before the fence may still owe its ACK. Join
  // that ACK without replacing its successful Demt with a second completion.
  {Harness h;native.reset();h.admit(1);auto *s=h.session();s->current=s->currentAccepted=true;s->currentToken=h.token(1);
    h.holdAck=true;const uint8_t uuid[16]={1};emitFrame(s,0,uuid);h.drain();assert(h.images==1&&!h.pending);
    const Header delivered={cc("Demt"),FlagHostRequest,{},s->guest.request};
    Header ack=delivered;std::memcpy(ack.uuid,s->uuid,16);
    h.invalidating=true;s->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(s,0);});
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!native.closes){assert(std::chrono::steady_clock::now()<deadline);IOSleep(1);}
    h.drain();assert(!h.dinvReplies);Header wrong=ack;++wrong.request;assert(h.acknowledge(wrong)==-1);
    wrong=ack;wrong.uuid[0]^=1;assert(h.acknowledge(wrong)==-1);
    assert(!h.acknowledge(ack));while(!h.dinvReplies)h.pump();h.workerThread.join();
    assert(h.dinvStatus==0&&h.images==1&&!h.errors&&!h.pending);
  }
  // A failed enqueue or a nonzero guest ACK cannot produce a successful dinv,
  // retry an already delivered message, or keep native/surface loans alive.
  for(int ackError:{kBadState,INT32_MAX,0}){
    const bool sendFailure=ackError==0;
    Harness h;native.reset();h.admit(1);h.drain();h.invalidating=true;h.failSend=sendFailure;
    h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(h.session(),0);});
    while(!h.dinvReplies)h.pump(true,ackError);h.workerThread.join();
    assert(h.dinvStatus==kDecodeError&&h.errors==(sendFailure?0u:1u)&&native.closes==1);
  }
  // A lost ACK is bounded by the aggregate invalidate deadline (900 ms, inside
  // Apple's 1.1 s timeout), even though the ordinary guest deadline is 2 s.
  {Harness h;native.reset();h.admit(1);h.drain();h.invalidating=true;h.dropAck=true;
    h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(h.session(),0);});
    while(!h.dinvReplies)h.pump();h.workerThread.join();assert(h.dinvStatus==kDecodeError&&h.errors==1);}
  // Client destruction abandons a lost peer instead of spending its ACK budget.
  {Harness h;native.reset();h.admit(1);h.drain();h.invalidating=true;h.holdAck=true;
    h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(h.session(),0);});
    while(h.terminalHeaders.empty())h.pump();teardown(h.session());h.workerThread.join();h.drain();assert(!h.dinvReplies);}
  // Held async admissions and synchronous originals have their original reply
  // owner. They get no second error Demt on invalidate.
  for(uint32_t flags:{0u,9u}){
    Harness h;native.reset();h.admit(1,flags,true);h.drain();h.invalidating=true;
    h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(h.session(),0);});
    while(!h.dinvReplies)h.pump();h.workerThread.join();assert(h.dinvStatus==0&&h.originalErrors==1&&!h.errors&&!h.pending);
  }
}
static void emptyEncoderInventory(){
  Harness h(false);
  const uint8_t uuid[16]={1};
  uint8_t bytes[128];Writer w(bytes,sizeof bytes);
  w.header(cc("encs"),FlagRequest,uuid,900);w.u32(cc(",ver"),6);
  assert(!h.ingress(w,bytes));
  assert(h.messages.size()==1);
  const auto &reply=h.messages.front();
  Header hdr;Param list;int32_t version=0;
  assert(header(reply.data(),uint32_t(reply.size()),hdr)&&hdr.type==cc("encs")&&hdr.flags==FlagReply&&hdr.request==900);
  assert(!memcmp(hdr.uuid,uuid,sizeof uuid)&&!h.session());
  assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",ver"),version)&&version==6);
  assert(param(reply.data(),uint32_t(reply.size()),cc(",enc"),list)&&list.type==cc("=pls"));
  Plist plist;uint8_t empty[64];
  const auto size=plist.write(plist.array(nullptr,0),empty,sizeof empty);
  assert(size&&list.size==size&&!memcmp(list.value,empty,size));
}

static void encoderOffDispatch()
{
  for (const char *args : {"", "piano-video=6 piano-video-enc=0", "piano-video-enc=0 piano-video-enc-vt=1"})
    assert(!pianovideo::enc::bootEnabled(args));
  for (bool withDecoder : {false, true}) {
    native.reset();
    Harness h(withDecoder);
    Session *const decoder = h.session();
    const uint32_t decoderId = decoder ? decoder->native : 0;
    const uint8_t unrelated[16] = {1};
    const uint8_t *uuid = decoder ? decoder->uuid : unrelated;
    h.messages.clear();
    const uint32_t sessions = droidvm_vthost_sessions, framesIn = droidvm_vthost_frames_in;
    auto request = [&](uint32_t type, uint64_t id) {
      uint8_t bytes[256];
      Writer w(bytes, sizeof bytes);
      w.header(type, FlagRequest, uuid, id);
      if (type == cc("+enc")) {
        Plist plist;
        w.u32(cc(",ver"), 6);
        w.s32(cc(",cod"), int32_t(cc("avc1")));
        w.plist(cc(",cid"), plist, plist.string("com.unixnu.pianovideo.encoder"));
      }
      assert(!h.ingress(w, bytes) && h.messages.size() == 1);
      auto reply = std::move(h.messages.front());
      h.messages.pop_front();
      Header header;
      assert(vtwire::header(reply.data(), uint32_t(reply.size()), header) && header.type == type &&
             header.flags == FlagReply && header.request == id && !memcmp(header.uuid, uuid, 16));
      return reply;
    };
    const auto inventory = request(cc("decs"), 901);
    const auto properties = decoder ? request(cc("dsup"), 902) : std::vector<uint8_t>{};
    uint64_t id = 903;
    for (uint32_t type : {cc("+enc"), cc("esta"), cc("Epba"), cc("epfr"), cc("efrm"), cc("ecfr"), cc("einv")}) {
      const auto reply = request(type, id++);
      int32_t error = 0;
      assert(paramS32(reply.data(), uint32_t(reply.size()), cc(",err"), error));
      assert(error == (decoder ? -12900 : kBadState));   // Unknown request on an owned decoder UUID.
    }
    assert(request(cc("decs"), 901) == inventory);
    if (decoder) assert(request(cc("dsup"), 902) == properties);
    assert(h.session() == decoder && droidvm_vthost_sessions == sessions && droidvm_vthost_frames_in == framesIn);
    assert(!native.opens && !native.prepares && !native.submits && !native.closes && !native.loans && !native.cancelled);
    if (decoder) {
      assert(decoder->native == decoderId && decoder->started && !decoder->stopping &&
             !decoder->workerRunning && !decoder->frames.pending);
      // Retire the harness's pre-started native reservation after checking parity.
      piano_video_native_cancel(decoderId);
      const auto reply = request(cc("dinv"), id);
      int32_t error = 0;
      assert(paramS32(reply.data(), uint32_t(reply.size()), cc(",err"), error) && !error && native.closes == 1);
    }
  }
}

// Independent reader for the bplist the host emits: check the nested inventory graph, not string substrings.
struct InventoryView {
  const uint8_t *p;uint32_t n;uint64_t count,top,table;unsigned offsetBytes;
  InventoryView(const uint8_t *bytes,uint32_t size):p(bytes),n(size){
    assert(n>=40&&!memcmp(p,"bplist00",8));const uint8_t *t=p+n-32;
    offsetBytes=t[6];assert(offsetBytes&&offsetBytes<=8&&t[7]==1);
    count=vtwire::be64(t+8);top=vtwire::be64(t+16);table=vtwire::be64(t+24);
    assert(top<count&&table+count*offsetBytes<=n-32);
  }
  uint64_t offset(uint64_t id)const{assert(id<count);uint64_t at=0;for(unsigned i=0;i<offsetBytes;++i)at=(at<<8)|p[table+id*offsetBytes+i];assert(at<table);return at;}
  uint8_t marker(uint64_t id)const{assert(id<count);return p[offset(id)];}
  const uint8_t *body(uint64_t id,unsigned kind,uint64_t &length)const{
    uint64_t at=offset(id);const uint8_t tag=p[at++];assert((tag>>4)==kind);length=tag&15;
    if(length==15){const unsigned bytes=1u<<(p[at++]&15);length=0;for(unsigned i=0;i<bytes;++i)length=(length<<8)|p[at++];}
    assert(at+length<=table);return p+at;
  }
  bool string(uint64_t id,const char *value)const{uint64_t bytes;const uint8_t *b=body(id,5,bytes);return strlen(value)==bytes&&!memcmp(b,value,bytes);}
  bool has(uint64_t dict,const char *name)const{uint64_t size;const uint8_t *b=body(dict,13,size);for(uint64_t i=0;i<size;++i)if(string(b[i],name))return true;return false;}
  uint64_t members(uint64_t dict)const{uint64_t size;body(dict,13,size);return size;}   // the keys a dictionary carries
  uint64_t key(uint64_t dict,const char *name)const{assert(has(dict,name));uint64_t size;const uint8_t *b=body(dict,13,size);for(uint64_t i=0;i<size;++i)if(string(b[i],name))return b[size+i];return 0;}
  int64_t integer(uint64_t id)const{uint64_t at=offset(id);assert(p[at]==0x13);return int64_t(vtwire::be64(p+at+1));}
};

static void checkVp9Capabilities(const InventoryView &view, uint64_t caps) {
  uint64_t profiles;
  const auto *ids = view.body(view.key(caps, "VTSupportedProfiles"), 10, profiles);
  assert(profiles == 1 && view.integer(ids[0]) == 0);
  const auto support = view.key(view.key(caps, "VTPerProfileSupport"), "0");
  assert(view.marker(view.key(support, "VTIsHardwareAccelerated")) == 9);
  assert(!view.has(support, "VTMaxDecodeLevel") && !view.has(support, "VTMaxPlaybackLevel"));
}

// piano-video-codecs=MASK (bit0 vp09, bit1 av01): the stub codec lane. mask 0 is exactly today's behaviour — the query
// is unsupported, nothing is logged, nothing is counted, and the decs inventory keeps the two qualified entries byte for byte.
// An offered fourcc is answered as supported by the codec query, advertised in the decs inventory (so VideoToolbox has a PV
// candidate to select), gets a decoder, and its session create (dsta) is logged once and refused with the unsupported-format
// status; the ask is counted in machdep.piano_video_vt_state. No native session is opened: VT falls back to software with the
// core untouched.
static void codecMaskCases(){
  struct Case{uint32_t mask,fourcc;bool offered;};
  const Case cases[]={
    {0,cc("vp09"),false},{0,cc("av01"),false},       // off: exactly today's behaviour, both fourccs refused
    {1,cc("vp09"),true},{1,cc("av01"),false},        // bit0 offers vp09 only
    {2,cc("vp09"),false},{2,cc("av01"),true},        // bit1 offers av01 only
    {3,cc("vp09"),true},{3,cc("av01"),true},         // both offered
  };
  for(const Case &c:cases){
    piano_video_codecs_mask=c.mask;
    Harness h(false);native.reset();
    std::vector<std::string> captured;ioLogCapture=&captured;
    const uint64_t vp09=gVt.vp09Asked,av01=gVt.av01Asked,created=gVt.created;
    // The codec query: supported for an offered fourcc (with the stub's metadata), unsupported otherwise.
    h.messages.clear();h.codecQuery(c.fourcc);
    const auto &reply=h.messages.back();int32_t err=0;Param caps;
    assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",err"),err)&&err==(c.offered?0:kUnsupported));
    const bool hasCaps=param(reply.data(),uint32_t(reply.size()),cc(",dca"),caps);
    assert(hasCaps==c.offered);
    if(!c.offered)assert(std::none_of(captured.begin(),captured.end(),[](const std::string &l){return l.find("vid-vp9")!=std::string::npos;}));
    else{
      Header hdr;int32_t version=0;
      assert(header(reply.data(),uint32_t(reply.size()),hdr)&&hdr.type==cc("dcap")&&hdr.flags==FlagReply&&hdr.request==10);
      assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",ver"),version)&&version==6);
      assert(param(reply.data(),uint32_t(reply.size()),cc(",dca"),caps)&&caps.type==cc("=pls"));
      // The offered fourcc gets a decoder, and its session create is logged once and refused cleanly.
      h.messages.clear();
      assert(!h.createDecoder(c.fourcc)&&h.session()&&h.session()->selectedCodec==c.fourcc);
      assert(!h.startStub(c.fourcc,1920,1080));
      const auto &start=h.messages.back();
      assert(paramS32(start.data(),uint32_t(start.size()),cc(",err"),err)&&err==kUnsupported);
      // The clean refusal is the unsupported-format one: the decoder stays attached but unstarted with no native lease,
      // and the client's -dec frees it (VideoToolbox has taken its software decoder for this session).
      assert(h.session()&&!h.session()->started&&!h.session()->native&&h.session()->selectedCodec==c.fourcc);
      assert(!native.opens&&!native.prepares&&!native.closes&&!native.cancelled);
      h.messages.clear();h.requestType(cc("-dec"),31);assert(!h.session());
      char line[160];
      std::snprintf(line,sizeof line,"vid-vp9: dsta request for %c%c%c%c 1920x1080 from pid 1 (stub: refused, piano-video-codecs=%u)\n",
        char(c.fourcc>>24),char((c.fourcc>>16)&255),char((c.fourcc>>8)&255),char(c.fourcc&255),c.mask);
      assert(std::find(captured.begin(),captured.end(),line)!=captured.end());
    }
    // A fourcc no mask offers never gets a decoder, whatever the mask.
    h.messages.clear();
    assert(!h.createDecoder(cc("jpeg"))&&!h.session());
    {int32_t err=0;assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)&&err==kUnsupported);}
    assert(!h.session()&&!native.opens&&gVt.created==created+(c.offered?1u:0u));   // one decoder created and retired per offered fourcc
    const unsigned asked=c.offered?1u:0u;
    assert(gVt.vp09Asked==vp09+(c.fourcc==cc("vp09")?asked:0u)&&gVt.av01Asked==av01+(c.fourcc==cc("av01")?asked:0u));
    char text[768];piano_video_vt_report(text,sizeof text);
    if(!c.mask)assert(!std::strstr(text,"vp09-asked")&&!std::strstr(text,"av01-asked"));
    else{
      char askedText[64];
      std::snprintf(askedText,sizeof askedText,"vp09-asked %llu av01-asked %llu",
        (unsigned long long)gVt.vp09Asked,(unsigned long long)gVt.av01Asked);
      assert(std::strstr(text,askedText));
    }
    ioLogCapture=nullptr;
  }
  piano_video_codecs_mask=0;   // the default the rest of the suite runs against
}

// The decs inventory behind piano-video-codecs. mask 0 is byte for byte today's reply; an offered fourcc becomes a
// candidate VT can register, with the same six keys and rating as the qualified entries, the class id +dec selects and
// the stub's hardware-only capability dictionary. encs never gains a stub entry.
static unsigned codecInventoryCases(){
  struct InvCase{uint32_t mask;uint64_t count;const char *const fourccs[4];};
  const InvCase cases[]={
    {0,2,{"avc1","hvc1",""}},                    // off: exactly the two qualified entries
    {1,3,{"avc1","hvc1","vp09",""}},             // bit0 advertises vp09 only
    {2,3,{"avc1","hvc1","av01",""}},             // bit1 advertises av01 only
    {3,4,{"avc1","hvc1","vp09","av01"}},         // both advertised
  };
  auto request=[](uint32_t type,uint64_t id){
    Harness h(false);native.reset();
    uint8_t b[256],uuid[16]={};Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);assert(!h.ingress(w,b));
    auto reply=std::move(h.messages.front());h.messages.pop_front();return reply;
  };
  // The mask-0 reply, rebuilt here from the contract's own qualified entries rather than from the host's inventory():
  // a golden the driver can drift away from. Same uuid and request id as the requests below, so the bytes compare.
  auto golden=[]{
    uint8_t b[4096],uuid[16]={};vtwire::Plist p;
    const int items[]={pianovideo::vtcontract::inventoryEntry(p,false,false),pianovideo::vtcontract::inventoryEntry(p,true,false)};
    const int list=p.array(items,2);
    Writer w(b,sizeof b);w.header(cc("decs"),FlagReply,uuid,901);w.plist(cc(",dec"),p,list);w.u32(cc(",ver"),6);
    return std::vector<uint8_t>(b,b+w.size());
  };
  piano_video_codecs_mask=0;
  const auto qualified=request(cc("decs"),901);
  assert(qualified==golden());   // what this driver emitted before the stub lane existed, byte for byte
  for(const InvCase &c:cases){
    piano_video_codecs_mask=c.mask;
    const auto reply=request(cc("decs"),901);
    assert(reply.size()<=4096);   // the host's inventory buffer bound; a reply that does not fit fails the send
    int32_t version=0;
    assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",ver"),version)&&version==6);
    Param list;assert(param(reply.data(),uint32_t(reply.size()),cc(",dec"),list)&&list.type==cc("=pls"));
    const InventoryView view(list.value,list.size);
    uint64_t count;const auto *items=view.body(view.top,10,count);
    assert(count==c.count);
    for(uint64_t i=0;i<count;++i){
      const uint64_t entry=items[i];
      uint64_t number;const auto *types=view.body(view.key(entry,"VTCodecType"),10,number);
      assert(number==1&&view.string(types[0],c.fourccs[i]));
      assert(view.members(entry)==6&&view.integer(view.key(entry,"VTRating"))==400&&
        view.marker(view.key(entry,"IsPreferredInternalPlugin"))==8);
      assert(view.string(view.key(entry,"CMClassImplementationName"),
        !strcmp(c.fourccs[i],"hvc1")?"PianoVideo native bounded HEVC Main Main10":
        !strcmp(c.fourccs[i],"vp09")?"PianoVideo native stub VP9":
        !strcmp(c.fourccs[i],"av01")?"PianoVideo native stub AV1":"PianoVideo native bounded AVC High"));
      assert(view.string(view.key(entry,"CMClassImplementationID"),
        !strcmp(c.fourccs[i],"hvc1")?"com.unixnu.pianovideo.decoder.hevc":
        !strcmp(c.fourccs[i],"vp09")?"com.unixnu.pianovideo.decoder.vp9":
        !strcmp(c.fourccs[i],"av01")?"com.unixnu.pianovideo.decoder.av1":"com.unixnu.pianovideo.decoder.avc"));
      const auto cap=view.key(entry,"VTDecoderCapabilities"),per=view.key(cap,"VTPerProfileSupport");
      uint64_t profiles;const auto *profileIds=view.body(view.key(cap,"VTSupportedProfiles"),10,profiles);
      if(i<2){   // the qualified avc1/hvc1, unchanged by the mask
        const bool hevc=!strcmp(c.fourccs[i],"hvc1");
        assert(profiles==(hevc?2u:3u)&&view.integer(profileIds[0])==(hevc?1:66)&&view.integer(profileIds[1])==(hevc?2:77));
        if(!hevc)assert(view.integer(profileIds[2])==100);
        const int level=hevc?120:42;   // the narrow envelopes this driver is qualified for (no wide boot argument here)
        const char *const profiles_[]={hevc?"1":"66",hevc?"2":"77",hevc?nullptr:"100"};
        for(const char *profile:profiles_){
          if(!profile)break;
          const auto support=view.key(per,profile);
          assert(view.marker(view.key(support,"VTIsHardwareAccelerated"))==9&&view.integer(view.key(support,"VTMaxDecodeLevel"))==level);
        }
        continue;
      }
      // The stub's metadata: hardware accelerated on profile 0 and no level, since nothing is decoded and nothing is bounded.
      assert(profiles==1u&&view.integer(profileIds[0])==0);
      const auto support=view.key(per,"0");
      assert(view.marker(view.key(support,"VTIsHardwareAccelerated"))==9&&!view.has(support,"VTMaxDecodeLevel")&&
        !view.has(support,"VTMaxPlaybackLevel"));
    }
    if(!c.mask)assert(reply==golden());   // off: byte for byte the reply this driver produced before the stub lane existed
    else assert(reply.size()>qualified.size());   // on: the candidate is added, never replacing the qualified entries
    // The encoder inventory keeps its own gate: the mask only touches decs.
    const auto encs=request(cc("encs"),902);
    Param enc;assert(param(encs.data(),uint32_t(encs.size()),cc(",enc"),enc)&&enc.type==cc("=pls"));
    const InventoryView encView(enc.value,enc.size);
    uint64_t encCount;encView.body(encView.top,10,encCount);assert(encCount==0);
    piano_video_codecs_mask=0;
  }
  return unsigned(sizeof(cases)/sizeof(*cases));
}

// machdep.piano_video_vp9_native=1 (with piano-video-codecs bit0): the vp09 lane runs native. The codec query answers
// with the native profile-0 dictionary, the decs entry is the native candidate's, an in-envelope dsta opens the session
// (open/prepare/worker like avc1) and a VP9 frame is admitted through the byte-0 walk; an out-of-envelope dsta declines
// V9d-style before any native reservation, and a bare fds (no vpcC) stays a plain rejected format.
static void vp9NativeCases(){
  piano_video_codecs_mask=1;piano_video_vp9_native=1;
  {
    Harness h(false);native.reset();
    std::vector<std::string> captured;ioLogCapture=&captured;
    h.messages.clear();h.codecQuery(cc("vp09"));
    int32_t err=0;Param caps;
    assert(!paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)||!err);
    assert(param(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",dca"),caps));
    // In envelope: the native open/prepare ran, the decoder started, and the client's -dec closed it cleanly.
    h.messages.clear();
    assert(!h.createDecoder(cc("vp09"))&&h.session());
    const uint64_t asked=gVt.vp09Asked;
    assert(!h.startVp9(320,240));
    assert(gVt.vp09Asked==asked+1&&h.session()->started&&native.opens==1&&native.prepares==1);
    // The dsta dimensions reached the config the native prepare consumed (active and coded).
    assert(h.session()->config.s.width==320&&h.session()->config.s.height==240&&
      h.session()->config.s.codedWidth==320&&h.session()->config.s.codedHeight==240);
    bool dstaLine=false,dpbaLine=false;
    for(const auto &l:captured){
      if(l.find("PianoVideoVT VP9: dsta native session")!=std::string::npos&&l.find("codec vp09 profile 0")!=std::string::npos)dstaLine=true;
      if(l.find("PianoVideoVT VP9: Dpba active 320x240")!=std::string::npos)dpbaLine=true;
    }
    assert(dstaLine&&dpbaLine);
    // pump cannot consume the Dpba (no ,err): lift it out of the queue wherever it sits.
    {std::lock_guard<std::mutex> l(h.queueMutex);
     for(auto it=h.messages.begin();it!=h.messages.end();++it){
       Header m;assert(header(it->data(),uint32_t(it->size()),m));
       if(m.type==cc("Dpba")){h.messages.erase(it);break;}
     }}
    // The shim already runs the session's worker (kernelThreadJoinTarget): one submit through the real pump.
    assert(!h.submitFrameVp9(h.session()->uuid,h.token(1),1)&&h.pending==1);
    for(unsigned i=0;i<2000&&native.submits==0;++i)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    h.drain();
    assert(native.submits>=1);   // the shim counts attempts (submitLimit 0 back-pressures every one)
    h.invalidating=true;
    h.requestType(cc("dinv"),36);
    while(!h.invalidateReplies.count(36))h.pump();
    h.workerThread.join();h.drain();
    assert(h.invalidateReplies.at(36)==0&&native.cancelled&&native.closes==1);
    {auto *vp9s=h.session();assert(vp9s&&!vp9s->workerRunning&&!vp9s->native&&!vp9s->frames.pending);}
    h.invalidating=false;
    h.messages.clear();h.requestType(cc("-dec"),361);assert(!h.session());
    // Out of envelope: the V9d-style decline before any native reservation.
    native.reset();
    h.messages.clear();
    assert(!h.createDecoder(cc("vp09"))&&h.session());
    assert(!h.startVp9(3840,2160));
    int32_t err2=0;
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err2)&&err2==kUnsupported);
    assert(!native.opens&&!native.prepares);
    bool declineLine=false;
    for(const auto &l:captured)
      if(l.find("PianoVideoVT VP9 decline")!=std::string::npos&&l.find("native-reserve 0 before-PAS-HFI 1")!=std::string::npos)declineLine=true;
    assert(declineLine);
    h.messages.clear();h.requestType(cc("-dec"),37);assert(!h.session());
    // A bare fds (no vpcC) is a rejected format, not an envelope decline; the core stays untouched.
    native.reset();
    h.messages.clear();
    assert(!h.createDecoder(cc("vp09"))&&h.session());
    const unsigned declined=gVt.declined,rejected=gVt.rejected;
    assert(!h.startStub(cc("vp09"),1280,720));
    assert(!native.opens&&gVt.declined==declined&&gVt.rejected==rejected+1);
    h.messages.clear();h.requestType(cc("-dec"),38);assert(!h.session());
    // The decs entry is the native candidate's; the switch alone changes nothing at mask 0.
    piano_video_codecs_mask=0;
    {Harness g(false);uint8_t b[256],uuid[16]={};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,39);assert(!g.ingress(w,b));
     Param list;assert(param(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",dec"),list));
     const InventoryView view(list.value,list.size);uint64_t count;view.body(view.top,10,count);
     assert(count==2);}   // the two qualified entries only
    piano_video_codecs_mask=1;
    {Harness g(false);uint8_t b[4096],uuid[16]={};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,40);assert(!g.ingress(w,b));
     Param list;assert(param(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",dec"),list));
     const InventoryView view(list.value,list.size);uint64_t count;const auto *items=view.body(view.top,10,count);
     assert(count==3);
     uint64_t number;const auto *types=view.body(view.key(items[2],"VTCodecType"),10,number);
     assert(number==1&&view.string(types[0],"vp09"));
     assert(view.string(view.key(items[2],"CMClassImplementationName"),"PianoVideo native bounded VP9 profile0"));
     assert(view.string(view.key(items[2],"CMClassImplementationID"),"com.unixnu.pianovideo.decoder.vp9"));
     checkVp9Capabilities(view,view.key(items[2],"VTDecoderCapabilities"));}
    ioLogCapture=nullptr;
  }
  piano_video_vp9_native=0;piano_video_codecs_mask=0;   // the defaults the rest of the suite runs against
}

// machdep.piano_video_av1_native: with the switch off, mask bit1's av01 lane stays byte for byte
// the stub refusal — the stub dictionary, the -12910 dsta refusal counted in av01-asked, no native session. With
// the switch on: the native profile-0 dictionary, the native decs entry, an in-envelope dsta opens the session
// (open/prepare/worker like avc1/vp09) and one complete temporal unit is admitted through the OBU walk; an
// out-of-envelope dsta declines V9d-style before any native reservation, and a bare fds (no av1C) stays a plain
// rejected format.
static void av1NativeCases(){
  piano_video_codecs_mask=2;
  {
    // The switch off: today's declined path, byte for byte.
    Harness h(false);native.reset();
    std::vector<std::string> captured;ioLogCapture=&captured;
    h.messages.clear();h.codecQuery(cc("av01"));
    int32_t err=0;Param caps;
    assert(!paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)||!err);
    assert(param(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",dca"),caps));
    h.messages.clear();
    assert(!h.createDecoder(cc("av01"))&&h.session());
    const uint64_t asked=gVt.av01Asked;
    assert(!h.startStub(cc("av01"),320,240));
    assert(gVt.av01Asked==asked+1&&h.session()&&!h.session()->started&&!native.opens&&!native.prepares);
    int32_t err2=0;
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err2)&&err2==kUnsupported);
    char line[160];
    std::snprintf(line,sizeof line,"vid-vp9: dsta request for av01 320x240 from pid 1 (stub: refused, piano-video-codecs=2)\n");
    assert(std::find(captured.begin(),captured.end(),line)!=captured.end());
    h.messages.clear();h.requestType(cc("-dec"),41);assert(!h.session());
  }
  piano_video_av1_native=1;
  {
    Harness h(false);native.reset();
    std::vector<std::string> captured;ioLogCapture=&captured;
    h.messages.clear();h.codecQuery(cc("av01"));
    int32_t err=0;Param caps;
    assert(!paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)||!err);
    assert(param(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",dca"),caps));
    // In envelope: the native open/prepare ran, the decoder started, and the client's dinv closed it cleanly.
    h.messages.clear();
    assert(!h.createDecoder(cc("av01"))&&h.session());
    const uint64_t asked=gVt.av01Asked;
    assert(!h.startAv1(320,240));
    assert(gVt.av01Asked==asked+1&&h.session()->started&&native.opens==1&&native.prepares==1);
    // The dsta dimensions reached the config the native prepare consumed (active and coded).
    assert(h.session()->config.s.width==320&&h.session()->config.s.height==240&&
      h.session()->config.s.codedWidth==320&&h.session()->config.s.codedHeight==240&&
      h.session()->config.s.profile==0&&h.session()->config.s.level==12&&h.session()->config.depth==8);
    bool dstaLine=false,dpbaLine=false;
    for(const auto &l:captured){
      if(l.find("PianoVideoVT AV1: dsta native session")!=std::string::npos&&l.find("codec av01 profile 0")!=std::string::npos)dstaLine=true;
      if(l.find("PianoVideoVT AV1: Dpba active 320x240")!=std::string::npos)dpbaLine=true;
    }
    assert(dstaLine&&dpbaLine);
    {std::lock_guard<std::mutex> l(h.queueMutex);
     for(auto it=h.messages.begin();it!=h.messages.end();++it){
       Header m;assert(header(it->data(),uint32_t(it->size()),m));
       if(m.type==cc("Dpba")){h.messages.erase(it);break;}
     }}
    // The shim already runs the session's worker (kernelThreadJoinTarget): one TU through the real pump.
    assert(!h.submitFrameAv1(h.session()->uuid,h.token(1),1)&&h.pending==1);
    for(unsigned i=0;i<2000&&native.submits==0;++i)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    h.drain();
    assert(native.submits>=1);   // the shim counts attempts (submitLimit 0 back-pressures every one)
    h.invalidating=true;
    h.requestType(cc("dinv"),46);
    while(!h.invalidateReplies.count(46))h.pump();
    h.workerThread.join();h.drain();
    assert(h.invalidateReplies.at(46)==0&&native.cancelled&&native.closes==1);
    {auto *as=h.session();assert(as&&!as->workerRunning&&!as->native&&!as->frames.pending);}
    h.invalidating=false;
    h.messages.clear();h.requestType(cc("-dec"),461);assert(!h.session());
    // Out of envelope: the V9d-style decline before any native reservation (4K without the wide reservation).
    native.reset();
    h.messages.clear();
    assert(!h.createDecoder(cc("av01"))&&h.session());
    assert(!h.startAv1(3840,2160));
    int32_t err3=0;
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err3)&&err3==kUnsupported);
    assert(!native.opens&&!native.prepares);
    bool declineLine=false;
    for(const auto &l:captured)
      if(l.find("PianoVideoVT AV1 decline")!=std::string::npos&&l.find("native-reserve 0 before-PAS-HFI 1")!=std::string::npos)declineLine=true;
    assert(declineLine);
    h.messages.clear();h.requestType(cc("-dec"),47);assert(!h.session());
    // A bare fds (no av1C) is a rejected format, not an envelope decline; the core stays untouched.
    native.reset();
    h.messages.clear();
    assert(!h.createDecoder(cc("av01"))&&h.session());
    const unsigned declined=gVt.declined,rejected=gVt.rejected;
    assert(!h.startStub(cc("av01"),1280,720));
    assert(!native.opens&&gVt.declined==declined&&gVt.rejected==rejected+1);
    h.messages.clear();h.requestType(cc("-dec"),48);assert(!h.session());
    // The decs entry is the native candidate's.
    {Harness g(false);uint8_t b[4096],uuid[16]={0x5};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,49);assert(!g.ingress(w,b));
     Param list;assert(param(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",dec"),list));
     const InventoryView view(list.value,list.size);uint64_t count;const auto *items=view.body(view.top,10,count);
     assert(count==3);
     uint64_t number;const auto *types=view.body(view.key(items[2],"VTCodecType"),10,number);
     assert(number==1&&view.string(types[0],"av01"));
     assert(view.string(view.key(items[2],"CMClassImplementationName"),"PianoVideo native bounded AV1 Main8"));
     assert(view.string(view.key(items[2],"CMClassImplementationID"),"com.unixnu.pianovideo.decoder.av1"));
     const auto cap=view.key(items[2],"VTDecoderCapabilities"),per=view.key(cap,"VTPerProfileSupport");
     uint64_t profiles;const auto *ids=view.body(view.key(cap,"VTSupportedProfiles"),10,profiles);
     assert(profiles==1u&&view.integer(ids[0])==0);
     const auto support=view.key(per,"0");
     assert(view.marker(view.key(support,"VTIsHardwareAccelerated"))==9&&!view.has(support,"VTMaxDecodeLevel")&&
       !view.has(support,"VTMaxPlaybackLevel"));}
    ioLogCapture=nullptr;
  }
  // The switch alone changes nothing at mask 0: no av01 entry, no av01 dcap.
  piano_video_codecs_mask=0;
  {Harness g(false);native.reset();uint8_t b[256],uuid[16]={0x6};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,50);assert(!g.ingress(w,b));
   Param list;assert(param(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",dec"),list));
   const InventoryView view(list.value,list.size);uint64_t count;view.body(view.top,10,count);
   assert(count==2);}
  {Harness g(false);native.reset();std::vector<std::string> captured;ioLogCapture=&captured;
   uint8_t b[128],uuid[16]={0x7};Writer w(b,sizeof b);w.header(cc("dcap"),FlagRequest,uuid,51);w.s32(cc(",cod"),int32_t(cc("av01")));w.u32(cc(",ver"),6);
   assert(!g.ingress(w,b));
   int32_t err=0;
   assert(paramS32(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",err"),err)&&err==kUnsupported);
   ioLogCapture=nullptr;}
  piano_video_av1_native=0;piano_video_codecs_mask=0;   // the defaults the rest of the suite runs against
}

// Exercise real dsta/status and its order relative to native open and prepare.
static void wideStartMatrix() {
  using A = pianovideo::codec::Admission;
  unsigned cases = 0;
  const auto start = [&](bool hevc, unsigned width, unsigned height, const std::vector<uint8_t> &config, A expected, bool unknown=false) {
    Harness h(false);
    native.reset();
    assert(!h.createDecoder(hevc ? cc("hvc1") : cc("avc1")));
    auto &stats = hevc ? hevcStats : avcStats;
    const auto before = stats;
    assert(!h.startAvc(width,height,config.data(),unsigned(config.size()),hevc));
    const bool pass = pianovideo::codec::allowed(expected);
    int32_t err;
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err));
    assert(err == (pass ? 0 : kUnsupported) && native.opens == pass && native.prepares == pass && !native.submits);
    assert(stats.wide == before.wide + (expected == A::Wide) && stats.narrow == before.narrow + (expected == A::Narrow));
    assert(stats.rate == before.rate + (expected == A::RateLimit) && stats.unknown == before.unknown + (expected == A::Timing));
    assert(stats.level == before.level + (expected == A::Level) && stats.workload == before.workload + (expected == A::Workload));
    assert(stats.admitUnknown == before.admitUnknown + (pass && unknown));
    assert(stats.envelope == before.envelope + (expected == A::Envelope));
    if (pass) {
      h.removeUuid(h.session()->uuid);
      h.workerThread.join();
      assert(native.closes == 1);
    }
    ++cases;
  };
  for (bool held : {false,true}) {
    wideHeld = held;
    for (const auto &row : {std::pair{30u,1u},{60000,1001},{60,1},{60001,1000},{120,1},{240,1}}) {
      const auto [n,d] = row;
      const bool fast = n > 60*d, slow = n == 30;
      const auto want = !held ? A::Envelope : fast ? A::RateLimit : A::Wide;
      avcfixture::Stream avc(3840,2160,slow ? 51 : 52,4,4,100,0,2*n,d);
      start(false,3840,2160,avc.avcc,want);
      for (unsigned depth : {8u,10u}) {
        hevcfixture::Vui rate{.units=d,.scale=n,.ticks=1};
        hevcfixture::Fixture h(depth,true,3840,2160,slow ? 150 : n == 240 ? 183 : 153,0,2,&rate);
        start(true,3840,2160,h.hvcc,want);
      }
    }
    for (unsigned level : {51u,52u})
      start(false,3840,2160,avcfixture::Stream(3840,2160,level,4,4,100,0,120,1,false).avcc,held?A::Wide:A::Envelope,true);
    for (unsigned level : {150u,153u})
      start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,level).hvcc,held?A::Wide:A::Envelope,true);
    start(false,1920,1080,avcfixture::Stream(1920,1080,42).avcc,A::Narrow);
    start(true,1920,1080,hevcfixture::Fixture(10).hvcc,A::Narrow);
  }
  const hevcfixture::Vui rate{.scale=60,.ticks=1}, other{.scale=30,.ticks=1}, unbound{.scale=30};
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,183,0,2,&rate).hvcc,A::Level);
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,150,0,2,&rate).hvcc,A::Workload);
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,153,0,2,&rate,&other).hvcc,A::Timing);
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,153,0,2,&unbound).hvcc,A::Wide,true);
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,183).hvcc,A::Level);
  auto conflicting = hevcfixture::Fixture(10,true,3840,2160,153,0,2,&rate).hvcc;
  conflicting[21] |= 0x40; conflicting[19] = 30; // declared constant 30 fps against fixed 60
  start(true,3840,2160,conflicting,A::Timing);
  start(true,3840,2160,hevcfixture::Fixture(8,true,3840,2160,153,0,2,&rate,nullptr,3).hvcc,A::Envelope);
  start(false,4096,2160,avcfixture::Stream(4096,2160,52,4,4,100,0,120,1).avcc,A::Wide);
  start(false,3840,2160,avcfixture::Stream(3840,2160,51,4,4,100,0,120,1).avcc,A::Wide);
  start(false,3840,2160,avcfixture::Stream(3840,2160,60,4,4).avcc,A::Level);
  start(false,3840,2160,avcfixture::Stream(3840,2160,52,4,4,100,0,120,1,false).avcc,A::Wide,true);
  start(false,1920,1080,avcfixture::Stream(1920,1080,42).avcc,A::Narrow);
  wideHeld = false; native.reset();
  std::printf("Wide VT start matrix: %u rows passed with open/prepare and per-codec reason checks\n",cases);
}
// Drive two real starts, sample parsing, worker and selector teardown per codec. The
// frame before the trip is still owed when the guard refuses the next token.
static void measuredSession(bool hevc, vtclient::Identity identity={}) {
  Harness h(false,identity);
  const bool webKit=identity.kind==vtclient::Kind::WebKitGpu;
  const int tripStatus=webKit ? -12903 : -12910;
  const auto clientBefore=h.client->stats();
  native.reset(); native.direct=!hevc; native.copyNoShow=hevc; native.submitLimit=1000; h.allowEmpty=true;
  wideHeld=true;
  const avcfixture::Stream avc(3840,2160,51,4,4,100,0,120,1,false);
  const hevcfixture::Fixture main10(10,true,3840,2160,150);
  const auto &config=hevc?main10.hvcc:avc.avcc;
  const auto au=avcfixture::lengthPrefixed({hevc?main10.slice():avc.idr()});
  const auto &stats=hevc?hevcStats:avcStats;
  const auto before=stats;
  assert(!h.createDecoder(hevc?cc("hvc1"):cc("avc1")));
  assert(!h.startAvc(3840,2160,config.data(),unsigned(config.size()),hevc));
  assert(h.messages.size()==3); // +dec reply, Dpba attributes, dsta reply
  int32_t status;
  assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),status) && !status);
  h.messages.clear();
  assert(stats.admitUnknown==before.admitUnknown+1 && native.opens==1 && native.prepares==1);
  auto *s=h.session();
  unsigned accepted=0;
  int64_t pts=0;
  for(unsigned i=1; i<=120; ++i) {
    const int rc=h.submitLargeFrame(s->uuid,h.token(i),i,au,11,pts,24000);
    if(rc) {assert(rc==tripStatus && i>64 && h.pending==1);break;}
    ++accepted;
    // Leave a prior FBD (and its native loan) outstanding at the trip.
    if(i>1) while(h.empties<i-1)h.pump();
    pts += i>48?100:800;
  }
  assert(stats.measuredTrips==before.measuredTrips+1);
  assert(stats.measuredMilliFps>=239995 && stats.measuredMilliFps<=240005);
  assert(h.submitLargeFrame(s->uuid,h.token(500),500,au,11,pts,24000)==tripStatus);
  assert(h.client->stats().admitted==clientBefore.admitted+1 && h.client->stats().declined==clientBefore.declined+1);
  while(h.pending)h.pump();
  h.workerThread.join();h.drain();
  assert(native.opens==native.closes && native.releases==accepted && !native.loans);
  assert(!s->firstError && !s->completionError && !s->closeError && !h.errors);
  for(const auto &item:h.completions)assert(item.second==1);
  h.requestType(cc("dfin"),555);h.drain();assert(h.dfinStatus==0);
  h.requestType(cc("dinv"),556);h.drain();assert(h.dinvStatus==0);
  if (webKit) {
    ++h.epoch;
    assert(!h.createDecoder(cc("hvc1")));
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),status) && status==-12913);
    assert(native.opens==1 && h.client->stats().declined==clientBefore.declined+2);
    ++h.epoch;
    assert(!h.createDecoder(cc("hvc1")) && !h.startAvc(3840,2160,config.data(),unsigned(config.size()),true));
    assert(native.opens==2);
    h.removeUuid(h.session()->uuid);h.workerThread.join();
    wideHeld=false;native.reset();
    std::puts("WebKit HEVC rate trip: invalid-session -12903, retry unavailable -12913, clean drain and reopen");
    return;
  }
  ++h.epoch;
  assert(!h.createDecoder() && !h.startDecoder());
  assert(native.opens==2 && native.prepares==2);
  h.removeUuid(h.session()->uuid);h.workerThread.join();assert(native.closes==2);
  wideHeld=false;native.reset();
}

static int replyStatus(const Harness &h) {
  const auto &reply = h.messages.back();
  int32_t error;
  assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",err"),error));
  return error;
}

// Row 66 (REA-row66-keep-hwdecode): WallpaperAerialsExtension releases its VTDecompressionSession without an
// Invalidate while asynchronous frames are tracked; Apple's paravirtualized decoder then re-enters its storage lock
// when the tracked frame completes (_os_unfair_lock_recursive_abort). Its DecodeFrame sends the final dfrm fragment
// sync-with-reply and blocks on our answer even for an async-flagged frame, so that client (p_comm "WallpaperAerials")
// runs on the legacy synchronous path: the async flag is cleared at admission, the pipeline is off for its session and
// each dfrm reply follows its Demt ACK. When DecodeFrame returns the callback has run and no frame is tracked. Hardware
// decode stays; one row66 sync-completion line per process. Every other client name keeps the pipelined admission reply.
static void aerialsSynchronousCase(){
  native.reset();
  const auto nameClient=[](Harness &h,const char *name){
    std::memset(h.client->name,0,sizeof h.client->name);std::strcpy(h.client->name,name);
  };
  const auto logged=[](const std::vector<std::string> &log,const char *needle){
    return std::count_if(log.begin(),log.end(),[&](const std::string &line){return line.find(needle)!=std::string::npos;});
  };
  const auto queued=[](Harness &h,uint32_t type){   // the receive queue's waiting messages of one wire type
    std::lock_guard<std::mutex> l(h.queueMutex);unsigned n=0;
    for(const auto &m:h.messages){Header header;if(vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type)++n;}
    return n;
  };
  const auto front=[](Harness &h){   // waits for the next wire message and returns a copy; pump() still consumes it
    std::vector<uint8_t> b;std::unique_lock<std::mutex> l(h.queueMutex);
    assert(h.cv.wait_for(l,std::chrono::seconds(3),[&]{return !h.messages.empty();}));
    b=h.messages.front();return b;
  };
  const auto settled=[](Session *s){   // the record is retired and nothing is current: no frame remains tracked
    IOLockLock(s->lock);const bool idle=!s->frames.pending&&!s->frames.published()&&!s->current;IOLockUnlock(s->lock);return idle;
  };
  const auto until=[](auto ready){   // bounded wait for the worker's next step
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!ready()){assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(1));}
  };
  const auto replyBytes=[](const uint8_t *uuid,uint64_t request,int32_t error,uint32_t info){
    uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dfrm"),FlagReply,uuid,request);w.s32(cc(",err"),error);w.u32(cc(",inf"),info);
    return std::vector<uint8_t>(b,b+w.size());
  };
  const uint32_t sessions=droidvm_vthost_sessions;const auto created=gVt.created;
  assert(!strcmp(kAerialsName,"WallpaperAerials") && sizeof kAerialsName==17);   // p_comm: the 25-character name never reaches us
  assert(piano_video_vt_pipeline==1 && pianovideo::decodeQuiet==1);   // the defaults every other client runs under
  // 1. The aerial's own shape: hvc1 +dec creates a Session (status 0, no refusal line, no decline) and the 4K Main10
  //    dsta opens the native decoder with the pipeline off. One row66 sync-completion line per process, across the
  //    client's decoder churn: its second decoder starts the same way and logs nothing more.
  {
    Harness h(false);nameClient(h,"WallpaperAerials");
    const hevcfixture::Fixture main10(10,true,3840,2160,150);
    const auto before=h.client->stats();
    std::vector<std::string> log;ioLogCapture=&log;
    assert(!h.createDecoder(cc("hvc1")) && h.session() && replyStatus(h)==0);
    auto *s=h.session();
    assert(s->syncCompletion && logged(log,"row66")==0 && droidvm_vthost_sessions==sessions+1 && gVt.created==created+1);
    assert(h.client->stats().admitted==before.admitted && h.client->stats().declined==before.declined);
    for(const auto *p:h.client->parked)assert(!p);
    for(unsigned round=1;round<=2;++round){
      wideHeld=true;
      assert(!h.startAvc(3840,2160,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
      wideHeld=false;
      assert(replyStatus(h)==0 && s->started && s->syncCompletion && !s->pipeline && native.opens==round && native.prepares==round);
      assert(h.client->stats().admitted==before.admitted+round && h.client->stats().declined==before.declined);
      h.messages.clear();   // the +dec reply, Dpba attributes and dsta reply
      assert(logged(log,"row66 sync-completion: dsta pid 1 name WallpaperAerials native session ")==1);
      assert(logged(log,"codec 68766331 async-flag-cleared 1 pipeline 0 dfrm-reply-after-Demt-ACK 1 hardware-decode 1")==1);
      h.invalidating=true;h.dinvReplies=0;h.requestType(cc("dinv"),300+round);
      while(!h.dinvReplies)h.pump();
      h.workerThread.join();h.drain();
      assert(h.dinvStatus==0&&!h.pending&&native.closes==round&&!native.loans&&native.cancelled&&!s->workerRunning&&!s->native);
      h.requestType(cc("-dec"),310+round);assert(!h.client->session);
      if(round==1){
        ++h.epoch;assert(!h.createDecoder(cc("hvc1")) && replyStatus(h)==0);
        s=h.session();assert(s&&s->syncCompletion&&logged(log,"row66")==1&&gVt.created==created+2);h.invalidating=false;
      }
    }
    ioLogCapture=nullptr;
    assert(droidvm_vthost_sessions==sessions+2 && logged(log,"refused")==0);
  }
  // 2. Frames, direct output (the tablet's mode): an async-flagged dfrm (,dfl 9) from the aerials client gets no reply at
  //    admission. Dbuf, Demt, and only after the guest's Demt ACK exactly one dfrm reply ",err 0 ,,inf 0" for that request
  //    (the legacy synchronous path); its record is retired with it, so nothing of the frame is tracked once DecodeFrame
  //    can return. A failed picture: one error Demt, then one error original. A declined dfrm: its error return alone.
  //    Invalidate with a picture in the hardware: one error original and no Demt, and the dinv reply still goes out.
  {
    Harness h(false);nameClient(h,"WallpaperAerials");
    native.reset();native.direct=true;native.plan=0;native.submitLimit=1000;IOMemoryDescriptor::allowInOut=true;IOMemoryDescriptor::inOut=0;
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
     lookup.held=lookup.invalidated=lookup.released=lookup.closed=lookup.locks=lookup.unlocks=0;}
    uint8_t avcc[38];Harness::avcConfig(avcc);
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;pianovideo::decodeQuiet=0;
    assert(!h.createDecoder(cc("avc1")) && !h.startAvc(320,240,avcc,sizeof avcc));
    auto *s=h.session();s->surfaces=new TestSurface;s->surfaceOpens=1;h.allowEmpty=true;h.syncOriginals=true;
    const uint8_t *uuid=s->uuid;
    assert(replyStatus(h)==0 && s->started && s->syncCompletion && !s->pipeline && s->direct && native.opens==1);
    assert(logged(log,"row66 sync-completion: dsta pid 1 name WallpaperAerials")==1);   // this process's one line
    h.messages.clear();
    for(unsigned i=1;i<=6;++i){
      assert(!h.submitFrame(uuid,h.token(i),i,9));
      {IOLockLock(s->lock);auto *f=s->frames.find(h.token(i));
       assert(f&&f->completion.synchronous&&f->completion.request==100+i&&!(f->flags&1));IOLockUnlock(s->lock);}
      assert(h.admissions==i-1 && !queued(h,cc("dfrm")));   // no reply at admission, whatever reaches the wire first
      while(h.images<i)h.pump();
      assert(front(h)==replyBytes(uuid,100+i,0,0));   // after the Demt ACK: the one original release, ,err 0 ,inf 0
      assert(h.pump() && h.admissions==i);
      until([&]{return settled(s);});
      {IOLockLock(s->lock);assert(!s->frames.find(h.token(i))&&s->frames.highWater==1);IOLockUnlock(s->lock);}
    }
    assert(h.images==6&&h.dbufs==6&&native.submits==6&&native.armsDirect==6&&native.releases==6&&s->directPictures==6);
    // A failed picture: the guest refuses the destination; one error Demt completes it, one error original releases the call.
    h.dbufError=kDecodeError;
    assert(!h.submitFrame(uuid,h.token(7),7,9));
    while(h.errors<1)h.pump();
    assert(h.pump()&&h.originalErrors==1&&h.admissions==6&&h.empties==1&&h.completions[h.token(7)]==1);
    until([&]{return settled(s);});
    h.dbufError=0;
    // A declined dfrm (ssiz off the sample length): the error return is its only answer; no Demt, no reply, no record.
    assert(h.submitFrame(uuid,h.token(8),8,9,4)==kBadData);
    {IOLockLock(s->lock);assert(!s->frames.find(h.token(8)));IOLockUnlock(s->lock);}
    assert(settled(s));
    {std::lock_guard<std::mutex> l(h.queueMutex);assert(h.messages.empty());}
    assert(h.admissions==6&&h.originalErrors==1&&h.images==6&&h.empties==1&&h.errors==1&&!h.completions.count(h.token(8)));
    assert(logged(log,"dfrm refused request 108")==1 && logged(log,"V7e: admission reply")==0 && logged(log,"V7e: admission held")==0);
    // Invalidate with a picture armed in the hardware: its original gets one error reply and no Demt; dinv answers after it.
    native.hold=true;
    assert(!h.submitFrame(uuid,h.token(8),8,9));
    {const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);   // answer its Dbuf on the way
     while(!native.armed){assert(std::chrono::steady_clock::now()<end);h.pump(false);std::this_thread::yield();}}
    assert(native.armsDirect==7);
    {std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.locked&&lookup.held==1);}
    h.invalidating=true;h.allowEmpty=false;h.requestType(cc("dinv"),140);
    while(!h.dinvReplies)h.pump();
    h.workerThread.join();h.drain();
    assert(h.dinvStatus==0&&!h.pending&&h.originalErrors==2&&h.admissions==6&&h.images==6&&h.errors==1&&h.empties==1);
    assert(native.closes==1&&!native.loans&&native.cancelled&&native.releases==7&&s->directPictures==6&&s->directEmpty==1);
    assert(!s->workerRunning&&!s->native&&s->frames.pending==0);
    for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
    {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held&&!lookup.locked&&lookup.closed==1);}
    assert(logged(log,"V6: accepted session")==8 && logged(log,"V9: sync admitted token")==8);   // eight frames, each a synchronous original
    assert(logged(workerLog,"V9: sync reply token")==8 && logged(workerLog,"status 0 after-Demt-ACK 1 sent 1")==6);
    assert(logged(workerLog,"after-Demt-ACK 1")==7);   // six images and the failed picture: released behind their ACKed Demt
    ioLogCapture=nullptr;workerLogCapture=nullptr;pianovideo::decodeQuiet=1;IOMemoryDescriptor::allowInOut=false;
  }
  // 3. The nine other names under five identities: +dec creates a Session without syncCompletion, dsta turns the pipeline
  //    on as before, and an async-flagged dfrm is answered at admission, byte-for-byte ",err 0 ,,inf 1" (WebKit, QuickTime,
  //    IINA, the decoder XPC service and the near-miss wallpaper names; hvc1 +dec wherever it is not a WebKit gate).
  unsigned unchanged=0;
  const vtclient::Identity identities[]={{},{vtclient::Kind::WebKitGpu,true},{vtclient::Kind::Other,true},
                                         {vtclient::Kind::ChromeGpu,false},{vtclient::Kind::VtXpc,false}};
  uint8_t avcc[38];Harness::avcConfig(avcc);
  for(const auto *name:{"com.apple.WebKit","QuickTime","IINA","VTDecoderXPCServ","WallpaperAgent","Wallpaper","WallpaperAerial","WallpaperAerialsExte",""}){
    for(const auto &identity:identities){
      native.reset();
      Harness h(false,identity);nameClient(h,name);
      const auto before=h.client->stats();   // per Kind, counted across the whole run: compare with before
      std::vector<std::string> log;ioLogCapture=&log;
      assert(!h.createDecoder(cc("avc1")) && !h.startAvc(320,240,avcc,sizeof avcc));
      auto *s=h.session();
      assert(replyStatus(h)==0 && s->started && !s->syncCompletion && s->pipeline && logged(log,"row66")==0);
      assert(h.client->stats().declined==before.declined && h.client->stats().admitted==before.admitted+1);
      h.messages.clear();
      assert(!h.submitFrame(s->uuid,h.token(1),1,9));
      {std::lock_guard<std::mutex> l(h.queueMutex);
       assert(h.messages.size()==1 && h.messages.front()==replyBytes(s->uuid,101,0,1));}   // answered at admission
      assert(h.pump() && h.admissions==1);
      h.invalidating=true;h.requestType(cc("dinv"),140);
      while(!h.dinvReplies)h.pump();
      h.workerThread.join();ioLogCapture=nullptr;
      assert(h.dinvStatus==0&&h.errors==1&&!h.pending&&native.closes==1&&!native.loans);
      if(!identity.webKitFamily){
        h.requestType(cc("-dec"),141);assert(!h.client->session);
        std::vector<std::string> log2;ioLogCapture=&log2;
        assert(!h.createDecoder(cc("hvc1")) && h.session() && !h.session()->syncCompletion && !h.session()->started);
        assert(replyStatus(h)==0 && logged(log2,"row66")==0);
        ioLogCapture=nullptr;
      }
      ++unchanged;
    }
  }
  assert(unchanged==45);
  // decs/dcap: the aerials client sees the inventory every other client sees (VideoToolbox selects us, and now keeps us).
  const auto inventory=[&](const char *name){
    Harness h(false);nameClient(h,name);
    std::vector<std::vector<uint8_t>> replies;
    uint8_t b[128],uuid[16]={};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,901);assert(!h.ingress(w,b));
    replies.push_back(h.messages.back());
    for(const auto codec:{cc("avc1"),cc("hvc1")}){
      h.messages.clear();h.codecQuery(codec);assert(replyStatus(h)==0);replies.push_back(h.messages.back());
    }
    return replies;
  };
  const auto aerials=inventory("WallpaperAerials"),player=inventory("QuickTime");
  assert(aerials.size()==3 && aerials==player);
  Param list;assert(param(aerials[0].data(),uint32_t(aerials[0].size()),cc(",dec"),list));
  InventoryView view(list.value,list.size);uint64_t entries=0;view.body(view.top,10,entries);
  assert(entries>=2);   // at least the qualified AVC and HEVC entries
  native.reset();
  assert(pianovideo::decodeQuiet==1 && !ioLogCapture && !workerLogCapture && !IOMemoryDescriptor::allowInOut && !wideHeld);
  std::printf("Row 66 aerials: synchronous completion on the legacy path, hardware decode kept, one line per process; "
              "%u other decoders keep the ,inf 1 admission reply byte-for-byte; decs/dcap byte-identical\n",unchanged);
}

// Row 66 v3 (REA-row66-apple-aerials-logic, its ONE change): the aerials client keeps two VideoPlayers and asks for a second
// decoder while its first still takes pictures (pad1 13:54:11: refused, then 1800 more frames of the first). The VT host admits
// that +dec beside the running decoder when the native layer hosts two sessions: status 0, the first untouched (no park, no
// stop: its lease, worker and pictures go on), both decode, every Dbuf/Demt and guest reply is routed by its decoder's UUID,
// each dinv/-dec closes only its own session and surface client, and machdep.piano_video_vt_state names it
// (concurrent-high-water 2, second-session-admits 1). A third +dec is today's refusal byte for byte with the limit named in
// the line; with the kext's native limit (1) the second +dec is that same refusal, and no second decoder ever exists.
static void twoSessionCase(){
  struct Wire {Header h;std::vector<uint8_t> b;};
  const auto pop=[](Harness &h){   // the next wire message. (Harness::pump's asserts belong to the one-session cases.)
    Wire w;std::unique_lock<std::mutex> l(h.queueMutex);
    assert(h.cv.wait_for(l,std::chrono::seconds(3),[&]{return !h.messages.empty();}));
    assert(vtwire::header(h.messages.front().data(),uint32_t(h.messages.front().size()),w.h));
    w.b=h.messages.front();h.messages.pop_front();return w;
  };
  const auto clear=[](Harness &h){std::lock_guard<std::mutex> l(h.queueMutex);h.messages.clear();};
  const auto statusOf=[](const Wire &w){int32_t e=INT32_MIN;assert(paramS32(w.b.data(),uint32_t(w.b.size()),cc(",err"),e));return e;};
  const auto settled=[](Session *s){
    IOLockLock(s->lock);const bool idle=!s->frames.pending&&!s->frames.published()&&!s->current&&!s->guest.type&&!s->emitted.ack.type;
    IOLockUnlock(s->lock);return idle;
  };
  const auto until=[](auto ready){
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!ready()){assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(1));}
  };
  const auto logged=[](const std::vector<std::string> &log,const char *needle){
    return std::count_if(log.begin(),log.end(),[&](const std::string &line){return line.find(needle)!=std::string::npos;});
  };
  const auto requestTo=[](Harness &h,const uint8_t *uuid,uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);return h.ingress(w,b);
  };
  const auto refusalBytes=[](const uint8_t *uuid){
    uint8_t b[128];Writer w(b,sizeof b);w.header(cc("+dec"),FlagReply,uuid,1);w.s32(cc(",err"),kUnsupported);
    return std::vector<uint8_t>(b,b+w.size());
  };
  // dsta for the named decoder; its worker thread lands in `thread`.
  const auto dsta=[](Harness &h,const uint8_t *uuid,std::thread &thread){
    uint8_t b[512]={};Writer w(b,sizeof b);w.header(cc("dsta"),FlagRequest,uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;uint8_t avcc[38];Harness::avcConfig(avcc);
    const uint32_t configBytes=sizeof avcc,bytes=86+8+configBytes;
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,cc("avc1"));put32(d+32,320<<16|240);
    put32(d+86,8+configBytes);put32(d+90,cc("avcC"));std::memcpy(d+94,avcc,configBytes);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&thread;
    const int rc=h.ingress(b,uint32_t(w.size()+16+bytes));kernelThreadJoinTarget=nullptr;return rc;
  };
  // One picture of a synchronous-original (aerials) decoder end to end: the dfrm (no reply at admission), the worker's Dbuf
  // answered with destination 69, the image Demt, its ACK, and only then that request's dfrm reply ",err 0 ,,inf 0".
  const auto picture=[&](Harness &h,Session *s,uint64_t token,unsigned request){
    assert(!h.submitFrame(s->uuid,token,request-100,9));
    const Wire dbuf=pop(h);
    assert(dbuf.h.type==cc("Dbuf")&&dbuf.h.flags==FlagHostRequest&&!std::memcmp(dbuf.h.uuid,s->uuid,16));
    int64_t frm=0;assert(paramS64(dbuf.b.data(),uint32_t(dbuf.b.size()),cc(",frm"),frm)&&uint64_t(frm)==token);
    {uint8_t r[128];Writer w(r,sizeof r);w.header(cc("Dbuf"),FlagGuestReply,dbuf.h.uuid,dbuf.h.request);
     const uint8_t uuid[16]={uint8_t(request),0x44};const uint32_t ids[1]={69};w.s32(cc(",err"),0);w.uuid(cc(",uui"),uuid);
     native.dbufAnswered=true;
     std::lock_guard<std::mutex> l(h.selector);assert(!droidvm_vthost_message(h.client,r,w.size(),ids,1));}
    const Wire demt=pop(h);
    assert(demt.h.type==cc("Demt")&&demt.h.flags==FlagHostRequest&&!std::memcmp(demt.h.uuid,s->uuid,16)&&statusOf(demt)==0);
    Param image;assert(param(demt.b.data(),uint32_t(demt.b.size()),cc(",uui"),image));
    int32_t flags=0;assert(paramS32(demt.b.data(),uint32_t(demt.b.size()),cc(",inf"),flags)&&flags==0);
    assert(!h.acknowledge(demt.h));   // routed by the Demt's UUID: the decoder that emitted it
    uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dfrm"),FlagReply,s->uuid,request);w.s32(cc(",err"),0);w.u32(cc(",inf"),0);
    assert(pop(h).b==std::vector<uint8_t>(b,b+w.size()));   // after its ACK: the one original release
    until([&]{return settled(s);});
  };
  const auto dinvReply=[&](Harness &h,const uint8_t *uuid,uint64_t id){
    Wire w=pop(h);
    while(!(w.h.type==cc("dinv")&&w.h.flags==FlagReply))w=pop(h);
    assert(w.h.request==id&&!std::memcmp(w.h.uuid,uuid,16));return statusOf(w);
  };
  const auto openFirst=[&](Harness &h,std::thread &thread){
    std::memset(h.client->name,0,sizeof h.client->name);std::strcpy(h.client->name,"WallpaperAerials");
    h.allowEmpty=true;h.syncOriginals=true;
    assert(!h.createDecoder(cc("avc1"))&&h.session()&&replyStatus(h)==0);
    auto *s=h.session();
    assert(!dsta(h,s->uuid,thread)&&replyStatus(h)==0);
    s->surfaces=new TestSurface;s->surfaceOpens=1;   // the worker's first lookup runs on the first Dbuf reply
    assert(s->started&&s->workerRunning&&s->syncCompletion&&!s->pipeline&&s->direct);
    clear(h);return s;
  };
  native.direct=true;native.plan=0;native.submitLimit=1000;
  IOMemoryDescriptor::allowInOut=true;IOMemoryDescriptor::inOut=0;
  {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
   lookup.held=lookup.invalidated=lookup.released=lookup.closed=lookup.locks=lookup.unlocks=0;}
  std::vector<std::string> log;ioLogCapture=&log;
  assert(piano_video_vt_park_ms==0&&piano_video_vt_retire_wait_ms==0);   // the suite's defaults here: an immediate refusal
  const char limitLine[]="+dec status -12910, VideoToolbox selects software for this VT session: the native layer hosts ";
  const char refusedLine[]="+dec pid 1 refused: the client's decoder is still open (idle ";
  const auto admitted=gVt.secondAdmits;const unsigned liveMaxBefore=gVt.liveMax;
  const auto admitLine=[&](unsigned live){
    const std::string line="row66 v4: +dec pid 1 admitted beside a live decoder (live "+std::to_string(live)+
      ", client limit "+std::to_string(live)+", native limit "+std::to_string(live)+")";
    return logged(log,line.c_str());
  };
  // 1. Two sessions: the second +dec of the pid is admitted while the first decodes.
  nativeSessionLimit=2;assert(piano_video_native_session_limit()==2);
  const auto created=gVt.created,refused=gVt.refusedBusy;
  {
    Harness h(false);std::thread threadA,threadB;
    const auto tokA=[](unsigned i){return (20ull<<32)|i;};   // per decoder, not h.epoch
    const auto tokB=[](unsigned i){return (21ull<<32)|i;};
    auto *A=openFirst(h,threadA);const uint8_t *ua=A->uuid;
    assert(native.opens==1&&A->native==0x56360021);
    picture(h,A,tokA(1),101);
    assert(A->directPictures==1&&native.submits==1&&native.releases==1);
    ++h.epoch;   // a new UUID on this transport, as the client's second decoder has
    assert(!h.createDecoder(cc("avc1")));
    auto *B=h.client->second;
    assert(B&&B!=A&&h.client->session==A&&replyStatus(h)==0);
    clear(h);
    // The predecessor is untouched: started, running, not parked, not stopping, its lease and its worker where they were.
    assert(A->started&&A->workerRunning&&!A->stopping&&!A->parked&&!A->abandoning&&A->native&&A->directPictures==1);
    assert(B->syncCompletion&&!B->started&&!B->native&&B->leased==0);
    assert(native.closes==0&&!native.cancelled&&gVt.created==created+2&&gVt.refusedBusy==refused);
    assert(gVt.secondAdmits==admitted+1&&gVt.liveMax==2&&liveMaxBefore<2&&admitLine(2)==1);
    assert(logged(log,refusedLine)==0);
    // The second decoder starts on its own native session (the model answers two) with its own worker and surface client.
    const uint8_t *ub=B->uuid;
    assert(!dsta(h,ub,threadB)&&replyStatus(h)==0);
    B->surfaces=new TestSurface;B->surfaceOpens=1;
    assert(B->started&&B->workerRunning&&B->syncCompletion&&!B->pipeline&&B->direct&&B->native==0x56360022&&B->native!=A->native);
    assert(native.opens==2&&native.prepares==2);
    clear(h);
    // 2. Both decode, interleaved: each Dbuf, Demt and dfrm reply carries its own decoder's UUID.
    picture(h,B,tokB(1),201);picture(h,A,tokA(2),102);picture(h,B,tokB(2),202);picture(h,A,tokA(3),103);
    assert(A->directPictures==3&&B->directPictures==2&&native.submits==5&&native.releases==5&&native.armsDirect==5);
    assert(A->started&&B->started&&A->workerRunning&&B->workerRunning&&native.closes==0);
    // 3. A third +dec while two are live: today's refusal byte for byte (-12910), counted, both untouched, the limit named.
    ++h.epoch;uint8_t third[16]={};std::memcpy(third,&h.epoch,sizeof h.epoch);
    const auto begin=std::chrono::steady_clock::now();
    assert(!h.createDecoder(cc("avc1")));
    assert(pop(h).b==refusalBytes(third));
    assert(std::chrono::steady_clock::now()-begin<std::chrono::milliseconds(500));
    assert(h.client->session==A&&h.client->second==B&&gVt.refusedBusy==refused+1&&gVt.created==created+2&&gVt.secondAdmits==admitted+1);
    assert(A->workerRunning&&B->workerRunning&&!A->parked&&!B->parked&&!A->stopping&&!B->stopping&&native.closes==0);
    assert(logged(log,refusedLine)==1&&logged(log,limitLine)==1);
    assert(logged(log,"the native layer hosts 2 decoder session(s) at a time")==1);
    assert(logged(log,"each 4K Main10 session is 454 MiB, two are 908 MiB")==1);
    // 4. The second decoder closes alone: one native close, its own surface client; the first keeps decoding.
    assert(!requestTo(h,ub,cc("dinv"),300));assert(dinvReply(h,ub,300)==0);
    threadB.join();
    assert(native.closes==1&&native.cancelled&&!B->workerRunning&&!B->native&&B->frames.pending==0&&B->directPictures==2);
    assert(A->started&&A->workerRunning&&A->native&&A->directPictures==3);
    {std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.closed==1&&!lookup.held&&!lookup.locked);}
    clear(h);picture(h,A,tokA(4),104);
    assert(A->directPictures==4&&native.closes==1&&native.submits==6&&native.releases==6);
    assert(!requestTo(h,ub,cc("-dec"),301)&&!h.client->second&&h.client->session==A);   // only its own slot
    // 5. The first closes the same way; its UUID removal reaps it. Nothing stays open.
    assert(!requestTo(h,ua,cc("dinv"),302));assert(dinvReply(h,ua,302)==0);
    threadA.join();
    assert(native.closes==2&&native.opens==native.closes&&!native.loans&&native.releases==6);
    {std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.closed==2&&!lookup.held&&!lookup.locked&&lookup.released==6&&lookup.invalidated==6);}
    h.removeUuid(ua);assert(!h.client->session&&!h.client->second);
    for(const auto *p:h.client->parked)assert(!p);
    char report[3072];piano_video_vt_report(report,sizeof report);char expect[96];
    std::snprintf(expect,sizeof expect,"concurrent-high-water %u second-session-admits %llu",gVt.liveMax,(unsigned long long)gVt.secondAdmits);
    assert(gVt.liveMax==2&&std::strstr(report,expect)&&admitLine(2)==1&&logged(log,refusedLine)==1);
  }
  // 6. The kext's native limit (1): the same second +dec is today's refusal byte for byte with the limit named; the first
  //    decoder is untouched and no second decoder exists (second stays null, the counters do not move).
  nativeSessionLimit=1;assert(piano_video_native_session_limit()==1);
  {
    Harness h(false);std::thread threadC;
    auto *C=openFirst(h,threadC);const uint8_t *uc=C->uuid;
    assert(native.opens==3&&C->native==0x56360023);
    picture(h,C,(20ull<<32)|1u,101);
    const auto refused2=gVt.refusedBusy,admits2=gVt.secondAdmits,created2=gVt.created;
    ++h.epoch;uint8_t second[16]={};std::memcpy(second,&h.epoch,sizeof h.epoch);
    const auto begin=std::chrono::steady_clock::now();
    assert(!h.createDecoder(cc("avc1")));
    assert(pop(h).b==refusalBytes(second));
    assert(std::chrono::steady_clock::now()-begin<std::chrono::milliseconds(100));   // immediate: park-ms is 0 here
    assert(h.client->session==C&&!h.client->second&&gVt.refusedBusy==refused2+1&&gVt.created==created2&&gVt.secondAdmits==admits2&&gVt.liveMax==2);
    assert(C->started&&C->workerRunning&&!C->parked&&!C->stopping&&C->native&&C->directPictures==1&&native.closes==2);
    assert(logged(log,refusedLine)==2&&logged(log,limitLine)==2&&logged(log,"the native layer hosts 1 decoder session(s) at a time")==1);
    assert(logged(log,"row66 v4: +dec pid 1 admitted beside")==1);   // part 1's, and nothing else
    clear(h);picture(h,C,(21ull<<32)|2u,102);
    assert(C->directPictures==2&&native.closes==2);
    assert(!requestTo(h,uc,cc("dinv"),303));assert(dinvReply(h,uc,303)==0);
    threadC.join();
    assert(native.closes==3&&native.opens==native.closes&&!native.loans);
    h.removeUuid(uc);assert(!h.client->session&&!h.client->second);
  }
  nativeSessionLimit=1;IOMemoryDescriptor::allowInOut=false;ioLogCapture=nullptr;native.reset();
  assert(pianovideo::decodeQuiet==1&&!IOMemoryDescriptor::allowInOut&&piano_video_vt_park_ms==0&&piano_video_vt_retire_wait_ms==0);
  std::printf("VT two-session host PASS: second +dec admitted beside a decoding first (status 0, native limit 2), both decode with "
    "UUID-routed replies, independent dinv/-dec, third +dec refused %d byte-exact with the limit named; native limit 1 refuses the "
    "second the same way; concurrent-high-water %u second-session-admits %llu\n",kUnsupported,gVt.liveMax,(unsigned long long)gVt.secondAdmits);
}

static void chromeVp9Default() {
  // The GPU process registers supplemental VP9 before caching its hardware probe.
  // Feed the PV side of that probe using the initial codec settings.
  Harness h(false, {vtclient::Kind::ChromeGpu, false});
  wideHeld = true;
  native.reset();
  uint8_t b[256], uuid[16] = {};
  Writer w(b, sizeof b);
  w.header(cc("decs"), FlagRequest, uuid, 1);
  assert(!h.ingress(w, b));
  {
    Param list;
    const auto &reply = h.messages.back();
    assert(param(reply.data(), uint32_t(reply.size()), cc(",dec"), list) && list.type == cc("=pls"));
    const InventoryView view(list.value, list.size);
    uint64_t count;
    const auto *entries = view.body(view.top, 10, count);
    assert(count == 4);
    const auto vp9 = entries[2], av1 = entries[3];
    const auto av1Type = view.key(av1, "VTCodecType");
    const auto *av1Types = view.body(av1Type, 10, count);
    assert(count == 1 && view.string(av1Types[0], "av01"));
    assert(view.string(view.key(av1, "CMClassImplementationName"), "PianoVideo native bounded AV1 Main8"));
    assert(view.string(view.key(av1, "CMClassImplementationID"), "com.unixnu.pianovideo.decoder.av1"));
    const auto *types = view.body(view.key(vp9, "VTCodecType"), 10, count);
    assert(count == 1 && view.string(types[0], "vp09"));
    assert(view.string(view.key(vp9, "CMClassImplementationName"), "PianoVideo native bounded VP9 profile0"));
    assert(view.string(view.key(vp9, "CMClassImplementationID"), "com.unixnu.pianovideo.decoder.vp9"));
    assert(view.integer(view.key(vp9, "VTRating")) == 400);
    checkVp9Capabilities(view, view.key(vp9, "VTDecoderCapabilities"));
  }
  h.codecQuery(cc("vp09"));
  {
    Param caps;
    const auto &reply = h.messages.back();
    assert(replyStatus(h) == 0);
    assert(param(reply.data(), uint32_t(reply.size()), cc(",dca"), caps) && caps.type == cc("=pls"));
    const InventoryView view(caps.value, caps.size);
    checkVp9Capabilities(view, view.top);
  }
  assert(!native.opens && !native.prepares);
  const auto before = vp9Stats;
  assert(!h.createDecoder(cc("vp09")) && h.session());
  // Chromium synthesizes a v1 vpcC with level 5.1, 8-bit 4:2:0.
  assert(!h.startVp9(3840, 2160, 0, 8, 51));
  assert(replyStatus(h) == 0 && h.session()->guardWide && native.opens == 1 && native.prepares == 1);
  assert(vp9Stats.wide == before.wide + 1 && vp9Stats.format == before.format);
  assert(!h.startVp9(3840, 2160, 0, 8, 51, cc("dcan")));
  int32_t can = 0;
  const auto &reply = h.messages.back();
  assert(replyStatus(h) == 0 && paramS32(reply.data(), uint32_t(reply.size()), cc(",can"), can) && can == 1);
  h.removeUuid(h.session()->uuid);
  h.workerThread.join();
  assert(native.closes == 1);
  wideHeld = false;
  native.reset();
  {
    Harness player(false, {vtclient::Kind::WebKitGpu, false});
    const uint64_t av1Asked = gVt.av01Asked;
    assert(!player.createDecoder(cc("av01")) && player.session());
    assert(!player.startAv1(1920, 1080));
    assert(replyStatus(player) == 0 && native.opens == 1 && native.prepares == 1);
    assert(player.session()->started && gVt.av01Asked == av1Asked + 1);
    player.removeUuid(player.session()->uuid);
    player.workerThread.join();
    assert(native.closes == 1);
    native.reset();
  }
  std::puts("VP9/AV1 defaults PASS: hardware inventory, 2160p VP9 and 1080p AV1 native start and close");
}

static void aerialCadence() {
  constexpr unsigned width=3840, height=2160, steady=400, frames=steady+4;
  const hevcfixture::Fixture main10(10,true,width,height,183);
  const auto idr=avcfixture::lengthPrefixed({main10.slice()});
  const auto inter=avcfixture::lengthPrefixed({main10.slice(1,1)});
  const auto before=hevcStats;
  const auto started=gVt.started;
  native.reset();
  native.copyImages=true;native.submitLimit=frames;
  native.fillRaw=[](Frame &f){
    auto &l=f.layout;
    l.width=l.codedWidth=width;l.height=l.codedHeight=height;
    l.format=cc("x420");l.codec=cc("hvc1");l.bitdepth=10;
    l.stride=width*2;l.scanlines=2176;l.uvOffset=l.stride*l.scanlines;l.bytes=l.uvOffset*3/2;
    native.raw.resize(l.bytes,0x50);
  };
  wideHeld=true;pianovideo::decodeHevcL61=1;testClockMs=10000;
  IOMemoryDescriptor::allowInOut=true;
  Harness h(false);
  assert(!h.createDecoder(cc("hvc1")) && !h.startAvc(width,height,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
  assert(replyStatus(h)==0 && h.session()->config.hevcHighLevel);
  h.messages.clear(); // The start exchange includes Dpba attributes, outside the frame pump.
  auto *s=h.session();
  auto *surface=new TestSurface(width,height);
  surface->pooled=surface->tenBit=true;
  IOLockLock(s->lock);s->surfaces=surface;s->surfaceOpens=1;IOLockUnlock(s->lock);
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
  // Sustain the round-four offer rate long enough to exhaust the old
  // 64-frame burst allowance. The sample clock stays at 240 fps.
  for (unsigned i=0;i<steady;++i) {
    testClockMs=10000+i*1000/79;
    assert(!h.submitLargeFrame(s->uuid,h.token(i+1),i+1,i?inter:idr,1,i,240,1));
    while (h.images<=i) h.pump();
  }
  assert(h.session()==s && native.opens==1 && !native.closes && gVt.started==started+1);
  assert(hevcStats.measuredMilliFps>=78600 && hevcStats.measuredMilliFps<=79400);

  // A refill can arrive in one batch. Finish must wait for its paced frames
  // and allow their Dbuf and Demt exchanges to complete while it waits.
  const uint64_t refillAt=testClockMs.load()+100;
  testClockMs=refillAt;
  for(unsigned i=steady;i<frames;++i)
    assert(!h.submitLargeFrame(s->uuid,h.token(i+1),i+1,inter,1,i,240,1));
  IOLockLock(s->lock);
  for(unsigned i=steady+2;i<=frames;++i)
    assert(s->frames.find(h.token(i))->phase==pianovideo::stream::Phase::Admitting);
  IOLockUnlock(s->lock);
  h.requestType(cc("dfin"),frames+1000);
  for(unsigned i=steady;i<frames;++i){
    testClockMs=refillAt+(i-steady)*8;
    while(h.images<=i)h.pump();
  }
  while (!h.dfinReplies) h.pump();
  assert(!h.dfinStatus && !h.errors && !h.originalErrors && !h.pending);
  assert(hevcStats.measuredTrips==before.measuredTrips && hevcStats.frames==before.frames+frames);
  assert(native.submits==frames && native.releases==frames && !native.loans);
  for (const auto &item:h.completions) assert(item.second==1);
  h.requestType(cc("dinv"),frames+1001);
  while (!h.dinvReplies) h.pump();
  h.workerThread.join();
  assert(!h.dinvStatus && native.closes==1);
  IOMemoryDescriptor::allowInOut=false;
  pianovideo::decodeHevcL61=0;testClockMs=0;wideHeld=false;native.reset();
  std::printf("HEVC L6.1 aerial cadence PASS: %u P010 pictures, 79 requests/s, 240-fps timestamps, one session, zero trips\n",frames);
}

static void hevcOverBudget(bool pipeline) {
  constexpr unsigned width=3840, height=2160;
  const unsigned frames=pipeline?240:6;
  const hevcfixture::Vui declared240{.scale=240,.ticks=1};
  const hevcfixture::Fixture main10(10,true,width,height,183,0,2,&declared240);
  const auto au=avcfixture::lengthPrefixed({main10.slice()});
  const auto before=hevcStats;
  native.reset();native.copyNoShow=true;native.submitLimit=frames;
  wideHeld=true;pianovideo::decodeHevcL61=1;testClockMs=10000;
  piano_video_vt_pipeline=pipeline;
  Harness h(false,{vtclient::Kind::WebKitGpu,true});h.allowEmpty=true;
  const auto declined=h.client->stats().declined;
  const auto start=[&]{
    assert(!h.createDecoder(cc("hvc1")) && !h.startAvc(width,height,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
    assert(replyStatus(h)==0 && h.session()->config.hevcHighLevel);
    h.messages.clear();
  };
  start();
  auto *s=h.session();
  // The running format still uses the policy captured at dsta.
  pianovideo::decodeHevcL61=0;
  assert(!h.startAvc(width,height,main10.hvcc.data(),unsigned(main10.hvcc.size()),true,cc("dcan")));
  int32_t can=0;
  assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",can"),can) && can==1);
  h.messages.clear();
  const auto held=[&](unsigned i){
    IOLockLock(s->lock);
    const auto *f=s->frames.find(h.token(i));
    assert(f && f->phase==pianovideo::stream::Phase::Admitting);
    IOLockUnlock(s->lock);
    assert(native.submits==i-1 && h.admissions==i-1 && h.pending==1);
  };
  const unsigned flags=pipeline?1:0;
  for (unsigned i=1;i<=frames;++i) {
    const uint64_t last=testClockMs.load();
    if(i>1)testClockMs=last+(i-1)*1000/240-(i-2)*1000/240;
    assert(!h.submitLargeFrame(s->uuid,h.token(i),i,au,flags,i,240,1));
    if(i>1){
      held(i);
      testClockMs=last+8; // 4K Stage 2 takes 7.881 ms for this AU.
    }
    while(h.empties<i || h.admissions<i)h.pump();
  }
  assert(native.opens==1 && native.submits==frames && native.releases==frames && !native.closes);
  assert(!h.errors && !h.originalErrors && !h.pending && h.client->stats().declined==declined);
  assert(hevcStats.measuredTrips==before.measuredTrips && hevcStats.rate==before.rate);

  // Invalidate with a paced request outstanding. It owns a single original
  // error reply and has not been submitted when the native lease closes.
  assert(!h.submitLargeFrame(s->uuid,h.token(frames+1),frames+1,au,flags,frames+1,240,1));
  held(frames+1);
  h.requestType(cc("dinv"),1000);
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();
  assert(!h.dinvStatus && h.originalErrors==1 && !h.pending && native.submits==frames && native.closes==1);
  for(const auto &item:h.completions)assert(item.second==1);

  // A new HEVC session on the same connection can take the released lease.
  h.requestType(cc("-dec"),1001);
  ++h.epoch;
  pianovideo::decodeHevcL61=1;
  start();
  h.removeUuid(h.session()->uuid);h.workerThread.join();
  assert(native.opens==2 && native.closes==2 && h.client->stats().declined==declined);
  piano_video_vt_pipeline=1;pianovideo::decodeHevcL61=0;testClockMs=0;wideHeld=false;native.reset();
  std::printf("HEVC L6.1 overload PASS: %u frames offered at 240/s with reply backpressure, %s, cancel while held, same-connection reopen\n",
              frames,pipeline?"pipeline":"synchronous");
}

static void grantAndIdentityCases() {
  using namespace vtclient;
  assert(!strcmp(GrantName,"com.apple.WebKit") && sizeof GrantName==17);
  assert(!strcmp(GpuEntitlement,"com.apple.rootless.storage.WebKitGPUSandbox"));
  struct Row { const char *name, *signingId, *team; bool entitled, platform; Kind kind; };
  const char *chrome="com.google.Chrome.helper", *team="EQHXZ8M8AV";
  const Row rows[]={
    {"com.apple.WebKit.GPU","com.apple.WebKit.GPU",nullptr,true,true,Kind::WebKitGpu},
    {"com.apple.WebKit.GPU","com.apple.WebKit.GPU",nullptr,false,true,Kind::Other},
    {"com.apple.WebKit.GPU","com.apple.WebKit.GPU",nullptr,true,false,Kind::Other},
    {"com.apple.WebKit.WebContent","com.apple.WebKit.WebContent",nullptr,false,true,Kind::Other},
    {"com.apple.WebKit.Networking","com.apple.WebKit.Networking",nullptr,false,true,Kind::Other},
    {"com.apple.WebKit","unrelated",nullptr,true,true,Kind::Other},
    {"Google Chrome Helper (GPU)",chrome,team,false,false,Kind::ChromeGpu},
    {"Google Chrome Helper (Aperitif GPU)",chrome,team,false,false,Kind::ChromeGpu},
    {"Google Chrome Helper (Renderer)","com.google.Chrome.helper.renderer",team,false,false,Kind::Other},
    {"Google Chrome Helper",chrome,team,false,false,Kind::Other},
    {"Google Chrome He",chrome,team,false,false,Kind::Other},
    {"Google Chrome Helper (GPU)",chrome,"other",false,false,Kind::Other},
    {"Google Chrome Helper (GPU)","unrelated",team,false,false,Kind::Other},
    {"VTDecoderXPCService","com.apple.coremedia.videodecoder",nullptr,false,true,Kind::VtXpc},
    {"VTDecoderXPCService","com.apple.coremedia.videodecoder",nullptr,false,false,Kind::Other},
    {nullptr,nullptr,nullptr,false,false,Kind::Other},
  };
  for (const auto &row:rows) {
    const auto id=identify(grantName(row.name),row.entitled,row.platform,row.signingId,row.team,row.name);
    assert(id.kind==row.kind && id.qualifiesForGrant()==(&row==rows));
    if (id.webKitFamily && !id.qualifiesForGrant()) assert(!id.offersHevc(true));
  }
  std::puts("VT grant and attribution: 16 identities, only entitled platform WebKit GPU granted");
}

static void browserMatrix() {
  using vtclient::Kind;
  unsigned count=0;
  for (const auto kind : {Kind::WebKitGpu,Kind::ChromeGpu,Kind::VtXpc,Kind::Other}) {
    const bool webKit=kind==Kind::WebKitGpu;
    const vtclient::Identity identity{kind,webKit};
    for (bool wide : {false,true}) {
      wideHeld=wide;
      const bool offerHevc=wide || !webKit;
      Harness probe(false,identity);
      uint8_t b[128],uuid[16]={};
      Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,1);
      assert(!probe.ingress(w,b));
      const auto &reply=probe.messages.back();
      Param list;
      assert(param(reply.data(),uint32_t(reply.size()),cc(",dec"),list));
      InventoryView inventory(list.value,list.size);
      uint64_t entries;
      const auto *items=inventory.body(inventory.top,10,entries);
      assert(entries==3+unsigned(offerHevc)); // AVC, VP9 and AV1 are offered to every client.
      const auto checkCapabilities=[](const InventoryView &v,uint64_t caps,bool hevc,int level){
        uint64_t profiles;
        const auto *ids=v.body(v.key(caps,"VTSupportedProfiles"),10,profiles);
        assert(profiles==(hevc ? 2u : 3u));
        const auto per=v.key(caps,"VTPerProfileSupport");
        for (unsigned i=0;i<profiles;i++) {
          const int profile=hevc ? int(i+1) : i==0 ? 66 : i==1 ? 77 : 100;
          assert(v.integer(ids[i])==profile);
          const auto support=v.key(per,std::to_string(profile).c_str());
          assert(v.marker(v.key(support,"VTIsHardwareAccelerated"))==9);
          assert(v.integer(v.key(support,"VTMaxDecodeLevel"))==level && v.integer(v.key(support,"VTMaxPlaybackLevel"))==level);
        }
      };
      for(bool hevc : {false,true}) {
        const int level=hevc ? (wide ? 153 : 120) : (wide && !webKit ? 52 : 42);
        probe.codecQuery(hevc ? cc("hvc1") : cc("avc1"));
        assert(replyStatus(probe)==(hevc && !offerHevc ? -12910 : 0));
        if (hevc && !offerHevc) continue;
        const auto entry=items[hevc ? 1 : 0];
        const auto *codecs=inventory.body(inventory.key(entry,"VTCodecType"),10,entries);
        assert(entries==1 && inventory.string(codecs[0],hevc ? "hvc1" : "avc1"));
        checkCapabilities(inventory,inventory.key(entry,"VTDecoderCapabilities"),hevc,level);
        const auto &answer=probe.messages.back();
        Param p;assert(param(answer.data(),uint32_t(answer.size()),cc(",dca"),p));
        const InventoryView caps(p.value,p.size);checkCapabilities(caps,caps.top,hevc,level);
      }
      const auto start=[&](bool hevc,unsigned width,unsigned height,const std::vector<uint8_t> &config,bool pass) {
        native.reset();Harness h(false,identity);
        const auto before=h.client->stats();
        assert(!h.createDecoder(hevc ? cc("hvc1") : cc("avc1")));
        if (hevc && !offerHevc) assert(!h.session() && replyStatus(h)==-12910);
        else {
          assert(h.session() && !h.startAvc(width,height,config.data(),unsigned(config.size()),hevc));
          assert(replyStatus(h)==(pass ? 0 : webKit && hevc ? -12913 : -12910));
        }
        const auto after=h.client->stats();
        assert(after.admitted==before.admitted+pass && after.declined==before.declined+!pass && after.frames==before.frames);
        assert(native.opens==pass && native.prepares==pass && !native.submits);
        if(pass){h.removeUuid(h.session()->uuid);h.workerThread.join();assert(native.closes==1);}
        ++count;
      };
      start(false,1920,1080,avcfixture::Stream(1920,1080,42).avcc,true);
      start(false,3840,2160,avcfixture::Stream(3840,2160,52,4,4).avcc,wide && !webKit);
      start(true,1920,1080,hevcfixture::Fixture(8).hvcc,offerHevc);
      for(unsigned depth : {8u,10u})
        start(true,3840,2160,hevcfixture::Fixture(depth,true,3840,2160,153).hvcc,wide);
      start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,183).hvcc,false);
      start(true,4096,2160,hevcfixture::Fixture(10,true,4096,2160,153).hvcc,false);
    }
  }
  wideHeld=false;native.reset();
  std::printf("Browser VT matrix: %u starts, 8 inventories, 16 capability replies passed\n",count);
}

static void browserEnvelopeChange() {
  const vtclient::Identity identity{vtclient::Kind::WebKitGpu,true};
  native.reset();wideHeld=true;
  Harness h(false,identity);
  const hevcfixture::Fixture main10(10,true,3840,2160,153), overLevel(10,true,3840,2160,183);
  assert(!h.createDecoder(cc("hvc1")));
  // A stale registration cannot admit even 1080p after the wide arena is lost.
  wideHeld=false;
  const hevcfixture::Fixture narrow(8);
  assert(!h.startAvc(1920,1080,narrow.hvcc.data(),unsigned(narrow.hvcc.size()),true));
  assert(replyStatus(h)==-12913 && !native.opens);
  wideHeld=true;
  pianovideo::decodeWide=0;
  assert(!h.startAvc(3840,2160,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
  assert(replyStatus(h)==-12913 && !native.opens);
  pianovideo::decodeWide=1;
  assert(!h.startAvc(3840,2160,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
  assert(!replyStatus(h) && native.opens==1);
  pianovideo::decodeWide=0;
  assert(!h.startAvc(3840,2160,main10.hvcc.data(),unsigned(main10.hvcc.size()),true,cc("dcan")));
  int32_t compatible=0;
  const auto &response=h.messages.back();
  assert(paramS32(response.data(),unsigned(response.size()),cc(",can"),compatible) && compatible==1);
  pianovideo::decodeWide=1;
  auto sendFormat=[&](bool protectedSample) {
    auto body=vtfixture::sampleFormatBody(overLevel.hvcc,protectedSample,false,cc("hvc1"),3840,2160);
    auto wire=vtfixture::frameRequest(avcfixture::lengthPrefixed({overLevel.slice()}),1,1,0,72,&body);
    memcpy(wire.data()+16,h.session()->uuid,16);
    return h.ingress(wire.data(),uint32_t(wire.size()));
  };
  const auto before=h.client->stats();
  assert(sendFormat(true)==-12909 && h.client->stats().declined==before.declined);
  assert(sendFormat(false)==-12903 && sendFormat(false)==-12903);
  h.workerThread.join();
  assert(native.closes==1 && !native.submits && h.client->stats().declined==before.declined+1);
  // After the immediate retry window expires, an unrelated HEVC opener gets its normal candidate.
  testClockMs=h.client->yieldHevcUntilMs+1;
  ++h.epoch;assert(!h.createDecoder(cc("hvc1")) && replyStatus(h)==0);
  testClockMs=0;wideHeld=false;native.reset();
  std::puts("WebKit HEVC: stale reservation, changed level, protected sample, one decline and timed reopen passed");
}

// Exercise real VP9 selector/worker/callback sequences. The HFI and the
// IOSurface owner are host peers; their completions run through the VT ledger.
enum class Vp9Trip { Measured, Duration, Workload };
static void wideVp9Session(Vp9Trip reason) {
  using vtclient::Kind;
  Harness h(false,{Kind::WebKitGpu,true});
  const auto before=h.client->stats();
  const auto counters=vp9Stats;
  wideHeld=true;
  piano_video_codecs_mask=1; piano_video_vp9_native=1;
  native.reset(); native.direct=true; native.plan=0; native.submitLimit=200;
  IOMemoryDescriptor::allowInOut=true; h.allowEmpty=true;
  {std::lock_guard<std::mutex> lock(lookup.mutex); lookup.proceed=true;}
  assert(!h.createDecoder(cc("vp09")) && !h.startVp9(3840,2160,0,8,51));
  assert(replyStatus(h)==0 && h.session()->guardWide && !h.session()->wideAvcAtStart);
  auto *s=h.session();
  s->surfaces=new TestSurface(3840,2160); s->surfaceOpens=1; h.messages.clear();
  const std::vector<uint8_t> key={0x80,0x49,0x83,0x42}, shown={0x86,1,2,3}, existing={0x8a};
  const std::vector<uint8_t> super={0x84,1,2,3, 0x86,4,5,6, 0xc1,4,4,0xc1};
  int64_t pts=0;
  unsigned accepted=0;
  for (unsigned i=1;i<=130;++i) {
    const bool over=i>48;
    const auto &au=i==1 ? key : i==2 ? existing : over && reason==Vp9Trip::Workload ? super : shown;
    const unsigned step=over && reason==Vp9Trip::Measured ? 200 : 400;
    const unsigned duration=reason==Vp9Trip::Duration ? (over ? 200 : 400) : 0;
    const int rc=h.submitLargeFrame(s->uuid,h.token(i),i,au,9,pts,24000,duration);
    if (rc) {assert(rc==kBadState && i>64 && h.pending==1); break;}
    ++accepted;
    // Keep one earlier token outstanding across the software handoff.
    while(h.pending>1) h.pump();
    if(i==1){native.noShow=true; while(h.pending)h.pump(); native.noShow=false;}
    pts+=step;
  }
  assert(accepted<130 && vp9Stats.wide==counters.wide+1 && vp9Stats.admitUnknown==counters.admitUnknown+1);
  assert(vp9Stats.measuredTrips==counters.measuredTrips+(reason==Vp9Trip::Measured));
  assert(vp9Stats.rate==counters.rate+(reason==Vp9Trip::Duration));
  assert(vp9Stats.workload==counters.workload+(reason==Vp9Trip::Workload));
  while(h.pending)h.pump();
  h.workerThread.join();h.drain();
  assert(!h.errors && h.empties==1 && h.images==accepted-1 && native.closes==1 && !native.loans);
  assert(vp9Stats.frames==counters.frames+h.images && h.client->stats().frames==before.frames+h.images);
  assert(h.client->stats().admitted==before.admitted+1 && h.client->stats().declined==before.declined+1);
  for(const auto &item:h.completions)assert(item.second==1);
  ++h.epoch;
  assert(!h.createDecoder(cc("vp09")) && replyStatus(h)==kDecoderUnavailable && native.opens==1);
  ++h.epoch;
  assert(!h.createDecoder(cc("vp09")) && !h.startVp9(3840,2160,0,8,51) && native.opens==2);
  h.removeUuid(h.session()->uuid);h.workerThread.join();
  wideHeld=false; piano_video_codecs_mask=0; piano_video_vp9_native=0; native.reset();
}
static void cadenceAndTiming(){
  using pianovideo::Cadence;
  using Clock=pianovideo::FrameClock;
  assert(shouldLogMeasuredRate(1));
  assert(!shouldLogMeasuredRate(30000000));
  assert(shouldLogMeasuredRate(30000001));
  nextMeasuredLogUs=0;
  uint32_t measured;
  for (const unsigned scale : {60000u,999u}) {
    Cadence c;
    for (unsigned i=0;i<500;++i){
      int64_t value=int64_t(i)*scale/60;
      int32_t words[6]={0,0,int32_t(scale),1,0,0};
      std::memcpy(words,&value,8);
      Clock stamp;
      assert(stamp.read(reinterpret_cast<uint8_t *>(words),Clock::Decode));
      assert(!c.observe(stamp,measured));
    }
  }
  for (const unsigned milliFps : {60000u,60001u}) {
    Cadence coarse;bool trip=false;
    for(int64_t i=0;i<15000 && !trip;++i){
      // A single initial fast window followed by a legal cadence must settle.
      const auto us=i<17?i*4000:64000+((i-16)*1000000/milliFps)*1000;
      trip=coarse.observe({Clock::Decode,us,0,1000},measured);
    }
    assert(trip==(milliFps>60000));
  }
  for (auto source : {Clock::Decode,Clock::Presentation,Clock::OutputPresentation,Clock::Arrival}) {
    Cadence c; bool tripped=false;
    for (unsigned i=0;i<160 && !tripped;++i) {
      const int64_t index=source==Clock::Presentation ? (i^1u) : i;
      tripped=c.observe({source,index*1000000/61,0},measured,1);
    }
    assert(tripped && measured>=60999 && measured<=61001);
  }
  Cadence c;
  for (int i=0;i<500;++i)
    assert(!c.observe({Clock::Decode,int64_t(i%25)*4000,i/25},measured));
  for(int i=0;i<100;++i)assert(!c.observe({Clock::Presentation,1,0},measured,2));
  assert(piano_video_vt_timing_init());
  char text[384];piano_video_vt_timing_report(text,sizeof text);
  assert(std::strstr(text,"copy-frames 0") && std::strstr(text,"demt-ack-wait-us 0/0/0"));
  for(unsigned i=0;i<300;++i)recordCopyTiming({i,2*i,3*i,4*i});
  piano_video_vt_timing_report(text,sizeof text);
  assert(!std::strcmp(text,"copy-frames 256 min/avg/max lookup-us 44/171/299 map-copy-unmap-us 88/343/598 close-us 132/514/897 demt-ack-wait-us 176/686/1196"));
}
#include "vt_pipeline_cases.h"
// Exercise the runtime rollback through dsta. The same switch written after
// dsta cannot change the ownership of an original reply already in flight.
static void serialSwitchCase(){
  const uint32_t saved=piano_video_vt_pipeline;assert(saved==1);
  piano_video_vt_pipeline=0;
  native.reset();native.copyNoShow=true;native.submitLimit=4;
  Harness h(false);assert(!h.createDecoder()&&!h.startDecoder());
  assert(replyStatus(h)==0);h.messages.clear();
  piano_video_vt_pipeline=1;
  assert(!h.submitFrame(h.session()->uuid,h.token(1),1,2));
  Header ack{};
  awaitPipeline([&]{
    std::lock_guard<std::mutex> lock(h.queueMutex);
    if(h.messages.empty())return false;
    auto &b=h.messages.front();
    assert(header(b.data(),unsigned(b.size()),ack)&&ack.type==cc("Demt"));
    Param info;assert(param(b.data(),unsigned(b.size()),cc(",inf"),info)&&be32(info.value)==2);
    assert(h.completions.at(h.token(1))++==0&&h.pending==1);--h.pending;
    h.messages.pop_front();return true;
  });
  h.requestType(cc("dfin"),500);
  assert(h.admissions==0&&!h.dfinReplies&&!h.acknowledge(ack));
  while(!h.dfinReplies)h.pump();
  assert(!h.dfinStatus&&h.admissions==1&&native.releases==1&&!native.loans);
  h.removeUuid(h.session()->uuid);h.workerThread.join();
  std::puts("serial switch PASS: sync dfrm waited for Demt ACK across runtime switch");
}
// Four inputs are published up front. The scripted firmware makes one ordered
// FBD visible at a time; each guest ACK settles before the next FBD arrives.
static void quietWorkerCase()
{
  if(!timingLock) assert(piano_video_vt_timing_init());
  for (uint32_t quiet : {1u,0u}) {
    pianovideo::decodeQuiet = quiet;
    native.reset(); native.copyImages = true; native.submitLimit = 5; native.copyFbdBudget = 0;
    IOMemoryDescriptor::allowInOut = true;
    { std::lock_guard<std::mutex> l(lookup.mutex); lookup.proceed = true; }
    Harness h(false);
    std::vector<std::string> workerTrace;
    workerLogCapture=&workerTrace;
    assert(!h.createDecoder() && !h.startDecoder() && !replyStatus(h));
    workerLogCapture=nullptr;
    char report[2560];
    piano_video_latency_report(report,sizeof report);
    assert(std::strstr(report,"session 56360021") && std::strstr(report,"FBD-copied 0 0 0 0 0 0 0 0 0 0 0 0"));
    h.messages.clear();
    auto *s = h.session();
    auto *surfaces = new TestSurface; surfaces->pooled = true;
    IOLockLock(s->lock); s->surfaces=surfaces; ++s->surfaceOpens; IOLockUnlock(s->lock);

    const auto inputs=droidvm_vthost_frames_in, outputs=droidvm_vthost_frames_out, errors=droidvm_vthost_errors;
    const auto accepts=gVt.repliesAtAccept, prevented=gVt.orderPrevented;
    const auto hashes=admissionHashCalls;
    std::vector<std::string> trace;
    ioLogCapture=&trace;
    for (unsigned i=1;i<=4;++i) assert(!h.submitFrame(s->uuid,h.token(i),i,1));
    awaitPipeline([&]{return native.submits==4;});
    h.drain();
    assert(h.admissions==4 && !h.images && gVt.inFlightMax==4 && gVt.repliesAtAccept-accepts==4);
    assert(admissionHashCalls-hashes==(quiet?0u:4u));
    for (unsigned i=1;i<=4;++i) {
      ++native.copyFbdBudget;
      while (h.images<i) h.pump();
      assert(h.emitOrder.back()==h.token(i));
      awaitPipeline([&]{
        IOLockLock(s->lock);
        const bool retired=s->frames.pending==4-i;
        IOLockUnlock(s->lock);
        return retired;
      });
    }
    // All four ACKs see the same next accept. The final ACK has no successor.
    assert(!h.submitFrame(s->uuid,h.token(5),5,1));++native.copyFbdBudget;
    while(h.images<5) h.pump();
    h.requestType(cc("dfin"),500); while(!h.dfinReplies)h.pump();
    h.requestType(cc("dinv"),501); while(!h.dinvReplies)h.pump();
    h.workerThread.join();
    ioLogCapture=nullptr;
    assert(latencyCount(s->latency,timing::AckAccept)==4 && latencyCount(s->latency,timing::ReadyAck)==5);
    assert(latencyCount(s->latency,timing::FbdCopy)==5 && latencyCount(s->latency,timing::FbdDirect)==0);
    for(auto fragment:{"copy timing token","Demt ACK token","surface dispose token","surface lookup id","write-unlock token"}){
      const bool seen=std::any_of(workerTrace.begin(),workerTrace.end(),[&](const auto &line){return line.find(fragment)!=std::string::npos;});
      assert(seen==!quiet);
    }
    piano_video_latency_report(report,sizeof report);
    h.requestType(cc("-dec"),502);
    char closed[2560];piano_video_latency_report(closed,sizeof closed);
    assert(!std::strcmp(report,closed));
    assert(!h.pending && !h.errors && !h.dfinStatus && !h.dinvStatus && native.closes==1 && !native.loans);
    assert(droidvm_vthost_frames_in-inputs==5 && droidvm_vthost_frames_out-outputs==5 && droidvm_vthost_errors==errors);
    assert(gVt.orderPrevented==prevented && native.releases==5 && !lookup.held);
    for (auto fragment : {"V6: accepted session","V7e: admission reply","V5a: guest reply"}) {
      const bool seen=std::any_of(trace.begin(),trace.end(),[&](const auto &line){return line.find(fragment)!=std::string::npos;});
      assert(seen==!quiet);
    }
    IOMemoryDescriptor::allowInOut=false;
  }
  pianovideo::decodeQuiet=1;
  std::puts("quiet worker PASS: 5 ordered images per mode, ingress/worker logging, latency accounting, last-close read and next-open reset");
}

int main(int argc,char **argv){
  if(argc==2&&!std::strcmp(argv[1],"serial-direct-close")){
    serialDirectCloseCase();serialDirectCloseCase(true,true);serialDirectCloseCase(false);serialDirectCloseCase(true,true,true);return 0;
  }
  if(argc==2&&!std::strcmp(argv[1],"pool-pressure")){retainedPoolCase(false);retainedPoolCase(true);return 0;}
  if(argc==2&&!std::strcmp(argv[1],"borrow3")){borrow3CopyCase();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"quiet")){quietWorkerCase();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"two-session")){
    piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;pianovideo::decodeQuiet=1;native.reset();twoSessionCase();return 0;
  }
  if(argc==4 && (!std::strcmp(argv[1],"golden") || !std::strcmp(argv[1],"golden-verbose"))){
    assert(!frameLogging());
    if(!std::strcmp(argv[1],"golden-verbose")) pianovideo::decodeQuiet=0;
    std::printf("golden quiet=%u\n",pianovideo::decodeQuiet);
    pipelineGolden(argv[2],argv[3]);
    return 0;
  }
  if(argc==2&&!std::strcmp(argv[1],"serial")){serialSwitchCase();return 0;}
  if(argc==2){pipelineCase(argv[1]);return 0;}

  chromeVp9Default();
  cadenceAndTiming();
  grantAndIdentityCases();
  browserMatrix();
  browserEnvelopeChange();
  wideStartMatrix();
  measuredSession(false);
  measuredSession(true);
  measuredSession(true,{vtclient::Kind::WebKitGpu,true});
  std::puts("Cadence host PASS: two midstream 30-to-240 declines, prior completions, balanced loans/leases, reopen, timestamp hysteresis and 256-frame timing rollover");
  {
    Harness h(false);
    assert(!h.createDecoder(cc("avc1")));
    const auto declined = gVt.declined, rejected = gVt.rejected;
    const avcfixture::Stream clip(3840, 2160, 51, 4, 4);
    assert(!h.startAvc(clip.width, clip.height, clip.avcc.data(), unsigned(clip.avcc.size())));
    int32_t status = 0;
    assert(paramS32(h.messages.back().data(), uint32_t(h.messages.back().size()), cc(",err"), status) && status == kUnsupported);
    assert(gVt.declined == declined + 1 && gVt.rejected == rejected);
    assert(gVt.lastDeclinedWidth == 3840 && gVt.lastDeclinedHeight == 2160);
    assert(!native.opens && !native.prepares);
  }
  assert(piano_video_vt_park_ms==500);   // the code default (combined13): parking is on without a boot argument
  assert(piano_video_vt_retire_wait_ms==250);   // IRIS-2SESSION (b): the drain wait is on without a sysctl write
  piano_video_vt_park_ms=0;              // the older cases below are written for the switch off; parkCases() sets it itself
  piano_video_vt_retire_wait_ms=0;       // ditto for the drain wait; retireWaitCases() sets it itself
  piano_video_vp9_native=0;              // exercise the explicit stub overrides
  piano_video_av1_native=0;
  codecMaskCases();
  vp9NativeCases();
  for (auto reason : {Vp9Trip::Measured,Vp9Trip::Duration,Vp9Trip::Workload}) wideVp9Session(reason);
  std::puts("WebKit VP9: 3 wide sessions, visible and NOSHOW attribution, timed/untimed and hidden-workload declines, drain, retry and reopen passed");
  av1NativeCases();
  const unsigned inventoryCases=codecInventoryCases();
  emptyEncoderInventory();
  encoderOffDispatch();
  for(bool midLookup:{false,true}){Harness h;h.boundary(midLookup);h.invalidate(midLookup);h.reopen();}
  epochCases();
  sameUuidEpochCase();
  borrowedSurfaceCleanupCase();
  const auto abandonmentCases=abandonedDecoderCases();
  deadlineCases();
  failureCases();
  borrow3CopyCase();
  retainedPoolCase(false);retainedPoolCase(true);
  serialDirectCloseCase();serialDirectCloseCase(true,true);serialDirectCloseCase(false);serialDirectCloseCase(true,true,true);
  for (auto kind : {vtclient::Kind::WebKitGpu, vtclient::Kind::ChromeGpu, vtclient::Kind::VtXpc, vtclient::Kind::Other})
    directCases({kind,kind==vtclient::Kind::WebKitGpu});
  char state[3072];piano_video_vt_report(state,sizeof state);
  unsigned row=0;
  for (const char *name : {"webkit-gpu","chrome-gpu","vt-xpc","other"}) {
    const auto stats=clientStats[row++];
    char expected[128];
    std::snprintf(expected,sizeof expected,"%s admitted %llu declined %llu frames-out %llu\n",name,stats.admitted,stats.declined,stats.frames);
    assert(stats.admitted && stats.declined && stats.frames>=4 && std::strstr(state,expected));
  }
  aerialsSynchronousCase();
  twoSessionCase();
  quietWorkerCase();
  for(const auto *scenario:pipelineScenarios)pipelineCase(scenario);
  serialSwitchCase();
  corruptDropCases();
  parkCases();
  retireWaitCases();
  erroredRetireCase();
  au4mCases();
  ffmpegSampleCases();
  std::printf("VT cancel host PASS real-worker Dbuf wire-admission credits11 empty/full-invalidate ACK-deadline consecutive-epochs "
    "au-cap-4m; ffmpeg-shaped-dfrm no-ssiz-stia accepted-worker-submitted note-once-per-session byte-exact-refusals-kept; "
    "codec-mask stub lane mask0-unsupported mask1-vp09 mask2-av01 mask3-both counted-in-state av1-native-off-stub-declined-path-unchanged av1-native-on-native-entry-decline-bare-fds "
    "decs-inventory mask0-byte-identical mask1-vp09 mask2-av01 mask3-both encs-unchanged (%u cases); abandonment %u/%u\n",
    inventoryCases,abandonmentCases,abandonmentCases);
  assert(pianovideo::decodeHevcL61==0);
  aerialCadence();
  hevcOverBudget(true);
  hevcOverBudget(false);
}
