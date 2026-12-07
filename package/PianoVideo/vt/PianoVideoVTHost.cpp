// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Native V6 endpoint of the approved UniXNU VT frontend (vt/UPSTREAM).
// One exclusive, bounded AVC/HEVC stream. Selector3 snapshots,
// validates and enqueues. The worker pumps HFI during asynchronous guest waits;
// output lookups/maps are scoped to one picture. An emitted picture retains its credit until ACK.
#ifndef PIANO_VIDEO_VT_HOST_TEST
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <libkern/crypto/sha2.h>
#endif
#include "PianoVideoVTWire.h"
#include "PianoVideoVTClient.h"
#include "PianoVideoVTContract.h"
#include "PianoVideoVTSurface.h"
#include "PianoVideoVTEncodeWire.h"
#include "../VideoStreamState.h"
#include "../VideoDecodeControls.h"
using pianovideo::frameLogging;
#include "../VideoDirectAttributes.h"
using namespace vtwire;
using pianovideo::native::Frame;
namespace vtclient = pianovideo::vtclient;
namespace timing = pianovideo::timing;
namespace contract = pianovideo::vtcontract;
extern "C" {
volatile uint32_t droidvm_vthost_sessions, droidvm_vthost_frames_in, droidvm_vthost_frames_out, droidvm_vthost_errors;
volatile uint32_t droidvm_vthost_error_stage, droidvm_vthost_replies, droidvm_vthost_unknown, droidvm_vthost_last_unknown;
volatile int32_t droidvm_vthost_error_value;
int proc_selfpid(void);
task_t proc_task(proc_t);
// machdep.piano_video_vt_park (ms, default 500 = the daily behaviour since combined13, no boot argument needed; 0 = off): a started decoder session of a client that has had nothing pending for this
// long gives its native lease up when the same client creates another decoder, instead of that decoder being refused.
volatile uint32_t piano_video_vt_park_ms = 500;
volatile uint32_t piano_video_vt_pipeline = 1; // latched at decoder start
// IRIS-2SESSION (b): machdep.piano_video_retire_wait_ms (default 250; 0 = today's behaviour exactly). A client's second
// +dec gives its healthy started predecessor up to this many ms to go QUIET (nothing pending, owed or rejected, idle
// >= the floor below) before the park at piano-video-vt-park runs; on budget expiry the +dec is refused as before.
volatile uint32_t piano_video_vt_retire_wait_ms = 250;
volatile uint32_t piano_video_au_4m = 0;   // piano-video-au-4m (PianoVideo.cpp's readArgs): 0 the 1 MiB AU path, 1 4 MiB
// piano-video-codecs offers VP9 on bit 0 and AV1 on bit 1. The default
// publishes native VP9 profile 0 and AV1 Main 8. Wide formats need the wide reservation.
volatile uint32_t piano_video_codecs_mask = pianovideo::kDefaultVideoCodecsMask;
// Root can select the VP9 diagnostic stub via piano-video-vp9-native=0 or the matching sysctl.
volatile uint32_t piano_video_vp9_native = pianovideo::kDefaultVp9Native;
// Root can select the AV1 diagnostic stub via piano-video-av1-native=0 or the matching sysctl.
volatile uint32_t piano_video_av1_native = pianovideo::kDefaultAv1Native;
// IRIS-LEASE: errored sessions whose native close released the lease (a picture-level error on a healthy core). Bumped by
// piano_video_native_close (PianoVideo.cpp); reported as `lease-recovered` in machdep.piano_video_vt_state.
volatile uint64_t piano_video_lease_recovered = 0;
uint64_t piano_video_direct_lock_refusals = 0;
uint64_t piano_video_direct_pool_pressure = 0;
uint64_t piano_video_direct_dbuf_unavailable = 0;
uint64_t piano_video_direct_missing_destination = 0;
// machdep.piano_video_vt_state: what happened to every decoder request, independent of the kernel log.
void piano_video_vt_report(char *text, unsigned long size);
bool piano_video_vt_timing_init();
void piano_video_vt_timing_report(char *text, unsigned long size);
}
namespace {
// Counters only; each is written from one selector or the one worker at a time closely enough for a report.
struct VtStats {
  uint64_t created=0, refusedBusy=0, refusedOther=0, started=0, declined=0, rejected=0, nativeBusy=0, prepareFailed=0, closed=0;
  uint64_t parked=0, parkedFrames=0, retired=0, retired2nd=0, quietTimeouts=0;
  // Row 66 v4: the most decoders one client held live at once, and how many +dec were admitted beside a live decoder
  // (machdep.piano_video_vt_state concurrent-high-water / second-session-admits).
  unsigned liveMax=0;
  uint64_t secondAdmits=0;
  uint32_t inFlightMax=0;
  uint64_t repliesAtAccept=0, orderPrevented=0;
  uint64_t largestAu=0, refusedAuCap=0, refusedMessage=0;
  uint64_t vp09Asked=0, av01Asked=0;   // piano-video-codecs stub lane: the dsta requests that came for those fourccs
  int lastRefusedPid=0, lastBusyPid=0;
  uint64_t lastRefusedIdleMs=0;
  uint32_t lastRefusedPending=0, lastDeclinedWidth=0, lastDeclinedHeight=0;
  int lastNativeBusy=0;
} gVt;
constexpr int kBadData = -12909, kUnsupported = -12910, kBadState = -12903, kDecodeError = -12911, kNoMemory = -12904;
struct DecodeStats {
  unsigned long long narrow, wide, frames, unknown, rate, level, workload, envelope, format;
  unsigned long long admitUnknown, measuredTrips, measuredMilliFps, admittedLevelHigh;
};
DecodeStats avcStats{}, hevcStats{}, vp9Stats{};
DecodeStats *decodeStats(uint32_t fourcc) {
  return fourcc == cc("avc1") ? &avcStats : fourcc == cc("hvc1") ? &hevcStats : fourcc == cc("vp09") ? &vp9Stats : nullptr;
}
struct ClientStats { unsigned long long admitted, declined, frames; };
ClientStats clientStats[4]{};
static_assert(unsigned(vtclient::Kind::Other) + 1 == sizeof clientStats / sizeof clientStats[0]);
// CoreVideo's kCVReturnWouldExceedAllocationThreshold, when forwarded in a Dbuf reply.
constexpr int kPoolAllocationThreshold = -6689;
constexpr int kDecoderUnavailable = -12913; // kVTVideoDecoderNotAvailableNowErr
constexpr char kMeasuredRateDecline[] = "declined-rate-measured";
uint64_t nextMeasuredLogUs = 0;

bool shouldLogMeasuredRate(uint64_t nowUs) {
  constexpr uint64_t intervalUs = 30 * 1000000;
  uint64_t next = __atomic_load_n(&nextMeasuredLogUs,__ATOMIC_RELAXED);
  return nowUs >= next && __atomic_compare_exchange_n(&nextMeasuredLogUs,&next,nowUs+intervalUs,
    false,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
}

struct Client;
namespace encoder { struct EncoderSession; }
struct Session {
  Client *client = nullptr;
  uint8_t uuid[16] = {};
  uint32_t native = 0, selectedCodec = 0;
  uint32_t leased = 0;   // IRIS-LEASE: the native session this decoder took; kept after the worker gives it up, for the retire log
  IOLock *lock = nullptr;
  bool wideAvcAtStart=false, wideHevcAtStart=false, guardWide=false;
  const char *admissionDecline=nullptr;
  pianovideo::Cadence cadence, vp9WorkCadence;
  pianovideo::HevcPacer hevcPacer;
  uint32_t cadenceMilliFps = 0;
  unsigned overDuration = 0;
  timing::Histogram latency;
  uint64_t readyUs=0, emitUs=0, ackWaitUs=0;
  // Only one Demt is on the wire. Keep its publication time when the worker
  // prepares a successor or transfers this request to the teardown waiter.
  uint64_t timedAckRequest=0, timedReadyUs=0;
  bool timedImage=false;
  // At most one successful ACK per credit before the next admission. Ingress
  // already serializes both events; pair each ACK with the first later accept.
  uint64_t pendingAckUs[pianovideo::stream::Credits] = {};
  unsigned ackCount=0;
  struct CopyTiming { uint64_t lookup, copy, close, ack; } copyTiming{};
  bool started=false, stopping=false, invalidating=false, workerRunning=false, abandoning=false;
  uint64_t invalidateRequest=0, invalidateDeadline=0;
  pianovideo::codec::Config config;
  // The transport serializes dcan and dfrm. The worker only reads config.
  pianovideo::codec::Config formatScratch;
  pianovideo::stream::Ledger frames;
  struct Input { uint8_t *bytes=nullptr; uint32_t size=0; uint64_t reply=0, deadline=0, acceptedUs=0; } inputs[pianovideo::stream::Credits];
  contract::RejectedFrames rejected;
  bool finishWanted=false;
  // IINA.md: FFmpeg/mpv dfrms carry no ssiz/stia; the acceptance note is logged once per
  // session (the first FFmpeg-shaped admission), not at the picture rate.
  bool loggedFFmpegSample=false;
  uint64_t finishRequest=0;
  int firstError=0, closeError=0, completionError=0;
  pianovideo::stream::Guest guest;
  uint32_t replySurfaceID=0;
  bool replyHasSurface=false;
  int replyError=0;
  uint8_t replyUuid[16]={};
  IOUserClient *surfaces=nullptr;
  bool surfacesBorrowed=false;
  OSObject *kernelSurface=nullptr;   // piano-video-vt-borrow=3: the surface object itself (no user-client lookup, no lease)   // piano-video-vt-borrow: the owner task's own IOSurfaceRoot client, never closed by us
  unsigned surfaceOpens=0,surfaceCloses=0,maps=0;
  pianovideo::vtsurface::Lease surfaceLease;
  uint32_t writeSurfaceID=0;
  unsigned surfaceLookups=0,surfaceInvalidates=0,surfaceReleases=0;
  Frame frame;
  uint64_t currentToken=0;
  bool current=false, currentAccepted=false, currentEmitted=false, currentImage=false;
  int currentError=0;
  // The emitted picture owns only its ACK and publication credit. The next
  // picture has exclusive use of frame, Dbuf, and the existing surface lease.
  bool pipeline=false;
  // Row 66: this client completes every frame before its dfrm reply (legacy synchronous
  // path: async flag cleared at admission, pipeline off). See aerialsClient().
  bool syncCompletion=false;
  struct PendingEmit {
    pianovideo::stream::Guest ack;
    uint64_t token=0, sentUs=0, waitUs=0;
    uint32_t surfaceID=0;
    int replyError=0;
    bool accepted=false, image=false;
    CopyTiming timing{};
  } emitted;
  struct PreparedEmit {
    bool ready=false, hasUuid=false, missingDestination=false;
    int error=0;
    uint8_t uuid[16]={};
  } prepared;
  // Direct output (VideoDirect.h), latched at dsta. One armed picture at a time: its destination is fetched (Dbuf) before the AU
  // is submitted, armed under a RAW slot, and emitted when the firmware returns that slot. A destination the firmware did
  // not show (NOSHOW) stays held for the next picture.
  enum class Direct : uint8_t { Idle, Surface, Submit, Decode };
  bool direct=false, directHeld=false, directPlanned=false;
  Direct directStage=Direct::Idle;
  int directInput=-1;
  uint8_t directUuid[16]={};
  contract::Surface directSurface;
  int directError=0;
  unsigned directPictures=0, directCopies=0, directEmpty=0;
  // Parking (piano_video_vt_park_ms): the last accepted picture, and whether the session gave its native lease up while
  // idle. A parked session stays addressable by its UUID; it decodes nothing more (a later dfrm fails that picture).
  uint64_t lastFrameMs=0;
  bool parked=false;
};
struct Client {
  void *transport = nullptr;
  bool (*send)(void *, const uint8_t *, uint32_t) = nullptr;
  task_t task = nullptr;
  vtclient::Identity identity;
  ClientStats &stats() const { return clientStats[unsigned(identity.kind)]; }
  void recordDecline() const { __atomic_fetch_add(&stats().declined, 1, __ATOMIC_RELAXED); }
  uint64_t yieldHevcUntilMs = 0, yieldVp9UntilMs = 0; // next creation attempt during WebKit's flush
  int pid = 0;
  // Row 66: the owning process's kernel name (proc_name: p_comm, 16 characters), read once at open as the
  // transport reads its owner name. Empty when the process cannot be named.
  char name[32] = {};
  bool aerialsSyncLogged = false;
  IOLock *lock = nullptr;
  // Row 66 v3: the client's live decoders. `session` is the first: the park/retire gate and every one-decoder path read it.
  // `second` holds a decoder only while the client runs two at once, which the native layer's piano_video_native_session_limit()
  // must allow (the kext answers 1, so it stays null there and every client is the one-pointer client it was). Requests and
  // guest replies are addressed by UUID (findSession); each -dec/dinv/close touches only the session it names.
  static constexpr unsigned Live = 2;
  Session *session = nullptr, *second = nullptr;
  static constexpr unsigned Parked = 4;
  Session *parked[Parked] = {};
  encoder::EncoderSession *encoderSession = nullptr;
  uint64_t nextEncoderRequest = 0x10000;
  // A new session may reuse its predecessor's UUID on this transport.
  uint64_t nextRequest = 100;
  uint64_t takeRequest() { return nextRequest ? nextRequest++ : 0; }
};
// Row 66 v3: the live decoder owning a UUID. Every decoder message and every guest reply (Dbuf, Demt) carries it.
Session *findSession(const Client *c,const uint8_t *uuid){
  if(c->session&&!memcmp(c->session->uuid,uuid,16))return c->session;
  if(c->second&&!memcmp(c->second->uuid,uuid,16))return c->second;
  return nullptr;
}
unsigned liveSessions(const Client *c){return unsigned(c->session!=nullptr)+unsigned(c->second!=nullptr);}
// Frees the slot holding s. The other slot is untouched.
void detachLive(Client *c,Session *s){if(c->session==s)c->session=nullptr;else if(c->second==s)c->second=nullptr;}
// The first free live slot; nullptr when the client holds its Live limit.
Session **freeLiveSlot(Client *c){if(!c->session)return &c->session;if(!c->second)return &c->second;return nullptr;}
void delivered(Session *s) {
  droidvm_vthost_frames_out=droidvm_vthost_frames_out+1;
  __atomic_fetch_add(&s->client->stats().frames, 1, __ATOMIC_RELAXED);
  if (auto *stats = decodeStats(s->selectedCodec)) __atomic_fetch_add(&stats->frames, 1, __ATOMIC_RELAXED);
}
bool webKitFallback(const Session *s) {
  return (s->selectedCodec == cc("hvc1") || s->selectedCodec == cc("vp09")) &&
         s->client->identity.kind == vtclient::Kind::WebKitGpu;
}
// Row 66 (REA-row66-keep-hwdecode): WallpaperAerialsExtension drops its last VTDecompressionSession reference
// without VTDecompressionSessionInvalidate while asynchronous frames are still tracked. When a tracked frame then completes,
// Apple's paravirtualized decoder runs the client callback under its derived-storage os_unfair_lock, the duct's
// frame-tracking cleanup finalizes the session, and ParavirtualizedVideoDecoder_Invalidate re-locks that same lock
// (_os_unfair_lock_recursive_abort). The re-entry is in Apple's guest binary. Its DecodeFrame sends the final dfrm
// fragment sync-with-reply and blocks until we answer it, even for an async-flagged frame: so that one client runs on the
// legacy synchronous path (Session::syncCompletion). The async flag is cleared at admission and the pipeline is off for its
// session, so each dfrm reply follows its Demt ACK; when DecodeFrame returns the callback has run and no frame is tracked,
// and a release on any thread after it cannot re-enter the lock. Hardware decode stays.
// The kernel name is p_comm (MAXCOMLEN 16): the tablet consoles show "owner pid N name WallpaperAerials".
constexpr char kAerialsName[] = "WallpaperAerials";
bool aerialsClient(const Client *c) { return !strcmp(c->name, kAerialsName); }
void failure(Session *s, uint32_t stage, int error) {
  droidvm_vthost_errors = droidvm_vthost_errors + 1;
  droidvm_vthost_error_stage = stage;
  droidvm_vthost_error_value = error;
  if (s) { IOLockLock(s->lock); if (!s->firstError) s->firstError = error; IOLockUnlock(s->lock); }
  IOLog("PianoVideoVT V5a: first-error stage %u status %d session %u\n", stage, error, s ? s->native : 0);
}
bool send(Client *c, const Writer &w, const uint8_t *b) {
  const bool ok = w.ok() && c->send(c->transport,b,w.size());
  if (ok) droidvm_vthost_replies = droidvm_vthost_replies + 1;
  else failure(nullptr,20,kDecodeError);
  return ok;
}
bool status(Client *c, const Header &h, int error) {
  uint8_t b[128]; Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),error);
  if (error || frameLogging())
    IOLog("PianoVideoVT V5a: reply %c%c%c%c request %llu status %d\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,error);
  return send(c,w,b);
}
void hash(const uint8_t *b, uint32_t n, char out[65]) {
  SHA256_CTX ctx;SHA256_Init(&ctx);SHA256_Update(&ctx,b,n);uint8_t digest[32];SHA256_Final(digest,&ctx);
  const char hex[]="0123456789abcdef";for(unsigned i=0;i<32;++i){out[2*i]=hex[digest[i]>>4];out[2*i+1]=hex[digest[i]&15];}out[64]=0;
}
IOService *surfaceRoot() {
  OSDictionary *matching=IOService::nameMatching("IOSurfaceRoot");
  IOService *root=matching?IOService::waitForMatchingService(matching,1000000000ULL):nullptr;
  OSSafeReleaseNULL(matching);return root;
}
IOReturn surfaceMethod(Session *s,uint32_t selector,uint32_t id,void *output=nullptr,uint32_t *bytes=nullptr) {
  uint64_t scalar=id;
  IOExternalMethodArguments a={};a.version=kIOExternalMethodArgumentsCurrentVersion;a.selector=selector;
  a.scalarInput=&scalar;a.scalarInputCount=1;a.structureOutput=output;a.structureOutputSize=bytes?*bytes:0;
  IOUserClient2022 *client=OSDynamicCast(IOUserClient2022,s->surfaces);
  const IOReturn rc=client?client->externalMethod(selector,reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&a)):
    s->surfaces->callExternalMethod(selector,&a);
  if(bytes)*bytes=uint32_t(a.structureOutputSize);return rc;
}
IOReturn surfaceLockMethod(IOUserClient *surfaces,uint32_t selector,uint32_t id,uint32_t options,void *output,uint32_t &bytes){
  const pianovideo::vtsurface::WriteRequest input={id,options,0};
  IOExternalMethodArguments a={};a.version=kIOExternalMethodArgumentsCurrentVersion;a.selector=selector;
  a.structureInput=&input;a.structureInputSize=sizeof input;a.structureOutput=output;a.structureOutputSize=bytes;
  IOUserClient2022 *client=OSDynamicCast(IOUserClient2022,surfaces);
  const IOReturn rc=client?client->externalMethod(selector,reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&a)):
    surfaces->callExternalMethod(selector,&a);
  bytes=uint32_t(a.structureOutputSize);return rc;
}
bool unlockSurfaceWrite(Session *s){
  if(!s->writeSurfaceID)return true;
  const uint32_t id=s->writeSurfaceID;uint32_t seed=0,bytes=sizeof seed;
  const IOReturn rc=surfaceLockMethod(s->surfaces,pianovideo::vtsurface::WriteUnlock,id,0,&seed,bytes);
  // A successful operation released the lock even if its output is malformed.
  if(!rc)s->writeSurfaceID=0;
  if (rc || frameLogging())
    IOLog("PianoVideoVT V9i: write-unlock token %llu id %u status %08x bytes %u seed %u\n",s->frame.token,id,rc,bytes,seed);
  if(rc||bytes!=sizeof seed){failure(s,82,rc?int(rc):kBadData);return false;}
  return true;
}
// LT-B5 (ANALYSIS.md section 12 of 20261124-browser-gpu): a sandboxed client's surfaces may refuse a lookup by ID through a second
// IOSurfaceRoot client of the same task (27.3 "disallowing global lookups"; WebKit's GPU process: kIOReturnNotPermitted). With boot-arg
// piano-video-vt-borrow=1 the lookup is retried once through that task's own existing IOSurfaceRoot client (IOUserClientCreator
// "pid N, ..."), which already holds the surface. The borrowed client is retained, never closed by us.
void closeSurface(Session *s);
// B1 records survive the kernel ring buffer: the last 8 B1 lines as properties piano-video-vt-b1-<n> on the PV driver service (ioreg).
static void b1Record(const char *line){
  static unsigned seq=0;OSDictionary *m=IOService::nameMatching("AppleVideoToolboxParavirtualizationDriver");
  IOService *pv=m?IOService::copyMatchingService(m):nullptr;OSSafeReleaseNULL(m);if(!pv)return;
  char key[40];snprintf(key,sizeof key,"piano-video-vt-b1-%u",seq++%8);pv->setProperty(key,line);pv->release();
}
// default 3 (the kernel-surface copy) since y12i; piano-video-vt-borrow=0 off, 1/2 the diagnostic lookup walks
static int pianoVtBorrowMode(){static int b=-1;if(b<0){uint32_t v=3;PE_parse_boot_argn("piano-video-vt-borrow",&v,sizeof v);b=int(v);}return b;}
static bool pianoVtBorrow(){return pianoVtBorrowMode()>=1;}
// piano-video-vt-borrow=2 (diagnostic, LT-B5): once per boot, try the refused surface ID through EVERY IOSurfaceRoot client and record
// which creator's client accepts it (find_surface admits the owner task or a client that knows it); each accepted lookup is undone at
// once on that same client (selector 56 invalidate, 1 release: the lease's own pair). Nothing is copied.
static IOReturn clientMethod(IOUserClient *u,uint32_t selector,uint32_t id,void *out,uint32_t *bytes){
  uint64_t scalar=id;IOExternalMethodArguments a={};a.version=kIOExternalMethodArgumentsCurrentVersion;a.selector=selector;
  a.scalarInput=&scalar;a.scalarInputCount=1;a.structureOutput=out;a.structureOutputSize=bytes?*bytes:0;
  IOUserClient2022 *c=OSDynamicCast(IOUserClient2022,u);
  const IOReturn rc=c?c->externalMethod(selector,reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&a)):u->callExternalMethod(selector,&a);
  if(bytes)*bytes=uint32_t(a.structureOutputSize);return rc;
}
static void b1Record(const char *line);
static void diagRecord(const char *line){   // separate keys: the 8-slot B1 ring overwrote the diagnostic in qualvtg6
  static unsigned seq=0;if(seq>=24)return;OSDictionary *m=IOService::nameMatching("AppleVideoToolboxParavirtualizationDriver");
  IOService *pv=m?IOService::copyMatchingService(m):nullptr;OSSafeReleaseNULL(m);if(!pv)return;
  char key[40];snprintf(key,sizeof key,"piano-video-vt-diag-%02u",seq++);pv->setProperty(key,line);pv->release();
}
static void diagOwner(IOUserClient *mine,uint32_t id){
  static bool done=false;if(done||pianoVtBorrowMode()!=2)return;done=true;
  IOService *root=surfaceRoot();if(!root)return;constexpr uint32_t bytes=0xc68;uint8_t *buf=static_cast<uint8_t *>(IOMallocZero(bytes));
  unsigned tried=0,ok=0;OSIterator *it=buf?root->getClientIterator():nullptr;
  if(it){while(OSObject *o=it->getNextObject()){IOUserClient *u=OSDynamicCast(IOUserClient,o);if(!u||u==mine)continue;++tried;
      uint32_t n=bytes;const IOReturn rc=clientMethod(u,4,id,buf,&n);
      if(!rc){++ok;OSObject *c=u->copyProperty("IOUserClientCreator");OSString *cs=OSDynamicCast(OSString,c);
        clientMethod(u,56,id,nullptr,nullptr);clientMethod(u,1,id,nullptr,nullptr);
        char line[160];snprintf(line,sizeof line,"diag id %u ACCEPTED by %s",id,cs?cs->getCStringNoCopy():"?");IOLog("PianoVideoVT B1: %s\n",line);diagRecord(line);
        OSSafeReleaseNULL(c);}}
    it->release();}
  char line[160];snprintf(line,sizeof line,"diag id %u tried %u clients, %u accepted",id,tried,ok);IOLog("PianoVideoVT B1: %s\n",line);diagRecord(line);
  if(buf)IOFree(buf,bytes);OSSafeReleaseNULL(root);
}
// Every IOSurfaceRoot client of the task (a sandboxed process may hold several: CoreVideo's, Metal's), retained, in registry order; the
// diagnostic line lists how many clients each pid has.
// pid > 0: that task's clients ("pid N,"); pid == 0: every client whose creator names a WebKit process ("com.apple.WebKit"), other pids
// included. IOSurface.kext find_surface (27.3) admits a lookup when the surface's owner task (+0x170) is the looking task, or the client
// already knows the surface, or the surface is global. WebKit re-assigns its decode-pool surfaces to the WebContent task
// (IOSurfaceSetOwnershipIdentity, s_set_ownership) and the pool reuses them, so the GPU task's own client is refused.
static unsigned ownerSurfaceClients(IOUserClient *mine,int pid,IOUserClient **out,unsigned max){
  IOService *root=surfaceRoot();if(!root)return 0;
  char want[24];snprintf(want,sizeof want,"pid %d,",pid);const size_t n=strlen(want);
  unsigned count=0,total=0;OSIterator *it=root->getClientIterator();
  if(it){while(OSObject *o=it->getNextObject()){IOUserClient *u=OSDynamicCast(IOUserClient,o);if(!u||u==mine)continue;++total;
      OSObject *c=u->copyProperty("IOUserClientCreator");OSString *cs=OSDynamicCast(OSString,c);
      const bool match=cs&&(pid>0?!strncmp(cs->getCStringNoCopy(),want,n):strnstr(cs->getCStringNoCopy(),", com.apple.WebKit",cs->getLength()+1)!=nullptr);
      if(match&&pid==0&&frameLogging()){char line[160];snprintf(line,sizeof line,"candidate %s",cs->getCStringNoCopy());IOLog("PianoVideoVT B1: %s\n",line);b1Record(line);}
      OSSafeReleaseNULL(c);
      if(match&&count<max){u->retain();out[count++]=u;}}
    it->release();}
  if(frameLogging()){char line[160];snprintf(line,sizeof line,"IOSurfaceRoot has %u other clients, %u of pid %d",total,count,pid);
   IOLog("PianoVideoVT B1: %s\n",line);b1Record(line);}
  OSSafeReleaseNULL(root);return count;
}
// LT-B5 qualvtg7: no IOSurfaceRoot client of any of the 24 accepts the surface (diag), so its owner task (WebKit re-owns decode-pool
// surfaces to the WebContent process, which has no IOSurfaceRoot client: its sandbox) is reached by opening a client FOR that task
// (IOSurfaceRoot::newUserClient from the kernel, as for the GPU task): find_surface's rule (1) owner == task then admits it. The
// candidates are the other com.apple.WebKit processes with pids near the GPU process's (WebKit launches its processes together).
static IOUserClient *ownerTaskClient(int gpuPid,uint32_t id,int *ownerPid){
  IOService *root=surfaceRoot();if(!root)return nullptr;constexpr uint32_t bytes=0xc68;uint8_t *buf=static_cast<uint8_t *>(IOMallocZero(bytes));
  IOUserClient *found=nullptr;unsigned tried=0;
  // borrow=2 (diagnostic): every process, pid 0..99999 (qualvtg8: no WebKit task owns it); borrow=1: WebKit tasks near the GPU pid
  const bool all=pianoVtBorrowMode()==2;
  for(int pid=all?0:gpuPid-400;buf&&!found&&pid<=(all?99999:gpuPid+400);++pid){
    if((!all&&pid<=1)||pid==gpuPid)continue;char name[32]={};proc_name(pid,name,sizeof name);
    if(!all&&strncmp(name,"com.apple.WebKit",16))continue;
    if(all&&(!name[0]||pid==0))continue;
    proc_t pr=proc_find(pid);if(!pr)continue;task_t t=proc_task(pr);
    IOUserClient *c=nullptr;const IOReturn orc=t?root->newUserClient(t,t,0,nullptr,&c):kIOReturnNotFound;++tried;
    IOReturn lrc=kIOReturnNotFound;
    if(!orc&&c){uint32_t n=bytes;lrc=clientMethod(c,4,id,buf,&n);
      if(!lrc){clientMethod(c,56,id,nullptr,nullptr);clientMethod(c,1,id,nullptr,nullptr);found=c;*ownerPid=pid;}
      else{c->clientClose();c->release();}}
    proc_rele(pr);
    if(frameLogging()&&(!all||!lrc)){char line[160];snprintf(line,sizeof line,"owner-task try pid %d %s: open %08x lookup %08x",pid,name,orc,lrc);IOLog("PianoVideoVT B1: %s\n",line);diagRecord(line);}
  }
  if(frameLogging()){char line[160];snprintf(line,sizeof line,"owner-task scan id %u: %u WebKit tasks tried, %s",id,tried,found?"FOUND":"none");IOLog("PianoVideoVT B1: %s\n",line);diagRecord(line);}
  if(buf)IOFree(buf,bytes);OSSafeReleaseNULL(root);return found;
}
// LT-B5 (owner 11:55: carry the output surface itself instead of a by-ID lookup): piano-video-vt-borrow=3 takes the IOSurface object
// straight from IOSurfaceRoot's table when every lookup path refuses it (qualvtg4-9: no client of any of 507 tasks is admitted by
// find_surface). Field offsets of the pinned 27.3 IOSurface.kext (KC kc273-mac17j, ~/scratch/iosurface-re disassembly):
//   IOSurfaceRoot: +0xd0 IOSurface ** table, +0xd8 uint32 count, +0x140 IOLock * (lookupSurface takes it around find_surface)
//   IOSurface: +0x10 id, +0x30 IOMemoryDescriptor *, +0x80 pixel format, +0x88 alloc offset, +0x90 alloc size, +0x98 plane count,
//              +0x180 plane records (56 bytes: +0 width, +8 height, +0x18 offset, +0x20 bytes per row)
// The copy maps [alloc offset, +alloc size) of the surface's own memory descriptor into the kernel. Guarded: the id read back,
// 420v/x420 two planes, sizes in bounds; any mismatch refuses (no guess).
static OSObject *kernelSurfaceFor(uint32_t id,contract::Surface &v){
  IOService *root=surfaceRoot();if(!root)return nullptr;
  const uint8_t *r=reinterpret_cast<const uint8_t *>(root);OSObject *found=nullptr;
  IOLock *lock=*reinterpret_cast<IOLock *const *>(r+0x140);
  if(lock){IOLockLock(lock);
    OSObject *const *table=*reinterpret_cast<OSObject *const *const *>(r+0xd0);const uint32_t count=*reinterpret_cast<const uint32_t *>(r+0xd8);
    if(table&&id<count){OSObject *o=table[id];const uint8_t *b=reinterpret_cast<const uint8_t *>(o);
      if(o&&*reinterpret_cast<const uint32_t *>(b+0x10)==id){o->retain();found=o;}}
    IOLockUnlock(lock);}
  OSSafeReleaseNULL(root);
  if(!found)return nullptr;
  const uint8_t *b=reinterpret_cast<const uint8_t *>(found);
  v=contract::Surface();v.id=id;v.base=1;v.format=*reinterpret_cast<const uint32_t *>(b+0x80);v.size=*reinterpret_cast<const uint64_t *>(b+0x90);
  v.planes=*reinterpret_cast<const uint32_t *>(b+0x98);
  const uint8_t *pl=*reinterpret_cast<const uint8_t *const *>(b+0x180);
  if(pl&&v.planes==2)for(unsigned i=0;i<2;++i){const uint8_t *q=pl+56*i;
    v.plane[i]={*reinterpret_cast<const uint64_t *>(q),*reinterpret_cast<const uint64_t *>(q+8),*reinterpret_cast<const uint64_t *>(q+0x18),
                *reinterpret_cast<const uint64_t *>(q+0x20),0};}
  if(frameLogging()){
    char line[200];snprintf(line,sizeof line,"kernel surface id %u format %08x planes %u alloc %llu+%llu p0 %llux%llu off %llu bpr %llu p1 off %llu bpr %llu",id,v.format,v.planes,
    *reinterpret_cast<const uint64_t *>(b+0x88),v.size,v.plane[0].width,v.plane[0].height,v.plane[0].offset,v.plane[0].stride,v.plane[1].offset,v.plane[1].stride);
    IOLog("PianoVideoVT B3: %s\n",line);diagRecord(line);
  }
  return found;
}
bool lookupSurface(Session *s,uint32_t id,contract::Surface &v) {
  constexpr uint32_t bytes=0xc68;
  if(!id || s->surfaceLease.held()){failure(s,45,kBadState);return false;}
  if (!s->surfaces) {
    IOService *root=surfaceRoot();
    const IOReturn rc=root?root->newUserClient(s->client->task,s->client->task,0,nullptr,&s->surfaces):kIOReturnNotFound;
    OSSafeReleaseNULL(root);
    if(s->surfaces)++s->surfaceOpens;
    IOLog("PianoVideoVT V5a: IOSurfaceRoot type0 pid %d status %08x client %u\n",s->client->pid,rc,unsigned(s->surfaces!=nullptr));
    if(rc || !s->surfaces){failure(s,40,rc?int(rc):kBadState);return false;}
  }
  uint8_t *result=static_cast<uint8_t *>(IOMallocZero(bytes));if(!result){failure(s,41,kNoMemory);return false;}
  uint32_t resultBytes=bytes;
  IOReturn rc=surfaceMethod(s,4,id,result,&resultBytes);
  if(rc==kIOReturnNotPermitted && frameLogging())diagOwner(s->surfaces,id);
  if(rc==kIOReturnNotPermitted&&pianoVtBorrow()&&pianoVtBorrowMode()<3&&!s->surfacesBorrowed){
    IOUserClient *owners[8]={};unsigned n=ownerSurfaceClients(s->surfaces,s->client->pid,owners,8);
    {const unsigned room=8-n;IOUserClient *more[8]={};const unsigned m=ownerSurfaceClients(s->surfaces,0,more,8);
     for(unsigned j=0;j<m;++j){bool dup=false;for(unsigned k=0;k<n;++k)if(owners[k]==more[j])dup=true;
       if(!dup&&n<8&&j<room+8){owners[n++]=more[j];}else more[j]->release();}}
    if(frameLogging()){char line[160];snprintf(line,sizeof line,"lookup id %u refused through our client; %u owner-task client(s) (pid %d)",id,n,s->client->pid);
     IOLog("PianoVideoVT B1: %s\n",line);b1Record(line);}
    if(n){closeSurface(s);
      for(unsigned i=0;i<n;++i){
        if(s->surfacesBorrowed){owners[i]->release();continue;}
        s->surfaces=owners[i];s->surfacesBorrowed=true;memset(result,0,bytes);resultBytes=bytes;
        rc=surfaceMethod(s,4,id,result,&resultBytes);
        if(frameLogging()){char line[160];snprintf(line,sizeof line,"lookup id %u through owner-task client %u of %u status %08x",id,i+1,n,rc);
         IOLog("PianoVideoVT B1: %s\n",line);b1Record(line);}
        if(rc){OSSafeReleaseNULL(s->surfaces);s->surfacesBorrowed=false;}
      }
      if(!s->surfaces){rc=kIOReturnNotPermitted;}
    }
    if(rc==kIOReturnNotPermitted){   // the owner task itself (WebContent): a client of our own for it
      int owner=-1;IOUserClient *c=ownerTaskClient(s->client->pid,id,&owner);
      if(c){if(s->surfaces){closeSurface(s);}s->surfaces=c;s->surfacesBorrowed=false;++s->surfaceOpens;memset(result,0,bytes);resultBytes=bytes;
        rc=surfaceMethod(s,4,id,result,&resultBytes);
        if(frameLogging()){char line[160];snprintf(line,sizeof line,"lookup id %u through a client for owner pid %d status %08x",id,owner,rc);IOLog("PianoVideoVT B1: %s\n",line);diagRecord(line);}}
    }
  }
  if(rc==kIOReturnNotPermitted&&pianoVtBorrowMode()==3){
    OSSafeReleaseNULL(s->kernelSurface);contract::Surface k;s->kernelSurface=kernelSurfaceFor(id,k);
    const bool kok=s->kernelSurface&&contract::surface(k,s->config.s.width,s->config.s.height,s->config.pixelFormat());
    if(!kok){OSSafeReleaseNULL(s->kernelSurface);}
    if(kok){v=k;IOFree(result,bytes);if(frameLogging())IOLog("PianoVideoVT B3: lookup id %u through the kernel surface object (no lease)\n",id);return true;}
  }
  // A successful method owns both references, even if layout validation fails.
  if(!rc){s->surfaceLease.acquire(id);++s->surfaceLookups;}
  bool ok=!rc && resultBytes==bytes;
  if(ok)ok=contract::surfaceResult(result,bytes,id,v,s->config.s.width,s->config.s.height,s->config.pixelFormat());
  if (!ok || frameLogging())
    IOLog("PianoVideoVT V5a: surface lookup id %u status %08x result-bytes %u format %08x planes %u valid %u\n",id,rc,resultBytes,v.format,v.planes,unsigned(ok));
  if (!ok || frameLogging())
    IOLog("PianoVideoVT V6p: lookup token %llu request %llu id %u status %08x held %u\n",s->frame.token,s->guest.request,id,rc,unsigned(s->surfaceLease.held()));
  IOFree(result,bytes);if(!ok)failure(s,42,rc?int(rc):kBadData);return ok;
}
#ifndef PIANO_VIDEO_VT_HOST_TEST
struct SurfacePublisher {
  uintptr_t line;
  SurfacePublisher(){uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));line=uintptr_t(4)<<((ctr>>16)&15);}
  void clean(const uint8_t *start,uint64_t length){
    const uintptr_t end=uintptr_t(start)+length;
    for(uintptr_t a=uintptr_t(start)&~(line-1);a<end;a+=line)__asm__ volatile("dc cvac, %0"::"r"(a):"memory");
  }
  void finish(){__asm__ volatile("dsb sy":::"memory");}
};
#endif
bool copyFrameKernel(Session *s,const Frame &f,const contract::Surface &v){
  OSObject *surf=s->kernelSurface;s->kernelSurface=nullptr;if(!surf){failure(s,90,kBadState);return false;}
  const uint8_t *b=reinterpret_cast<const uint8_t *>(surf);
  IOMemoryDescriptor *md=*reinterpret_cast<IOMemoryDescriptor *const *>(b+0x30);const uint64_t off=*reinterpret_cast<const uint64_t *>(b+0x88);
  bool ok=false;
  if(md&&off<=md->getLength()&&v.size<=md->getLength()-off&&!md->prepare()){
    IOMemoryMap *map=md->createMappingInTask(kernel_task,0,kIOMapAnywhere,off,v.size);
    uint8_t *dst=map?reinterpret_cast<uint8_t *>(map->getVirtualAddress()):nullptr;
    SurfacePublisher publisher;
    ok=dst&&map->getLength()>=v.size&&pianovideo::vtsurface::copyAndPublish(f.layout,f.length,f.cpu,v,dst,publisher,f.deviceMemory);
    OSSafeReleaseNULL(map);md->complete();
  }
  if(!ok || frameLogging()){char line[120];snprintf(line,sizeof line,"kernel copy token %llu id %u %s",f.token,v.id,ok?"OK":"FAILED");IOLog("PianoVideoVT B3: %s\n",line);static unsigned n=0;if(n++<4)diagRecord(line);}
  surf->release();
  if(!ok)failure(s,91,kNoMemory);
  return ok;
}
bool copyFrame(Session *s,const Frame &f,const contract::Surface &lookup) {
  if(s->kernelSurface)return copyFrameKernel(s,f,lookup);
  if(s->writeSurfaceID || !f.memory || f.memory->getLength()<f.length || !f.cpu || !contract::layout(f.layout,f.length) || !contract::surface(lookup,f.layout.width,f.layout.height,f.layout.format)){failure(s,60,kBadData);return false;}
  constexpr uint32_t resultSize=0xc68;
  uint8_t *result=static_cast<uint8_t *>(IOMallocZero(resultSize));
  if(!result){failure(s,80,kNoMemory);return false;}
  uint32_t bytes=resultSize;
  const IOReturn locked=surfaceLockMethod(s->surfaces,pianovideo::vtsurface::WriteLock,lookup.id,0,result,bytes);
  if(!locked)s->writeSurfaceID=lookup.id;
  contract::Surface v;
  const bool valid=!locked && bytes==resultSize && contract::surfaceResult(result,bytes,lookup.id,v,f.layout.width,f.layout.height,f.layout.format);
  if (!valid || frameLogging()) {
    uint32_t seed=0;if(bytes==resultSize)memcpy(&seed,result+0x68,sizeof seed);
    IOLog("PianoVideoVT V9i: write-lock token %llu id %u status %08x bytes %u valid %u seed %u\n",f.token,lookup.id,locked,bytes,unsigned(valid),seed);
  }
  IOFree(result,resultSize);
  if(!valid){failure(s,81,locked?int(locked):kBadData);unlockSurfaceWrite(s);return false;}
  IOMemoryDescriptor *mem=IOMemoryDescriptor::withAddressRange(v.base,v.size,kIODirectionInOut,s->client->task);
  const IOReturn prepared=mem?mem->prepare():kIOReturnNoMemory;
  if(prepared){OSSafeReleaseNULL(mem);failure(s,61,int(prepared));unlockSurfaceWrite(s);return false;}
  ++s->maps;
  IOMemoryMap *map=mem->createMappingInTask(kernel_task,0,kIOMapAnywhere);
  uint8_t *dst=map?reinterpret_cast<uint8_t *>(map->getVirtualAddress()):nullptr;
  SurfacePublisher publisher;
  bool ok=dst && map->getLength()>=v.size && pianovideo::vtsurface::copyAndPublish(f.layout,f.length,f.cpu,v,dst,publisher,f.deviceMemory);
  OSSafeReleaseNULL(map);
  const IOReturn completed=mem->complete();mem->release();--s->maps;
  if(completed){failure(s,83,int(completed));ok=false;}
  const bool unlocked=unlockSurfaceWrite(s);ok=ok&&unlocked;
  if(!ok) failure(s,62,kNoMemory);
  else if(frameLogging()){
    const auto &l=f.layout;
    IOLog("PianoVideoVT V9i: published token %llu IOSurface %u format %08x depth %u clean-to-PoC 1 unlocked 1 before-Demt 1\n",f.token,v.id,l.format,l.bitdepth);
    if(l.codec==cc("avc1"))IOLog("PianoVideoVT V8: copy success token %llu active %ux%u bytes %u stride %u scanlines %u uv-offset %u IOSurface %u\n",f.token,l.width,l.height,l.width*l.height*3/2,l.stride,l.scanlines,l.uvOffset,v.id);
    else IOLog("PianoVideoVT V9: copy success token %llu active %ux%u bytes %u stride %u scanlines %u uv-offset %u IOSurface %u format %08x depth %u\n",f.token,l.width,l.height,l.width*l.height*3/2*(l.bitdepth==10?2:1),l.stride,l.scanlines,l.uvOffset,v.id,l.format,l.bitdepth);
  }
  return ok;
}
uint64_t nowUs(){uint64_t t;clock_get_uptime(&t);uint64_t ns;absolutetime_to_nanoseconds(t,&ns);return ns/1000;}
uint64_t nowMs(){return nowUs()/1000;}

// Completed copy-mode pictures only. The sysctl and its lock live for the
// lifetime of the boot registration. No allocation or history scan per frame.
IOLock *timingLock;
// Only readers and session lifetime transitions take this lock for latency.
// A read after -dec still sees the last open, including its final ACKs.
Session *timingSession;
uint32_t lastTimingId;
timing::Histogram lastLatency;
Session::CopyTiming history[256];
unsigned historyCount, historyNext;
void recordCopyTiming(Session::CopyTiming sample) {
  if (!timingLock) return;
  IOLockLock(timingLock);
  history[historyNext] = sample;
  historyNext = (historyNext+1) % 256;
  if (historyCount < 256) ++historyCount;
  IOLockUnlock(timingLock);
}
#include "PianoVideoVTEncoder.h"
bool releaseSurface(Session *s){
  // Keep the lookup alive while an unsuccessful unlock still owns the write.
  if(s->writeSurfaceID)return false;
  struct Methods {
    Session *s;
    int call(uint32_t selector,uint32_t id){
      const IOReturn rc=surfaceMethod(s,selector,id);
      if(!rc){if(selector==pianovideo::vtsurface::Invalidate)++s->surfaceInvalidates;else ++s->surfaceReleases;}
      if (rc || frameLogging())
        IOLog("PianoVideoVT V6p: surface dispose token %llu id %u selector %u status %08x maps %u\n",s->frame.token,id,selector,rc,s->maps);
      if(rc)failure(s,selector==pianovideo::vtsurface::Invalidate?43:44,int(rc));
      return int(rc);
    }
  } methods{s};
  const bool ok=s->surfaceLease.dispose(methods);
  if (!ok || frameLogging())
    IOLog("PianoVideoVT V6p: surface balance lookup %u invalidate %u release %u held %u maps %u\n",
    s->surfaceLookups,s->surfaceInvalidates,s->surfaceReleases,unsigned(s->surfaceLease.held()),s->maps);
  return ok;
}
// There is one native decoder. A failed DMA fence quarantines its lease and
// keeps the matching IOSurface client and its write lock for the rest of boot.
IOUserClient *quarantinedSurfaceClient;
void closeSurface(Session *s){
  OSSafeReleaseNULL(s->kernelSurface);
  if(!s->surfaces)return;
  if(s->surfacesBorrowed){
    // The foreign client stays open. Retry only the obligations still held.
    const bool unlocked=unlockSurfaceWrite(s);
    const bool released=!s->surfaceLease.held()||releaseSurface(s);
    if(!unlocked||!released)s->completionError=kDecodeError;
  }else{
    s->surfaces->clientClose();++s->surfaceCloses;
  }
  OSSafeReleaseNULL(s->surfaces);s->surfacesBorrowed=false;
  s->surfaceLease.closed();s->writeSurfaceID=0;
}
bool request(Session *s,Writer &w,const uint8_t *b,uint64_t id,uint32_t type){
  // Queue transport while holding the cancellation fence. The send callback
  // only appends to the receive queue; selector3/guest ACK runs independently.
  IOLockLock(s->lock);const bool admitted=!s->stopping&&!s->invalidating&&!s->firstError&&s->guest.begin(id,type,nowMs());
  s->replyHasSurface=false;s->replyError=kDecodeError;
  const bool ok=admitted&&send(s->client,w,b);IOLockUnlock(s->lock);
  if(!ok)failure(s,30,kDecodeError);return ok;
}
// Caller holds the session lock; exactly one original reply may be claimed.
bool syncReply(Session *s,pianovideo::stream::Record &f,int error){
  const bool success=!error&&!s->stopping&&!s->invalidating&&!s->firstError;
  const uint64_t id=f.completion.claimReply(success,nowMs());
  if(!id)return false;
  uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dfrm"),FlagReply,s->uuid,id);
  w.s32(cc(",err"),success?0:(error?error:kDecodeError));w.u32(cc(",inf"),0);
  const bool sent=send(s->client,w,b);
  if (!success || !sent || frameLogging())
    IOLog("PianoVideoVT V9: sync reply token %llu request %llu status %d after-Demt-ACK %u sent %u\n",f.token,id,success?0:(error?error:kDecodeError),unsigned(f.completion.acknowledged),unsigned(sent));
  return sent;
}
void emitFrame(Session *s,int error,const uint8_t *uuid=nullptr,bool missingDestination=false){
  IOLockLock(s->lock);
  auto *record=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
  if(s->stopping||s->invalidating||s->firstError||(record&&record->completion.expired(nowMs()))){
    IOLockUnlock(s->lock);return;
  }
  if(s->currentAccepted&&!record){IOLockUnlock(s->lock);failure(s,75,kBadState);return;}
  if(s->emitted.ack.type){
    // The copy/unlock and RAW return are complete. Only immutable wire data
    // waits here. The previous Demt must settle before this one is visible.
    auto &p=s->prepared;p.ready=true;p.error=error;p.hasUuid=uuid!=nullptr;p.missingDestination=missingDestination;
    if(uuid)memcpy(p.uuid,uuid,16);
    s->guest.clear();
    __atomic_fetch_add(&gVt.orderPrevented,1,__ATOMIC_RELAXED);
    IOLockUnlock(s->lock);return;
  }
  if(record&&!record->completion.claimEmit()){IOLockUnlock(s->lock);return;}
  const uint64_t token=s->currentToken;
  uint8_t b[192];const uint64_t id=s->client->takeRequest();Writer w(b,sizeof b);
  w.header(cc("Demt"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(token));w.s32(cc(",err"),error);
  w.u32(cc(",inf"),contract::completionInfo(record?record->flags:1,uuid!=nullptr,error));if(uuid)w.uuid(cc(",uui"),uuid);
  s->currentError=error;s->currentImage=uuid&&!error;
  auto &e=s->emitted;
  auto &guest=s->pipeline?e.ack:s->guest;
  const uint64_t sentUs=nowUs();
  const bool sent=guest.begin(id,cc("Demt"),nowMs())&&send(s->client,w,b);
  s->currentEmitted=sent;
  if(sent&&missingDestination)__atomic_fetch_add(&piano_video_direct_missing_destination,1,__ATOMIC_RELAXED);
  if(record && sent){
    s->timedAckRequest=id;
    s->timedImage=s->currentImage;
    s->timedReadyUs=s->readyUs;
  }
  if(record){
    record->completion.sent(sent);
    if(sent||record->completion.synchronous)record->phase=pianovideo::stream::Phase::Emitted;
  }
  if(s->pipeline){
    s->guest.clear(); // a consumed Dbuf reply, if any
    if(sent){
      e.token=token;e.accepted=s->currentAccepted;e.image=s->currentImage;e.sentUs=sentUs;e.timing=s->copyTiming;
      e.surfaceID=e.image?(s->direct?s->directSurface.id:s->replySurfaceID):0;
      s->current=s->currentAccepted=s->currentEmitted=false;
    }else e.ack.clear(); // enqueue failed: no guest can owe an ACK
  }else{
    s->emitUs=sentUs;s->replyHasSurface=false;s->replyError=kDecodeError;
  }
  IOLockUnlock(s->lock);
  if(!sent)failure(s,30,kDecodeError);
  if (error || !sent || frameLogging())
    IOLog("PianoVideoVT V6: Demt session %u token %llu status %d image %u completed-once 1\n",s->native,token,error,unsigned(uuid!=nullptr));
}
// Worker only. Ingress records the matching ACK under the same session lock.
// Credit retires at the ACK, including when the next destination is ready.
bool advanceEmission(Session *s){
  IOLockLock(s->lock);
  auto &e=s->emitted;
  if(!e.ack.type){IOLockUnlock(s->lock);return true;}
  if(e.ack.expired(nowMs())){IOLockUnlock(s->lock);failure(s,30,kDecodeError);return false;}
  if(!e.ack.replied){IOLockUnlock(s->lock);return true;}
  auto *f=e.accepted?s->frames.find(e.token):nullptr;
  const int error=e.replyError;
  const bool valid=!error&&(!e.accepted||(f&&f->completion.ack()&&s->frames.retire(e.token)));
  if(!valid || frameLogging()) IOLog("PianoVideoVT V6: Demt ACK token %llu wait-ms %llu\n",e.token,e.waitUs/1000);
  if(valid&&e.accepted&&e.image){
    if(!s->direct){e.timing.ack=e.waitUs;recordCopyTiming(e.timing);}
    delivered(s);
  }
  if(!valid)s->completionError=kDecodeError;
  e={};
  const auto prepared=s->prepared;
  s->prepared={};
  IOLockUnlock(s->lock);
  if(!valid){failure(s,error?31:78,error?error:kDecodeError);return false;}
  if(prepared.ready)emitFrame(s,prepared.error,prepared.hasUuid?prepared.uuid:nullptr,prepared.missingDestination);
  return true;
}
// Firmware is configured for decode-order output. Refuse an unattributable or
// overtaking FBD before publishing any surface; the epilogue settles the window.
bool nextPicture(Session *s,const pianovideo::stream::Record *record){
  using pianovideo::stream::Phase;
  if(!record||record->phase!=Phase::Submitted)return false;
  if(s->pipeline)for(const auto &f:s->frames.frames){
    if(f.phase!=Phase::Free&&f.phase!=Phase::Emitted&&f.serial<record->serial){
      __atomic_fetch_add(&gVt.orderPrevented,1,__ATOMIC_RELAXED);return false;
    }
  }
  return true;
}
void settleCurrent(Session *s){
  IOLockLock(s->lock);
  if(s->currentAccepted && !s->frames.retire(s->currentToken) && !s->stopping){
    IOLockUnlock(s->lock);failure(s,73,kBadState);return;
  }
  s->guest.clear();s->current=false;s->currentAccepted=false;s->currentEmitted=false;
  IOLockUnlock(s->lock);
}
// Caller holds the session lock. A deferred async AU becomes DMA-eligible
// after its reply is in the receive queue. Never wait inside selector3:
// its caller holds the guest send mutex needed by Dbuf/Demt acknowledgement.
bool answerAdmission(Session *s,pianovideo::stream::Record &f,uint64_t id,bool deferred=false){
  // Cancellation may have happened between the worker's loop check and this
  // lock acquisition. Test it atomically with success enqueue/publication.
  if(s->stopping||s->invalidating||s->firstError||f.phase!=pianovideo::stream::Phase::Admitting)return false;
  // With the legacy synchronous path the original reply still follows Demt.
  // Only its transition to a hardware-eligible phase needs to be deferred.
  const bool synchronous=f.completion.synchronous;
  uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dfrm"),FlagReply,s->uuid,id);
  w.s32(cc(",err"),0);w.u32(cc(",inf"),1);
  const bool sent=synchronous||send(s->client,w,b);
  if(sent){
    if(synchronous)f.phase=pianovideo::stream::Phase::SyncQueued;
    else s->frames.publish(f.token);
    if(s->config.hevcHighLevel){
      const auto &in=s->inputs[unsigned(&f-s->frames.frames)];
      s->hevcPacer.admitted(nowUs(),s->config.s.codedWidth,s->config.s.codedHeight,in.size);
    }
    if(s->pipeline){
      const unsigned live=s->frames.published();
      // One native decoder owns the core. Readers only sample these counters.
      if(live>__atomic_load_n(&gVt.inFlightMax,__ATOMIC_RELAXED))
        __atomic_store_n(&gVt.inFlightMax,live,__ATOMIC_RELAXED);
      if(!deferred)__atomic_fetch_add(&gVt.repliesAtAccept,1,__ATOMIC_RELAXED);
    }
  }
  else {
    // Only an immediate selector return can transfer completion ownership to
    // Apple's transport-error path. A deferred request still needs its reply.
    if(!deferred)f.phase=pianovideo::stream::Phase::Emitted;
    s->stopping=true;
  }
  if (!synchronous && (!sent || frameLogging()))
    IOLog("PianoVideoVT V7e: admission reply token %llu request %llu sent %u published %u live %u pending %u\n",
    f.token,id,unsigned(sent),unsigned(sent&&!s->stopping),s->frames.published(),s->frames.pending);
  return sent;
}
// Called with the session lock held; selector3 must have returned before a
// guest can send this ACK. In 27.3 the dinv reply bypasses the queued Demt
// handler and clears its VTDecoderSession target. Queue order alone is unsafe.
bool waitForTerminalAck(Session *s){
  // PV's default dinv reply timeout is 11/10 s. Leave the same 200 ms
  // margin as admission replies; a timed-out PV target can ACK without emit.
  const auto expired=[&]{const uint64_t now=nowMs();return s->guest.expired(now)||(s->invalidateRequest&&now>=s->invalidateDeadline);};
  while(!s->abandoning&&s->guest.type==cc("Demt")&&!s->guest.replied&&!expired()){
    IOLockUnlock(s->lock);IOSleep(1);IOLockLock(s->lock);
  }
  const bool ok=!s->abandoning&&s->guest.type==cc("Demt")&&s->guest.replied&&!s->replyError&&!expired();
  s->guest.clear();
  if(!ok&&!s->abandoning)s->completionError=kDecodeError;
  return ok;
}
// Cancellation has its own error-only send path. It never carries a surface
// UUID, never retries a delivered Demt, and never reopens the success fence.
bool emitTerminalError(Session *s,uint64_t token,pianovideo::stream::Record *record=nullptr){
  if(s->abandoning)return false;
  uint8_t b[160];const uint64_t id=s->client->takeRequest();Writer w(b,sizeof b);
  w.header(cc("Demt"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(token));
  w.s32(cc(",err"),kDecodeError);w.u32(cc(",inf"),3);
  s->replyError=kDecodeError;s->replyHasSurface=false;
  const bool sent=s->guest.begin(id,cc("Demt"),nowMs())&&send(s->client,w,b);
  if(record){record->completion.sent(sent);if(sent)record->phase=pianovideo::stream::Phase::Emitted;}
  IOLog("PianoVideoVT V6: terminal Demt token %llu status %d image 0 sent %u\n",token,kDecodeError,unsigned(sent));
  if(!sent){s->guest.clear();s->completionError=kDecodeError;return false;}
  const bool ack=waitForTerminalAck(s);
  if(record&&ack)record->completion.ack();
  return ack;
}
// Direct output: the destination's own memory from plane 0 on, when its layout is the VPU's. nullptr = copy at FBD.
// A client surface is write-locked here (its seed changes for consumers, as for the copy) and unlocked when the picture is in.
IOMemoryDescriptor *directMemory(Session *s){
  const contract::Surface &v=s->directSurface;
  // Borrow-3 has a descriptor but no user-client lease through which to lock it.
  if(!s->surfaces||!s->surfaceLease.held()||(s->writeSurfaceID&&s->writeSurfaceID!=v.id)){
    __atomic_fetch_add(&piano_video_direct_lock_refusals,1,__ATOMIC_RELAXED);
    return nullptr;
  }
  const uint64_t offset[2]={v.plane[0].offset,v.plane[1].offset},stride[2]={v.plane[0].stride,v.plane[1].stride};
  uint64_t planeOffset=0,bytes=0;
  if(piano_video_native_direct_plan(s->native,v.size,offset,stride,&planeOffset,&bytes))return nullptr;
  if(!s->writeSurfaceID){   // a destination kept from a picture the firmware did not show is still locked by us
    constexpr uint32_t resultSize=0xc68;
    uint8_t *result=static_cast<uint8_t *>(IOMallocZero(resultSize));
    if(!result){
      __atomic_fetch_add(&piano_video_direct_lock_refusals,1,__ATOMIC_RELAXED);
      return nullptr;
    }
    uint32_t n=resultSize;
    const IOReturn locked=surfaceLockMethod(s->surfaces,pianovideo::vtsurface::WriteLock,v.id,0,result,n);
    if(!locked)s->writeSurfaceID=v.id;
    contract::Surface now;
    const bool same=!locked&&n==resultSize&&contract::surfaceResult(result,n,v.id,now,s->config.s.width,s->config.s.height,s->config.pixelFormat())&&
      now.base==v.base&&now.size==v.size&&now.plane[0].offset==v.plane[0].offset&&now.plane[1].offset==v.plane[1].offset&&
      now.plane[0].stride==v.plane[0].stride&&now.plane[1].stride==v.plane[1].stride;
    IOFree(result,resultSize);
    if(!same){
      __atomic_fetch_add(&piano_video_direct_lock_refusals,1,__ATOMIC_RELAXED);
      if(s->writeSurfaceID)unlockSurfaceWrite(s);
      return nullptr;
    }
  }
  return IOMemoryDescriptor::withAddressRange(v.base+planeOffset,bytes,kIODirectionInOut,s->client->task);
}
// Dbuf (destination) -> submit -> arm one RAW slot -> FBD. The previous picture may still await its Demt ACK. The guest keeps the
// picture in its pending table from DecodeFrame on, so it can allocate the destination before the hardware decodes.
// <0 ends the worker; 0 = idle; 1 = a picture is in flight.
int directStep(Session *s){
  using Stage=Session::Direct;
  IOLockLock(s->lock);
  if(s->stopping){IOLockUnlock(s->lock);return -1;}
  const uint32_t stage=s->guest.type;const bool replied=s->guest.replied;
  const int replyError=s->replyError;const bool hasSurface=s->replyHasSurface;
  const uint32_t surfaceID=s->replySurfaceID;uint8_t uuid[16];memcpy(uuid,s->replyUuid,16);
  const bool timedOut=s->guest.expired(nowMs());
  IOLockUnlock(s->lock);
  if(timedOut){failure(s,30,kDecodeError);return -1;}
  if(stage&&replied){
    if(stage==cc("Dbuf")){
      if(hasSurface&&s->emitted.surfaceID==surfaceID)return 1; // guest reused the unacknowledged destination
      if(s->directStage!=Stage::Surface){failure(s,86,kBadState);return -1;}
      IOLockLock(s->lock);s->guest.clear();const bool cancelled=s->stopping;IOLockUnlock(s->lock);
      if(cancelled)return -1;
      contract::Surface v;
      if(replyError||!hasSurface){
        // The guest could not allocate: the picture still decodes (it may be a reference) and completes with an error.
        s->directError=kDecodeError;
      }else if(!lookupSurface(s,surfaceID,v))return -1;
      else{s->directSurface=v;memcpy(s->directUuid,uuid,16);s->directHeld=true;}
      s->directStage=Stage::Submit;
    }else{
      if(replyError || frameLogging()) IOLog("PianoVideoVT V6: Demt ACK token %llu wait-ms %llu\n",s->currentToken,s->ackWaitUs/1000);
      if(replyError){failure(s,31,replyError);return -1;}
      if(s->currentAccepted&&s->currentImage)delivered(s);
      IOLockLock(s->lock);auto *completed=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
      bool syncFailed=false;
      if(completed&&!s->abandoning){
        if(!completed->completion.ack())syncFailed=true;
        else if(completed->completion.synchronous&&!syncReply(s,*completed,s->currentError))syncFailed=true;
      }
      IOLockUnlock(s->lock);
      if(syncFailed){failure(s,78,kDecodeError);return -1;}
      settleCurrent(s);
    }
  }
  if(s->directStage==Stage::Decode&&(s->frame.memory||s->frame.noOutput)){
    IOLockLock(s->lock);auto *f=s->frames.find(s->frame.token);
    const bool valid=nextPicture(s,f)&&s->frame.token==s->currentToken;
    const uint32_t flags=valid?f->flags:0;if(valid)f->phase=pianovideo::stream::Phase::Delivering;IOLockUnlock(s->lock);
    if(!valid){failure(s,75,kBadData);return -1;}
    const bool image=s->frame.memory&&s->directHeld&&!(flags&2)&&!s->frame.noOutput;
    bool ok=true;
    if(image){
      const bool trace=frameLogging();
      const uint64_t start=trace?nowMs():0;
      if(s->frame.direct){ok=unlockSurfaceWrite(s);++s->directPictures;}
      else{
        // The layout or the memory was refused: the checked copy into the destination already fetched.
        ok=unlockSurfaceWrite(s)&&copyFrame(s,s->frame,s->directSurface);++s->directCopies;
      }
      const bool disposed=releaseSurface(s);ok=ok&&disposed;
      if(ok){
        s->readyUs=nowUs();
        s->latency.add(s->frame.direct?timing::FbdDirect:timing::FbdCopy,s->frame.fbdUs,s->readyUs);
      }
      s->directHeld=false;
      if(s->frame.direct){
        const auto &l=s->frame.layout;
        if (trace)
          IOLog("PianoVideoVT direct: in place token %llu IOSurface %u format %08x depth %u active %ux%u unlock-ms %llu before-Demt 1\n",
          s->frame.token,s->directSurface.id,l.format,l.bitdepth,l.width,l.height,nowMs()-start);
      }else if(trace) IOLog("PianoVideoVT direct: copied token %llu IOSurface %u copy-ms %llu\n",s->frame.token,s->directSurface.id,nowMs()-start);
    }else{
      // A NOSHOW FBD returns the RAW slot. A corrupt completion without FBD
      // keeps its lock until a RAW return or native close.
      if(s->frame.memory&&!unlockSurfaceWrite(s))return -1;
      ++s->directEmpty;
      if(!s->frame.memory || frameLogging()) IOLog("PianoVideoVT V9: no-output token %llu do-not-output %u firmware-NOSHOW %u corrupt-drop %u codec %08x destination-kept %u\n",s->currentToken,
        unsigned((flags&2)!=0),unsigned(s->frame.noOutput),unsigned(!s->frame.memory),s->config.format(),unsigned(s->directHeld));
    }
    if(s->frame.memory){
      const int released=piano_video_native_frame_release(s->native,&s->frame);
      if(released){failure(s,74,released);return -1;}
    }else s->frame={};   // an attributed corrupt drop: no loan to return, nothing retained
    IOLockLock(s->lock);const bool cancelled=s->stopping;IOLockUnlock(s->lock);
    if(cancelled)return -1;
    s->directStage=Stage::Idle;
    if(image)emitFrame(s,ok?0:kDecodeError,s->directUuid);
    else emitFrame(s,s->directError,nullptr,s->directError!=0);
    return 1;
  }
  if(s->directStage==Stage::Submit){
    auto &in=s->inputs[s->directInput];auto &record=s->frames.frames[s->directInput];
    const int rc=piano_video_native_submit(s->native,in.bytes,in.size,record.token,&s->config,{&s->latency,in.acceptedUs});
    if(rc<0){failure(s,70,rc);return -1;}
    if(rc)return 1;   // input back-pressure: nothing changed, try again
    IOFree(in.bytes,contract::auCapBytes());in={};
    IOLockLock(s->lock);if(!s->stopping)record.phase=pianovideo::stream::Phase::Submitted;const uint32_t flags=record.flags;IOLockUnlock(s->lock);
    IOMemoryDescriptor *memory=s->directHeld&&!(flags&2)?directMemory(s):nullptr;
    const int armed=piano_video_native_output_arm(s->native,record.token,memory,s->directSurface.id);
    OSSafeReleaseNULL(memory);
    if(armed<0){failure(s,87,armed);return -1;}
    // Arena slot: nothing is written through the lock taken for the in-place case; the copy takes its own.
    if(armed&&s->writeSurfaceID&&!unlockSurfaceWrite(s))return -1;
    s->directStage=Stage::Decode;
    return 1;
  }
  if(s->current||s->directStage!=Stage::Idle)return 1;
  contract::RejectedFrame rejected;
  IOLockLock(s->lock);const bool reject=s->rejected.pop(rejected);IOLockUnlock(s->lock);
  if(reject){s->current=true;s->currentToken=uint64_t(rejected.token);s->currentAccepted=false;emitFrame(s,rejected.error);return 1;}
  IOLockLock(s->lock);
  auto *queued=s->stopping?nullptr:s->frames.nextQueued();const int chosen=queued?int(queued-s->frames.frames):-1;
  const uint32_t flags=queued?queued->flags:0;const uint64_t token=queued?queued->token:0;
  IOLockUnlock(s->lock);
  if(chosen<0)return 0;
  s->current=true;s->currentAccepted=true;s->currentToken=token;s->directInput=chosen;s->directError=0;
  if((flags&2)||s->directHeld){s->directStage=Stage::Submit;return 1;}
  uint8_t b[128];const uint64_t id=s->client->takeRequest();Writer w(b,sizeof b);
  w.header(cc("Dbuf"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(token));
  s->directStage=Stage::Surface;
  request(s,w,b,id,cc("Dbuf"));
  return 1;
}
void worker(void *arg,wait_result_t){
  Session *s=static_cast<Session *>(arg);thread_set_thread_name(current_thread(),"piano-video-v6");
  for(;;){
    IOLockLock(s->lock);
    const bool drained=s->admissionDecline && !s->frames.pending && !s->guest.type && !s->emitted.ack.type &&
                       !s->rejected.count && !s->current && !s->finishWanted;
    if (drained) s->stopping=true;
    const bool stopping=s->stopping||s->firstError;
    IOLockUnlock(s->lock);if(stopping)break;
    const uint32_t irqSeen=piano_video_native_arm();   // the IRIS A2H wake word, armed before this pump
    IOLockLock(s->lock);
    auto *admission=s->frames.nextAdmission();
    bool expired=false;
    const uint64_t nowUsAtAdmission=nowUs(), now=nowUsAtAdmission/1000;
    uint64_t paceUntilUs=0;
    for(unsigned i=0;i<pianovideo::stream::Credits;++i){
      const auto &f=s->frames.frames[i];
      if(f.phase!=pianovideo::stream::Phase::Free&&
         (f.completion.expired(now)||(s->inputs[i].deadline&&now>=s->inputs[i].deadline)))expired=true;
    }
    if(admission&&!s->stopping&&!s->invalidating&&!s->firstError){
      auto &in=s->inputs[unsigned(admission-s->frames.frames)];
      const bool synchronous=admission->completion.synchronous;
      if(!expired&&(synchronous||(in.deadline&&s->frames.replyReady()))){
        if(nowUsAtAdmission<s->hevcPacer.readyUs)paceUntilUs=s->hevcPacer.readyUs;
        else if(answerAdmission(s,*admission,in.reply,true))in.reply=in.deadline=0;
      }
    }
    const bool admissionStopped=s->stopping||s->invalidating||s->firstError;
    IOLockUnlock(s->lock);
    // QT's asynchronous PV request has a 1.1 s reply deadline. A held reply
    // must fail explicitly while there is still time to wake that caller.
    if(expired){failure(s,77,kDecodeError);break;}
    if(admissionStopped)break;
    // StartSession already prepared input. Observe idle HFI errors too, before
    // the first AU and while waiting for a guest surface or Demt ACK.
    const uint64_t priorEmit=s->emitted.ack.request;
    {const int rc=piano_video_native_poll(s->native,s->prepared.ready?nullptr:&s->frame);if(rc<0){failure(s,70,rc);break;}}
    // Observe any pending firmware fault before an ACK releases the next Demt.
    if(s->pipeline&&!advanceEmission(s))break;
    int chosen=-1;
    bool runnable=false;
    if(s->direct){
      const auto before=s->directStage;
      const int step=directStep(s);
      if(step<0)break;
      chosen=step?0:-1;
      runnable=before!=s->directStage&&s->directStage==Session::Direct::Submit;
    }else{
    IOLockLock(s->lock);
    if(s->stopping){IOLockUnlock(s->lock);break;}
    const uint32_t stage=s->guest.type;const bool replied=s->guest.replied;
    const int replyError=s->replyError;const bool hasSurface=s->replyHasSurface;
    const uint32_t surfaceID=s->replySurfaceID;uint8_t uuid[16];memcpy(uuid,s->replyUuid,16);
    const bool timedOut=s->guest.expired(nowMs());
    IOLockUnlock(s->lock);
    if(timedOut){failure(s,30,kDecodeError);break;}
    const bool sameSurface=stage==cc("Dbuf")&&hasSurface&&s->emitted.surfaceID==surfaceID;
    if(stage&&replied&&!sameSurface){
      if(stage==cc("Dbuf")){
        const uint64_t lookupStart=nowUs();
        contract::Surface v;bool ok=!replyError&&hasSurface&&lookupSurface(s,surfaceID,v);
        const uint64_t lookupEnd=nowUs();
        IOLockLock(s->lock);const bool cancelled=s->stopping;IOLockUnlock(s->lock);
        ok=ok&&!cancelled&&copyFrame(s,s->frame,v);
        const uint64_t copyEnd=nowUs();
        // Unmap first, then drop this lookup's references. Keep the session's
        // client alive: stop() revokes creator authorization for the whole task.
        const bool disposed=releaseSurface(s);ok=ok&&disposed;
        s->readyUs=nowUs();
        if(ok) s->latency.add(timing::FbdCopy,s->frame.fbdUs,s->readyUs);
        s->copyTiming = {lookupEnd-lookupStart,copyEnd-lookupEnd,s->readyUs-copyEnd,0};
        if(!ok || frameLogging()) IOLog("PianoVideoVT V6: copy timing token %llu lookup-ms %llu map-copy-unmap-ms %llu close-ms %llu surface-open %u surface-close %u maps %u\n",s->frame.token,
          s->copyTiming.lookup/1000,s->copyTiming.copy/1000,s->copyTiming.close/1000,s->surfaceOpens,s->surfaceCloses,s->maps);
        const int released=piano_video_native_frame_release(s->native,&s->frame);
        if(released){failure(s,74,released);break;}
        if(cancelled)break;
        emitFrame(s,ok?0:kDecodeError,hasSurface?uuid:nullptr,!hasSurface);
      }else{
        if(replyError || frameLogging()) IOLog("PianoVideoVT V6: Demt ACK token %llu wait-ms %llu\n",s->currentToken,s->ackWaitUs/1000);
        if(replyError){failure(s,31,replyError);break;}
        if(s->currentAccepted&&s->currentImage){
          s->copyTiming.ack=s->ackWaitUs;
          recordCopyTiming(s->copyTiming);
          delivered(s);
        }
        IOLockLock(s->lock);auto *completed=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
        bool syncFailed=false;
        if(completed&&!s->abandoning){
          if(!completed->completion.ack())syncFailed=true;
          else if(completed->completion.synchronous&&!syncReply(s,*completed,s->currentError))syncFailed=true;
        }
        IOLockUnlock(s->lock);
        if(syncFailed){failure(s,78,kDecodeError);break;}
        settleCurrent(s);
      }
    }
    if(!s->current){
      contract::RejectedFrame rejected;
      IOLockLock(s->lock);const bool reject=s->rejected.pop(rejected);IOLockUnlock(s->lock);
      if(reject){s->current=true;s->currentToken=uint64_t(rejected.token);s->currentAccepted=false;emitFrame(s,rejected.error);}
      else if(s->frame.memory||s->frame.noOutput){
        IOLockLock(s->lock);auto *f=s->frames.find(s->frame.token);
        const bool valid=nextPicture(s,f);
        const uint32_t flags=valid?f->flags:0;if(valid)f->phase=pianovideo::stream::Phase::Delivering;IOLockUnlock(s->lock);
        if(!valid){failure(s,75,kBadData);break;}
        s->current=true;s->currentAccepted=true;s->currentToken=s->frame.token;
        if((flags&2)||s->frame.noOutput){
          if(!s->frame.memory || frameLogging()) IOLog("PianoVideoVT V9: no-output token %llu do-not-output %u firmware-NOSHOW %u corrupt-drop %u codec %08x\n",s->currentToken,unsigned((flags&2)!=0),unsigned(s->frame.noOutput),unsigned(!s->frame.memory),s->config.format());
          if(s->frame.memory){
            const int released=piano_video_native_frame_release(s->native,&s->frame);
            if(released){failure(s,74,released);break;}
          }else s->frame={};   // an attributed corrupt drop: no loan to return, nothing retained
          emitFrame(s,0);
        }else{
          uint8_t b[128];const uint64_t id=s->client->takeRequest();Writer w(b,sizeof b);
          w.header(cc("Dbuf"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(s->currentToken));request(s,w,b,id,cc("Dbuf"));
        }
      }
    }
    // Submit the oldest accepted AU. EBD releases DMA input, never frame credit.
    IOLockLock(s->lock);
    auto *queued=s->stopping?nullptr:s->frames.nextQueued();chosen=queued?int(queued-s->frames.frames):-1;
    IOLockUnlock(s->lock);
    if(chosen>=0){
      auto &in=s->inputs[chosen];auto &record=s->frames.frames[chosen];
      const int rc=piano_video_native_submit(s->native,in.bytes,in.size,record.token,&s->config,{&s->latency,in.acceptedUs});
      if(rc<0){failure(s,70,rc);break;}
      if(!rc){
        IOFree(in.bytes,contract::auCapBytes());in={};
        IOLockLock(s->lock);if(!s->stopping)record.phase=pianovideo::stream::Phase::Submitted;
        runnable=s->pipeline&&s->frames.nextQueued();IOLockUnlock(s->lock);
      }
    }
    }
    IOLockLock(s->lock);
    const bool finish=s->finishWanted, rejectedPending=s->rejected.count!=0;
    bool awaitingHfi=false;
    if (!s->current || s->directStage==Session::Direct::Decode) {
      for (const auto &frame : s->frames.frames)
        if (frame.phase==pianovideo::stream::Phase::Submitted) { awaitingHfi=true; break; }
    }
    IOLockUnlock(s->lock);
    if(finish&&chosen<0&&!s->current&&!s->emitted.ack.type&&!s->frame.memory&&!rejectedPending){
      // This endpoint requires decode-order output and one complete picture per
      // AU. Keep pumping those pictures and their guest ACKs; Finish is a join,
      // not EOS. Even preroll calls it with its ready first picture in flight.
      // A stuck native picture still reaches the existing progress timeout.
      IOLockLock(s->lock);const bool done=s->frames.pending==0;
      Header h;h.type=cc("dfin");h.request=s->finishRequest;memcpy(h.uuid,s->uuid,16);
      const bool answered=done&&!s->stopping&&!s->invalidating&&!s->firstError;
      if(answered){s->finishWanted=false;status(s->client,h,0);}
      IOLockUnlock(s->lock);
      if(answered && frameLogging()) IOLog("PianoVideoVT V7e: finish barrier session %u pending0 guest0 preserve-reference 1 hardware-drain 0\n",s->native);
    }
    // K11 #32: the IRIS A2H kick or a wire kick ends this early; live, the bound is one frame-handoff watch (10 ms,
    // the loop's own expiry checks run at that cadence); not live, exactly the old one-millisecond poll.
    // A handoff or another queued AU is local work. The wire/IRQ wake for
    // this iteration may already have been consumed before the worker armed.
    if(s->pipeline&&(runnable||s->emitted.ack.request!=priorEmit))continue;
    uint32_t waitMs=10;
    // Wake at the pacing deadline when idle. Pending firmware work keeps its
    // full IRQ watchdog interval, and all guest replies can still wake us.
    if(paceUntilUs&&!awaitingHfi){
      const uint64_t now=nowUs();
      if(now>=paceUntilUs)continue;
      const uint64_t delayMs=(paceUntilUs-now+999)/1000;
      if(delayMs<waitMs)waitMs=uint32_t(delayMs);
    }
    piano_video_native_wait(irqSeen,waitMs,awaitingHfi);
  }
  // Fence successes, then release all native/surface ownership before sending
  // null-image terminal dispositions. Keep an already delivered Demt's ACK;
  // replacing that message would complete the same Apple frame twice.
  IOLockLock(s->lock);s->stopping=true;
  uint64_t terminalAckToken=s->currentToken;
  bool terminalAckAccepted=s->currentAccepted;
  if(s->emitted.ack.type){
    // Discard any Dbuf in progress. Transfer the older Demt (including a
    // racing reply and its original deadline) to the terminal ACK waiter.
    terminalAckToken=s->emitted.token;terminalAckAccepted=s->emitted.accepted;
    s->guest=s->emitted.ack;s->replyError=s->emitted.replyError;s->emitted={};
  }else if(s->guest.type!=cc("Demt"))s->guest.clear();
  const bool finish=s->finishWanted;const uint64_t finishID=s->finishRequest;s->finishWanted=false;
  IOLockUnlock(s->lock);
  piano_video_native_cancel(s->native);
  if(s->frame.memory)piano_video_native_frame_release(s->native,&s->frame);
  // On either worker path, the current RAW may still be in firmware.
  const bool lockedDirect=s->direct&&s->writeSurfaceID;
  const bool closeBeforeUnlock=lockedDirect||(s->pipeline&&s->directHeld);
  bool dmaStopped=false;
  if(closeBeforeUnlock)s->closeError=piano_video_native_close(s->native,&dmaStopped);
  if(lockedDirect&&!dmaStopped){
    IOLog("PianoVideoVT direct: keeping IOSurface %u write-locked after unconfirmed CLOSE (%d)\n",
          s->writeSurfaceID,s->closeError);
    quarantinedSurfaceClient=s->surfaces;
    s->surfaces=nullptr; // transfer the retained client; no unlock or lookup disposal
  }else if(s->directHeld){
    if(s->writeSurfaceID)unlockSurfaceWrite(s);
    OSSafeReleaseNULL(s->kernelSurface);
    if(s->surfaces&&s->surfaceLease.held())releaseSurface(s);
    s->directHeld=false;
  }
  closeSurface(s);
  IOLog("PianoVideoVT V6p: surface final lookup %u invalidate %u release %u held %u maps %u open %u close %u\n",
    s->surfaceLookups,s->surfaceInvalidates,s->surfaceReleases,unsigned(s->surfaceLease.held()),s->maps,s->surfaceOpens,s->surfaceCloses);
  for(auto &in:s->inputs)if(in.bytes){IOFree(in.bytes,contract::auCapBytes());in.bytes=nullptr;in.size=0;}   // boot-latched, so this matches the allocation
  if(!closeBeforeUnlock)s->closeError=piano_video_native_close(s->native);
  IOLockLock(s->lock);
  if(s->guest.type==cc("Demt")){
    const bool ack=waitForTerminalAck(s);
    auto *f=terminalAckAccepted?s->frames.find(terminalAckToken):nullptr;
    if(f&&ack&&!f->completion.acknowledged)f->completion.ack();
  }
  if(s->current&&!s->currentAccepted&&!s->currentEmitted)emitTerminalError(s,s->currentToken);
  // A synchronous original always has one reply owner, including cancel,
  // native timeout, failed Dbuf/Demt send and failed guest ACK. Never emit a
  // second frame after a Demt attempt or authorize a late successful reply.
  for(auto &f:s->frames.frames)if(!s->abandoning&&f.phase!=pianovideo::stream::Phase::Free&&f.completion.synchronous){
    syncReply(s,f,kDecodeError);f.phase=pianovideo::stream::Phase::Emitted;
  }
  // A held dfrm never became eligible. Its nonzero reply lets the Apple PV
  // decoder complete that token itself; do not also send a Demt for it.
  for(unsigned i=0;i<pianovideo::stream::Credits;++i)if(s->inputs[i].deadline){
    Header h;h.type=cc("dfrm");h.request=s->inputs[i].reply;memcpy(h.uuid,s->uuid,16);
    s->inputs[i].reply=s->inputs[i].deadline=0;s->frames.frames[i].phase=pianovideo::stream::Phase::Emitted;
    if(!s->abandoning)status(s->client,h,kDecodeError);
  }
  contract::RejectedFrame rejection;
  while(s->rejected.pop(rejection))emitTerminalError(s,uint64_t(rejection.token));
  // Slot reuse can wrap the array mid-window. Terminal callbacks follow
  // acceptance order too, and each enqueue gets at most one terminal attempt.
  while(!s->abandoning){
    pianovideo::stream::Record *next=nullptr;
    for(auto &f:s->frames.frames)
      if(f.phase!=pianovideo::stream::Phase::Free&&f.phase!=pianovideo::stream::Phase::Emitted&&
         f.completion.needsErrorEmit()&&(!next||f.serial<next->serial))next=&f;
    if(!next)break;
    emitTerminalError(s,next->token,next);
    next->phase=pianovideo::stream::Phase::Emitted;
  }
  s->frames.cancel();s->guest.cancel();
  if(finish&&!s->abandoning){Header h;h.type=cc("dfin");h.request=finishID;memcpy(h.uuid,s->uuid,16);status(s->client,h,kDecodeError);}
  IOLog("PianoVideoVT V6: worker close session %u status %d pending0 cancelled %u surface-open %u surface-close %u maps %u high-water %u worker-joined-next 1\n",
        s->native,s->closeError,s->frames.cancelled,s->surfaceOpens,s->surfaceCloses,s->maps,s->frames.highWater);
  if(s->direct)IOLog("PianoVideoVT direct: session %u in-place %u copied %u no-output %u\n",s->native,s->directPictures,s->directCopies,s->directEmpty);
  ++gVt.closed;
  s->native=0;
  if(s->invalidateRequest){
    if(!s->abandoning){
      Header h;h.type=cc("dinv");h.request=s->invalidateRequest;memcpy(h.uuid,s->uuid,16);
      status(s->client,h,(s->closeError||s->completionError)?kDecodeError:0);
    }
    s->invalidateRequest=0;
  }
  s->workerRunning=false;IOLockWakeup(s->lock,&s->workerRunning,false);IOLockUnlock(s->lock);
  thread_terminate(current_thread());
}
// The session lock protects this fence from worker-side request and reply enqueue.
void fenceAbandoned(Session *s){s->invalidating=true;s->stopping=true;s->abandoning=true;}
void closeIdle(Session *s){
  if(s->native){s->closeError=piano_video_native_close(s->native);s->native=0;}
  closeSurface(s);
  IOLog("PianoVideoVT V5a: invalidate safe worker-joined 1 surfaces-released 1 close-status %d\n",s->closeError);
}
void teardown(Session *s) {
  IOLockLock(s->lock);fenceAbandoned(s);
  while(s->workerRunning)IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
  IOLockUnlock(s->lock);
  closeIdle(s);
}
void destroy(Session *s){
  if(!s)return;
  teardown(s);
  if(timingLock){
    IOLockLock(timingLock);
    if(timingSession==s){s->latency.snapshot(lastLatency);timingSession=nullptr;}
    IOLockUnlock(timingLock);
  }
  IOLockFree(s->lock);delete s;
}
// The transport serializes selectors and client close. Keep a retired decoder
// attached until its worker releases the IOSurface and exclusive native lease.
// Row 66 v3: over both live slots. A slot whose worker joined after its fence is destroyed; the other slot is untouched.
void reapAbandonedDecoder(Client *c){
  Session *const live[Client::Live]={c->session,c->second};
  for(Session *s:live){
    if(!s)continue;
    IOLockLock(s->lock);const bool done=s->abandoning&&!s->workerRunning;IOLockUnlock(s->lock);
    if(done){detachLive(c,s);destroy(s);}
  }
}
// Fences the named live decoder (its -dec, its UUID removal, a failed start); never the client's other one.
void abandonDecoder(Client *c,Session *s){
  if(!s)return;
  IOLockLock(s->lock);fenceAbandoned(s);IOLockUnlock(s->lock);
  reapAbandonedDecoder(c);
}
Session *parkedSession(Client *c,const uint8_t *uuid,unsigned *slot=nullptr){
  for(unsigned i=0;i<Client::Parked;++i)if(c->parked[i]&&!memcmp(c->parked[i]->uuid,uuid,16)){if(slot)*slot=i;return c->parked[i];}
  return nullptr;
}
// IRIS-2SESSION (b): the drain-aware retire. QUIET needs the decoder idle for longer than the largest ordinary
// synchronous feed gap (24 fps = 41.7 ms) with jitter headroom, but far less than park-ms (500); the budget covers
// the floor plus one 4K30 frame drain. The poll sleeps with the session lock released so the worker can drain.
constexpr uint32_t kQuietIdleFloorMs=100;
constexpr unsigned kQuietPollMs=10;
// Called with the client lock held when the client creates another decoder while it still has one. With parking on:
//   - a decoder already given up by the client (-dec, UUID removed) whose worker is still closing is waited for and reaped;
//   - a started decoder with nothing accepted, rejected or owed by the guest for piano_video_vt_park_ms stops its worker
//     (STOP, CLOSE: the ordinary healthy close) and moves to the parked list, so the new decoder can take the native lease.
// Nothing is owed to the guest in either case, so waiting for the worker here cannot need the selector this call holds.
// Row 66 v3: s is the live decoder to retire (the one at the client's limit, or the one whose UUID the new decoder reuses).
// True when s's slot is free afterwards.
bool retireForNewDecoder(Client *c,Session *s){
  if(!s)return true;
  IOLockLock(s->lock);
  const uint64_t idle=nowMs()-s->lastFrameMs;
  gVt.lastRefusedIdleMs=idle;gVt.lastRefusedPending=s->frames.pending;
  if (s->admissionDecline && !s->frames.pending && !s->guest.type && !s->emitted.ack.type && !s->rejected.count) {
    // With no guest ACK owed it is safe to join under the selector fence.
    while (s->workerRunning) IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
  }
  if((s->firstError||s->admissionDecline)&&!s->workerRunning){
    // IRIS-LEASE: the worker self-exited on a session error (its native close already ran). The dead
    // session must not hold the client's one-decoder slot forever: reclaim it like an abandoned one,
    // independent of park-ms and never waiting, so the client's next +dec can take the freed lease.
    // Nothing is owed to the guest: the worker's epilogue already emitted every terminal disposition
    // and cancelled the ledger. An abandoning session (client-driven -dec/dinv/close) keeps the
    // existing wait-then-destroy branch below, with its park-ms gate unchanged.
    const uint32_t native=s->leased;
    IOLockUnlock(s->lock);
    detachLive(c,s);destroy(s);++gVt.retired;
    IOLog("iris-lease: retired errored session %u for a new decoder (client pid %d)\n",native,c->pid);
    return true;
  }
  const uint32_t idleMs=__atomic_load_n(&piano_video_vt_park_ms,__ATOMIC_ACQUIRE);
  if(!idleMs){IOLockUnlock(s->lock);return false;}
  if(s->abandoning){
    while(s->workerRunning)IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
    IOLockUnlock(s->lock);
    detachLive(c,s);destroy(s);++gVt.retired;return true;
  }
  unsigned slot=0;while(slot<Client::Parked&&c->parked[slot])++slot;
  const bool healthy=!s->admissionDecline&&s->started&&s->workerRunning&&!s->stopping&&!s->invalidating&&!s->firstError;
  const bool idleNow=healthy&&!s->finishWanted&&!s->frames.pending&&!s->rejected.count&&!s->guest.type&&!s->emitted.ack.type&&idle>=idleMs;
  // IRIS-2SESSION: QuickTime's pre-roll decoder still holds one pending picture when the second decoder's +dec
  // arrives ~140 ms later, and it never retries after two refusals - park-ms alone cannot save it. Give the healthy
  // predecessor up to retire-wait ms to go QUIET (the terms of idleNow at idle >= the floor instead of park-ms),
  // then run the ordinary park below; on budget expiry touch nothing and refuse exactly as before.
  const uint32_t waitMs=__atomic_load_n(&piano_video_vt_retire_wait_ms,__ATOMIC_ACQUIRE);
  bool park=idleNow;
  uint64_t waited=0;
  if(waitMs&&slot<Client::Parked&&!park&&healthy){
    const uint64_t start=nowMs(),deadline=start+waitMs;
    while(!park){
      IOLockUnlock(s->lock);IOSleep(kQuietPollMs);IOLockLock(s->lock);
      const uint64_t now=nowMs();
      park=healthy&&!s->finishWanted&&!s->frames.pending&&!s->rejected.count&&!s->guest.type&&!s->emitted.ack.type&&now-s->lastFrameMs>=kQuietIdleFloorMs;
      if(park||now>=deadline)break;
    }
    waited=nowMs()-start;
  }
  if(slot==Client::Parked||!park){
    if(waited)++gVt.quietTimeouts;
    IOLockUnlock(s->lock);return false;
  }
  s->parked=true;s->stopping=true;
  while(s->workerRunning)IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
  IOLockUnlock(s->lock);
  c->parked[slot]=s;detachLive(c,s);++gVt.parked;
  if(waited){
    ++gVt.retired2nd;
    IOLog("vt: client %d second +dec: retired quiet session %u after %llu ms\n",c->pid,s->leased,(unsigned long long)waited);
  }else
    IOLog("PianoVideoVT state: pid %d decoder parked after %llu ms idle (close status %d): its native lease is free for the client's new decoder\n",
      c->pid,idle,s->closeError);
  return true;
}
// Both kernel callers supply storage. Keep the optional stack-backed parser
// path used by host probes out of the selector call chain.
// AVC-4K.md: AVC above 1080p for every client but WebKit, which keeps the 1080p AVC envelope it was qualified with (Safari/MSE
// are a separate gate: its GPU process has no in-process fallback if the one native session is busy).
bool wideDecodeEnabled(){return __atomic_load_n(&pianovideo::decodeWide, __ATOMIC_RELAXED) != 0;}
bool wideHevcForDecode(){return wideDecodeEnabled() && piano_video_native_wide_hevc();}
bool hevcL61Enabled(){return __atomic_load_n(&pianovideo::decodeHevcL61, __ATOMIC_RELAXED) != 0;}
bool wideAvcFor(Client *c){return wideDecodeEnabled() && piano_video_native_wide_avc() && !c->identity.webKitFamily;}
// piano-video-codecs: the fourccs the stub lane offers on top of the qualified avc1/hvc1 (bit0 vp09, bit1 av01).
inline bool vp9NativeOn() { return __atomic_load_n(&piano_video_vp9_native, __ATOMIC_ACQUIRE) != 0; }
inline bool av1NativeOn() { return __atomic_load_n(&piano_video_av1_native, __ATOMIC_ACQUIRE) != 0; }
bool codecAdmitted(uint32_t codec){
  if(codec==cc("avc1")||codec==cc("hvc1"))return true;
  const uint32_t mask=__atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE);
  return (codec==cc("vp09")&&(mask&1u))||(codec==cc("av01")&&(mask&2u));
}
// The stub's capability metadata: hardware-accelerated, profile 0 (VP0 profile 0 / AV1 Main). It never decodes: the
// session create is refused, so VT takes its software decoder. Same dictionary shape as the qualified AVC/HEVC reply.
int stubCapabilities(Plist &p){
  const int profile=p.integer(0),profiles=p.array(&profile,1);
  const int keys[]={p.string("VTIsHardwareAccelerated")},values[]={p.boolean(true)};
  const int support=p.dict(keys,values,1);
  const int perKeys[]={p.string("0")},perValues[]={support};
  const int per=p.dict(perKeys,perValues,1);
  const int rootKeys[]={p.string("VTSupportedProfiles"),p.string("VTPerProfileSupport")};
  const int rootValues[]={profiles,per};
  return p.dict(rootKeys,rootValues,2);
}
// The VP9/AV1 native capability metadata (machdep.piano_video_vp9_native / machdep.piano_video_av1_native):
// hardware-accelerated on profile 0 and no VTMaxDecodeLevel/VTMaxPlaybackLevel — the envelope
// (including the wide-arena and workload checks) bounds it instead.
int vp9Capabilities(Plist &p){
  return stubCapabilities(p);   // the same shape: profile 0, hardware, no level keys
}
int av1Capabilities(Plist &p){
  return stubCapabilities(p);   // the same shape: profile 0 (Main), hardware, no level keys
}
// The stub lane's `decs` entry: the candidate VT registers (Apple's fixed PV wrapper supplies
// IsHardwareAccelerated=true), carrying the same six keys and rating as the qualified entries, the class id `+dec`
// selects, and the capability dictionary the codec query already answers. With the codec's native switch on its
// entry is the native candidate's; with it off nothing decodes yet: `dsta` is refused, so the browser takes its
// software decoder while the core stays untouched.
int stubInventoryEntry(Plist &p,uint32_t fourcc){
  const bool vp9=fourcc==cc("vp09");
  const bool native=vp9?vp9NativeOn():av1NativeOn();
  const int type=p.string(vp9?"vp09":"av01");
  const int keys[]={p.string("VTCodecType"),p.string("CMClassImplementationName"),p.string("IsPreferredInternalPlugin"),p.string("VTRating"),p.string("CMClassImplementationID"),p.string("VTDecoderCapabilities")};
  const int values[]={p.array(&type,1),
    p.string(native?(vp9?"PianoVideo native bounded VP9 profile0":"PianoVideo native bounded AV1 Main8")
                   :vp9?"PianoVideo native stub VP9":"PianoVideo native stub AV1"),
    p.boolean(false),p.integer(400),
    p.string(vp9?"com.unixnu.pianovideo.decoder.vp9":"com.unixnu.pianovideo.decoder.av1"),
    native?(vp9?vp9Capabilities(p):av1Capabilities(p)):stubCapabilities(p)};
  return p.dict(keys,values,6);
}
bool descriptor(Client *c,bool wideHevc,bool wideAvc,bool hevcL61,const Header &h,const uint8_t *m,uint32_t n,contract::FormatReport &r,pianovideo::codec::Config &config) {
  bool valid=contract::formatRequest(m,n,r,&config,wideHevc,wideAvc,hevcL61);
  if (r.codec==cc("vp09") && !strcmp(r.decision,"dimensions") && r.width && r.height &&
      !((r.width|r.height)&1) && (r.width>pianovideo::codec::kVp9WideWidth || r.height>pianovideo::codec::kVp9WideHeight))
    r.declinedEnvelope=true;
  if (r.codec==cc("hvc1") && c->identity.kind==vtclient::Kind::WebKitGpu) {
    if (valid && !c->identity.offersHevc(wideHevc)) {
      valid=false; r.declinedEnvelope=true; r.decision="hevc-reservation-unavailable";
    } else if (!valid && !strcmp(r.decision,"dimensions") && contract::exceedsWideHevcSize(r.width,r.height)) {
      r.declinedEnvelope=true;
    }
  }
  if(!valid || h.type==cc("dsta") || frameLogging())
    IOLog("PianoVideoVT V5b: format %c%c%c%c request %llu pid %d fds-type %08x bytes %u declared %u codec %08x size %ux%u extensions %u atoms %u terminal-zero4 %u avcC %u decision %s\n",
    int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,c->pid,
    r.parameterType,r.bytes,r.declared,r.codec,r.width,r.height,r.extensionBytes,r.atomBytes,unsigned(r.terminalZero),r.avcBytes,r.decision);
  if(!valid&&!strcmp(r.decision,"hevc-native-envelope"))
    IOLog("PianoVideoVT V9d: HEVC decline pid %d request %llu size %ux%u native-reserve 0 before-PAS-HFI 1 status %d\n",c->pid,h.request,r.width,r.height,c->identity.kind==vtclient::Kind::WebKitGpu?kDecoderUnavailable:kUnsupported);
  if(!valid&&!strcmp(r.decision,"vp9-native-envelope"))
    IOLog("PianoVideoVT VP9 decline pid %d request %llu size %ux%u codec vp09 profile %u level %u depth %u native-reserve 0 before-PAS-HFI 1 status %d\n",
      c->pid,h.request,r.width,r.height,config.s.profile,config.s.level,config.depth,kUnsupported);
  if(!valid&&!strcmp(r.decision,"av1-native-envelope"))
    IOLog("PianoVideoVT AV1 decline pid %d request %llu size %ux%u codec av01 profile %u level %u depth %u native-reserve 0 before-PAS-HFI 1 status %d\n",
      c->pid,h.request,r.width,r.height,config.s.profile,config.s.level,config.depth,kUnsupported);
  if(!valid&&!strcmp(r.decision,"avc-native-envelope"))
    IOLog("PianoVideoVT AVC-4K: AVC decline pid %d request %llu size %ux%u coded %ux%u level %u refs %u dpb %u wide %u native-reserve 0 status %d\n",
      c->pid,h.request,r.width,r.height,config.s.codedWidth,config.s.codedHeight,config.s.level,config.s.refs,config.s.maxDpb,unsigned(wideAvc),kUnsupported);
  else if(valid&&(h.type==cc("dsta")||frameLogging())&&r.codec==cc("avc1")&&pianovideo::session::AvcGeometry::wide(config.s.codedWidth,config.s.codedHeight))
    IOLog("PianoVideoVT AVC-4K: AVC accept pid %d request %llu size %ux%u coded %ux%u level %u refs %u dpb %u\n",
      c->pid,h.request,r.width,r.height,config.s.codedWidth,config.s.codedHeight,config.s.level,config.s.refs,config.s.maxDpb);
  return valid;
}
bool attributes(Session *s) {
  Plist *p=new Plist();if(!p)return false;
  uint8_t b[640];const int fmt=p->integer(s->config.pixelFormat());
  // Direct output asks CoreVideo for the VPU's own linear layout (VideoDirectAttributes.h); the row count below the
  // picture is extended pixels, so the buffer's size and clean aperture stay the active picture.
  const auto d=pianovideo::session::directAttributes(s->config.s.height,s->config.depth);
  const int keys[]={p->string("Width"),p->string("Height"),p->string("PixelFormatType"),p->string("BytesPerRowAlignment"),p->string("PlaneAlignment"),p->string("IOSurfaceProperties"),p->string("ExtendedPixelsBottom")};
  const int values[]={p->integer(s->config.s.width),p->integer(s->config.s.height),p->array(&fmt,1),p->integer(s->direct?d.bytesPerRowAlignment:64),p->integer(s->direct?d.planeAlignment:256),p->dict(nullptr,nullptr,0),p->integer(d.extendedPixelsBottom)};
  const int attrs=p->dict(keys,values,s->direct&&d.extendedPixelsBottom?7:6);Writer w(b,sizeof b);w.header(cc("Dpba"),0,s->uuid,0);w.plist(cc(",pba"),*p,attrs);
  const bool sent=send(s->client,w,b);delete p;
  if(!sent)return false;
  if(s->direct)IOLog("PianoVideoVT direct: Dpba row-alignment %u plane-alignment %u extended-bottom %u (the VPU's linear layout)\n",d.bytesPerRowAlignment,d.planeAlignment,d.extendedPixelsBottom);
  if(s->config.isAv1())IOLog("PianoVideoVT AV1: Dpba active %ux%u format %08x depth %u IOSurface pool\n",s->config.s.width,s->config.s.height,s->config.pixelFormat(),s->config.depth);
  else if(s->config.isVp9())IOLog("PianoVideoVT VP9: Dpba active %ux%u format %08x depth %u IOSurface pool\n",s->config.s.width,s->config.s.height,s->config.pixelFormat(),s->config.depth);
  else if(!s->config.isHevc())IOLog("PianoVideoVT V8: Dpba active %ux%u 420v IOSurface pool\n",s->config.s.width,s->config.s.height);
  else IOLog("PianoVideoVT V9: Dpba active %ux%u format %08x depth %u IOSurface pool\n",s->config.s.width,s->config.s.height,s->config.pixelFormat(),s->config.depth);
  return true;
}
int startError(Session *s,const Header &h,int error){
  s->client->recordDecline();
  if(status(s->client,h,error))return 0;
  if(!s->started)abandonDecoder(s->client,s);
  return kDecodeError;
}
int start(Session *s,const Header &h,const uint8_t *m,uint32_t n) {
  IOLockLock(s->lock);const bool started=s->started||s->stopping;IOLockUnlock(s->lock);if(started)return startError(s,h,kBadState);
  // Every vp09/av01 dsta counts before admission, stub or native (machdep.piano_video_vt_state).
  if(s->selectedCodec==cc("vp09"))++gVt.vp09Asked;
  if(s->selectedCodec==cc("av01"))++gVt.av01Asked;
  if((s->selectedCodec==cc("vp09")&&(!vp9NativeOn()||!codecAdmitted(s->selectedCodec)))||(s->selectedCodec==cc("av01")&&!av1NativeOn())){
    // piano-video-codecs stub lane: no native session exists for this fourcc (the codec's native switch off).
    // Record who asks, then refuse with the same status the code uses for an unsupported format, so VideoToolbox
    // takes its software decoder for this session.
    contract::FormatReport r;contract::formatRequest(m,n,r);   // the dimensions only; the stub never parses a configuration
    const uint32_t fourcc=s->selectedCodec;
    IOLog("vid-vp9: dsta request for %c%c%c%c %ux%u from pid %d (stub: refused, piano-video-codecs=%u)\n",
      char(fourcc>>24),char((fourcc>>16)&255),char((fourcc>>8)&255),char(fourcc&255),r.width,r.height,s->client->pid,
      __atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE));
    return startError(s,h,kUnsupported);
  }
  s->wideHevcAtStart = wideHevcForDecode();
  s->wideAvcAtStart = s->wideHevcAtStart && piano_video_native_wide_avc() && !s->client->identity.webKitFamily;
  contract::FormatReport r;
  bool accepted = descriptor(s->client,s->wideHevcAtStart,s->wideAvcAtStart,hevcL61Enabled(),h,m,n,r,s->config);
  if (accepted && s->config.format()!=s->selectedCodec) {
    r.decision = "codec-mismatch";
    accepted = false;
  }
  auto *stats = decodeStats(s->selectedCodec);
  if (stats) {
    using A = pianovideo::codec::Admission;
    if (!accepted) {
      auto *counter = &stats->format;
      if (r.declinedEnvelope) {
        switch (r.admission) {
          case A::Timing: counter = &stats->unknown; break;
          case A::RateLimit: counter = &stats->rate; break;
          case A::Level: counter = &stats->level; break;
          case A::Workload: counter = &stats->workload; break;
          default: counter = &stats->envelope; break;
        }
      }
      __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
    }
    IOLog("PianoVideoVT start codec %08x active %ux%u coded %ux%u profile %u level %u coded-rate %u/%llu source %s workload-units-per-sec %llu decision %s\n",
      s->selectedCodec,r.width,r.height,s->config.s.codedWidth,s->config.s.codedHeight,s->config.s.profile,s->config.s.level,r.rate.num,
      (unsigned long long)r.rate.den,r.rate.source,(unsigned long long)r.rate.workload,accepted ? "admit" : r.decision);
  }
  if (!accepted) {
    if (r.declinedEnvelope) {
      ++gVt.declined;
      gVt.lastDeclinedWidth = r.width;
      gVt.lastDeclinedHeight = r.height;
    } else ++gVt.rejected;
    // A well-formed stream may exceed the hardware budget. VT can then try
    // its next decoder at session creation. Malformed input keeps its old status.
    return startError(s,h,webKitFallback(s) && r.declinedEnvelope ? kDecoderUnavailable : kUnsupported);
  }
  const int rc=piano_video_native_open(&s->native);
  if(rc){
    // The one native core is leased to another decoder (any client): VideoToolbox takes its next decoder for this session.
    ++gVt.nativeBusy;gVt.lastNativeBusy=rc;gVt.lastBusyPid=s->client->pid;
    IOLog("PianoVideoVT state: dsta pid %d native lease refused %d (another session holds the core): this session falls back\n",s->client->pid,rc);
    return startError(s,h,webKitFallback(s) ? kDecoderUnavailable : kDecodeError);
  }
  s->leased=s->native;
  if(timingLock){
    IOLockLock(timingLock);
    timingSession=s;
    lastTimingId=s->leased;
    IOLockUnlock(timingLock);
  }
  if(piano_video_native_prepare(s->native,&s->config,s->client->identity.webKitFamily)){
    ++gVt.prepareFailed;
    s->closeError=piano_video_native_close(s->native);s->native=0;return startError(s,h,kDecodeError);
  }
  s->guardWide = stats && r.admission == pianovideo::codec::Admission::Wide;
  if (stats) {
    auto &counter = r.admission == pianovideo::codec::Admission::Wide ? stats->wide : stats->narrow;
    __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED);
    if (s->config.hevcHighLevel) __atomic_fetch_add(&stats->admittedLevelHigh, 1, __ATOMIC_RELAXED);
  }
  ++gVt.started;s->lastFrameMs=nowMs();
  // Keep the worker behind the session lock until both startup messages have
  // been published or the session has been fenced for worker-owned cleanup.
  IOLockLock(s->lock);
  thread_t t=nullptr;
  if(kernel_thread_start(worker,s,&t)!=KERN_SUCCESS){
    s->stopping=true;IOLockUnlock(s->lock);
    s->closeError=piano_video_native_close(s->native);s->native=0;return startError(s,h,kNoMemory);
  }
  s->started=s->workerRunning=true;thread_deallocate(t);
  s->direct=piano_video_native_direct(s->native);
  s->pipeline=(s->selectedCodec==cc("avc1")||s->selectedCodec==cc("hvc1"))&&
    __atomic_load_n(&piano_video_vt_pipeline,__ATOMIC_ACQUIRE)&&!s->syncCompletion;
  const bool haveAttributes=attributes(s);
  const bool replied=status(s->client,h,haveAttributes?0:kDecodeError);
  if (haveAttributes && replied && s->guardWide && !r.rate.den)
    __atomic_fetch_add(&stats->admitUnknown, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add(haveAttributes && replied ? &s->client->stats().admitted : &s->client->stats().declined, 1, __ATOMIC_RELAXED);
  if(!haveAttributes||!replied)fenceAbandoned(s);
  else if(s->config.isAv1())IOLog("PianoVideoVT AV1: dsta native session %u bounded-format %ux%u codec av01 profile 0 level %u depth 8\n",
    s->native,s->config.s.width,s->config.s.height,s->config.s.level);
  else if(s->config.isVp9())IOLog("PianoVideoVT VP9: dsta native session %u bounded-format %ux%u codec vp09 profile %u level %u depth %u\n",
    s->native,s->config.s.width,s->config.s.height,s->config.s.profile,s->config.s.level,s->config.depth);
  else if(!s->config.isHevc())IOLog("PianoVideoVT V8: dsta native session %u bounded-format %ux%u profile %u level %u progressive8bit420\n",s->native,s->config.s.width,s->config.s.height,s->config.s.profile,s->config.s.level);
  else IOLog("PianoVideoVT V9: dsta native session %u bounded-format %ux%u codec %08x profile %u level %u depth %u\n",s->native,s->config.s.width,s->config.s.height,s->config.format(),s->config.s.profile,s->config.s.level,s->config.depth);
  if(s->syncCompletion&&haveAttributes&&replied&&!s->client->aerialsSyncLogged){
    // One line per process (the client churns decoders): the row 66 replacement for the +dec refusal.
    s->client->aerialsSyncLogged=true;
    IOLog("PianoVideoVT row66 sync-completion: dsta pid %d name %s native session %u codec %08x async-flag-cleared 1 pipeline 0 dfrm-reply-after-Demt-ACK 1 hardware-decode 1\n",
      s->client->pid,s->client->name,s->native,s->selectedCodec);
  }
  IOLockUnlock(s->lock);
  return replied?0:kDecodeError;
}
// Called with client and session locks held. A single scalar error retires
// the current VT frame. The worker still drains earlier frames and their ACKs.
int declineStream(Session *s, const char *reason) {
  if (!s->admissionDecline) {
    s->admissionDecline = reason;
    s->client->recordDecline();
    if (webKitFallback(s)) {
      auto &until = s->selectedCodec == cc("vp09") ? s->client->yieldVp9UntilMs : s->client->yieldHevcUntilMs;
      until = nowMs() + pianovideo::stream::Completion::SyncDeadlineMs;
    }
  }
  // WebCore 27.3 VideoMediaSampleRenderer requests a flush for
  // kVTInvalidSessionErr. UnsupportedDataFormat on a live sample is fatal.
  return webKitFallback(s) ? kBadState : kUnsupported;
}
// The caller holds the client and session locks. On decline the worker
// drains previously accepted credits before closing its lease.
int guardWideCadence(Session *s, contract::InputReport &r, uint64_t arrivalUs) {
  const auto clock = contract::decodeCadenceClock(s->config,r.clock,arrivalUs);
  uint32_t milliFps;
  const bool tripped = s->cadence.observe(clock,milliFps,s->config.s.maxReorder);
  auto *stats = decodeStats(s->selectedCodec);
  if (milliFps) {
    s->cadenceMilliFps = milliFps;
    __atomic_store_n(&stats->measuredMilliFps,milliFps,__ATOMIC_RELAXED);
  }
  if (s->config.hevcHighLevel) return 0; // Arrival cadence is diagnostic for paced HEVC.
  using A = pianovideo::codec::Admission;
  A durationBudget = A::Wide;
  bool overWork = false;
  if (s->config.isVp9()) {
    const auto &v = s->config.vp9;
    const uint32_t frame = ((v.width+31)&~31u) * ((v.height+31)&~31u);
    const uint32_t limit = pianovideo::codec::vp9Limit(v).perSecond;
    if (r.vp9Duration.den) durationBudget = pianovideo::codec::vp9RateBudget(r.vp9Duration,frame,limit);
    // A single VFR sample or a 16/17 ms quantized 60 fps clock is legal.
    // Trust a duration overrun after two full windows of consecutive evidence.
    s->overDuration = durationBudget == A::Wide ? 0 : s->overDuration + 1;
    uint32_t ignored;
    overWork = s->vp9WorkCadence.observe(clock,ignored,0,frame*r.picture.decodeFrames,limit);
  }
  const bool overDuration = s->overDuration >= 2*pianovideo::Cadence::intervals;
  if (!tripped && !overWork && !overDuration) return 0;
  const bool declaredHigh = !tripped && durationBudget == A::RateLimit && overDuration;
  __atomic_fetch_add(tripped ? &stats->measuredTrips : declaredHigh ? &stats->rate : &stats->workload,1,__ATOMIC_RELAXED);
  r.decision = tripped ? kMeasuredRateDecline : declaredHigh ? "declined-rate-high" : "declined-workload";
  if (!tripped || shouldLogMeasuredRate(arrivalUs))
    IOLog("PianoVideoVT %s codec %08x millifps %u clock %u pending %u\n",
          r.decision,s->selectedCodec,s->cadenceMilliFps,unsigned(clock.source),s->frames.pending);
  return declineStream(s,r.decision);
}
int queue(Session *s,const uint8_t *m,uint32_t n,uint64_t request,contract::InputReport &r){
  const uint32_t cap=contract::auCapBytes();   // boot-latched: the walk, the staging and the free all use this
  const auto arrivalUs = s->guardWide ? nowUs() : 0;
  const bool admitted=contract::inputRequest(m,n,r,&s->config,&s->formatScratch,cap);
  if(r.bytes>gVt.largestAu)gVt.largestAu=r.bytes;   // recorded on both paths, so refused oversize AUs count too
  IOLockLock(s->lock);
  if (s->admissionDecline) {
    const int error=webKitFallback(s) ? kBadState : admitted ? kUnsupported : kBadData;
    if (error!=kBadData) r.decision=s->admissionDecline;
    IOLockUnlock(s->lock); return error;
  }
  if (!admitted) {
    int error = kBadData;
    if (s->started && !s->stopping && webKitFallback(s) &&
        (r.overEnvelope || (r.bytes > cap && !strcmp(r.decision, "sample-not-qualified")))) {
      r.decision = "declined-frame-envelope";
      error = declineStream(s, r.decision);
    }
    IOLockUnlock(s->lock); return error;
  }
  if(!s->started||s->stopping||s->firstError||s->finishWanted||s->frames.find(uint64_t(r.token))){
    IOLockUnlock(s->lock);r.decision="state-or-credit-or-duplicate";return kBadState;
  }
  const bool first=s->frames.accepted==0;
  if(s->frames.pending==pianovideo::stream::Credits){
    IOLockUnlock(s->lock);r.decision="state-or-credit-or-duplicate";return kBadState;
  }
  // Reserve under the session lock before allocating. Even a rejected ninth
  // request cannot transiently allocate a ninth staging buffer of SW AU storage
  // (a MiB each today, 4 MiB each with piano-video-au-4m=1).
  uint8_t *input=static_cast<uint8_t *>(IOMalloc(cap));
  if(!input){IOLockUnlock(s->lock);return kNoMemory;}
  if(first&&!r.picture.idr){IOLockUnlock(s->lock);IOFree(input,cap);r.decision="first-picture-not-IDR";return kBadData;}
  const uint32_t normalized=contract::normalize(r.data,r.bytes,input,cap,s->config,first);
  if(!normalized){IOLockUnlock(s->lock);IOFree(input,cap);return kBadData;}
  if (s->guardWide) {
    if (const int error = guardWideCadence(s,r,arrivalUs)) {
      IOLockUnlock(s->lock); IOFree(input,cap); return error;
    }
  }
  // A success before Demt transfers completion to the asynchronous callback
  // even for a synchronous caller. Reuse its publication, timeout, ,inf and
  // cancellation contract. A held fifth request cannot enter hardware.
  // Row 66: a sync-completion client's frames are synchronous originals whatever flag the
  // guest set, so its dfrm reply waits for the Demt ACK and no frame is tracked at DecodeFrame's return.
  const uint32_t flags=s->syncCompletion?(r.flags&~1u):(s->pipeline?(r.flags|1u):r.flags);
  auto *record=s->frames.accept(uint64_t(r.token),flags,false);
  if(!record){IOLockUnlock(s->lock);IOFree(input,cap);r.decision="credit-or-duplicate";return kBadState;}
  if(s->config.hevcHighLevel&&!(flags&1))record->phase=pianovideo::stream::Phase::Admitting;
  record->completion.begin(flags,request,nowMs());s->lastFrameMs=nowMs();
  const unsigned index=unsigned(record-s->frames.frames);s->inputs[index]={input,normalized};
  const uint64_t acceptedUs=nowUs();
  s->inputs[index].acceptedUs=acceptedUs;
  for (unsigned i=0;i<s->ackCount;++i) s->latency.add(timing::AckAccept,s->pendingAckUs[i],acceptedUs);
  s->ackCount=0;
  // Successful admission returns with the session lock held through reply
  // enqueue/publication. Error paths unlock themselves. This also prevents an
  // unrelated worker failure from settling an unpublished frame too early.
  if (frameLogging()) {
    char digest[65];
    hash(input,normalized,digest);
    IOLog("PianoVideoVT V6: accepted session %u token %llu flags %u normalized-bytes %u SHA256 %s pending %u SW-cap 8388608\n",s->native,uint64_t(r.token),r.flags,normalized,digest,s->frames.pending);
  }
  // IINA.md: FFmpeg/mpv (libavcodec videotoolbox) build every sample with 0 size and 0 timing
  // entries, so Apple's serializer sends no ssiz/stia. Note the shape once per session, not per frame.
  if(r.sampleTableAbsent&&!s->loggedFFmpegSample){s->loggedFFmpegSample=true;
    IOLog("vt: dfrm without ssiz/stia (FFmpeg-style sample): accepted\n");}
  droidvm_vthost_frames_in=droidvm_vthost_frames_in+1;return 0;
}
void inventory(Client *c,const Header &h) {
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[4096];int entries[4]={};
  const bool ready=piano_video_native_ready();
  // A narrow HEVC entry makes WebKit reject 2160p at its codec probe.
  const bool wideHevc=wideHevcForDecode();
  const bool offerHevc=c->identity.offersHevc(wideHevc);
  unsigned n=0;
  if(h.type==cc("decs")&&ready){
    entries[n++]=contract::inventoryEntry(*p,false,wideAvcFor(c));
    if(offerHevc)entries[n++]=contract::inventoryEntry(*p,true,wideHevc,hevcL61Enabled());
  }
  // Chrome registers supplemental VP9 before probing hardware support.
  // The inventory exposes the VP9 candidate to VideoToolbox and dcap describes its profile.
  const uint32_t mask=__atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE);
  if(h.type==cc("decs")&&ready&&(mask&1u))entries[n++]=stubInventoryEntry(*p,cc("vp09"));
  if(h.type==cc("decs")&&ready&&(mask&2u))entries[n++]=stubInventoryEntry(*p,cc("av01"));
  const int list=p->array(entries,n);
  Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.plist(h.type==cc("decs")?cc(",dec"):cc(",enc"),*p,list);w.u32(cc(",ver"),6);send(c,w,b);delete p;
  if(!frameLogging())return;
  IOLog("PianoVideoVT V9: inventory version6 avc1%s ready %u encoders0 rating400 (pid %d) avc-level %u\n",offerHevc?" hvc1":"",unsigned(ready),c->pid,
    pianovideo::codec::avcMaxLevel(wideAvcFor(c)));
  if(mask&&h.type==cc("decs")&&ready)
    IOLog("vid-vp9: decs inventory advertises %s to the browser's hardware probe (pid %d)\n",mask==3u?"vp09 and av01":(mask&1u?"vp09":"av01"),c->pid);
}
void capabilities(Client *c,const Header &h,const uint8_t *m,uint32_t n){
  int32_t codec=0,version=0;
  const bool wideHevc=wideHevcForDecode();
  const bool supported=paramS32(m,n,cc(",cod"),codec)&&codecAdmitted(uint32_t(codec))&&
    paramS32(m,n,cc(",ver"),version)&&version==6&&piano_video_native_ready()&&
    (uint32_t(codec)!=cc("hvc1") || c->identity.offersHevc(wideHevc));
  if(!supported){status(c,h,kUnsupported);return;}
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[2048];
  const uint32_t fourcc=uint32_t(codec);
  const bool stub=(fourcc==cc("av01")&&!av1NativeOn())||(fourcc==cc("vp09")&&!vp9NativeOn());   // piano-video-codecs: the stub lane's fourccs
  const bool hevc=fourcc==cc("hvc1");
  const bool wide=fourcc==cc("avc1")?wideAvcFor(c):wideHevc;
  const bool hevcL61=hevcL61Enabled();
  const int root=stub?stubCapabilities(*p):fourcc==cc("vp09")?vp9Capabilities(*p):fourcc==cc("av01")?av1Capabilities(*p):contract::capabilities(*p,hevc,wide,hevcL61);Writer w(b,sizeof b);
  w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",dca"),*p,root);send(c,w,b);delete p;
  if(!frameLogging())return;
  if(fourcc==cc("vp09")&&!stub){IOLog("vid-vp9: dcap codec vp09 version6 native vp9-native-switch 1 profile0 (pid %d)\n",c->pid);return;}
  if(fourcc==cc("av01")&&!stub){IOLog("vid-vp9: dcap codec av01 version6 native av1-native-switch 1 profile0 Main8 (pid %d)\n",c->pid);return;}
  if(stub){IOLog("vid-vp9: dcap codec %08x version6 stub-offered piano-video-codecs=%u native-owner-unchanged 1 (pid %d)\n",
    fourcc,__atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE),c->pid);return;}
  if(wide&&!hevc)IOLog("PianoVideoVT AVC-4K: dcap codec %08x AVC-admission-level52 geometry4096x2160 runtime-unqualified 1 (pid %d)\n",uint32_t(codec),c->pid);
  else if(wide)IOLog("PianoVideoVT RAM16G: dcap codec %08x HEVC-admission-level%u geometry3840x2160 runtime-unqualified 1\n",uint32_t(codec),pianovideo::codec::hevcMaxLevel(wide,hevcL61));
  else IOLog("PianoVideoVT V9d: dcap codec %08x version6 metadata-only native-owner-unchanged 1 HEVC-admission-level120 geometry1920x1080 runtime-unqualified 1\n",uint32_t(codec));
}
void properties(Client *c,const Header &h,bool value,Session *owned=nullptr) {
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[512];int root;
  if(value){
    Session *s=owned;bool hardware=false;
    if(s){IOLockLock(s->lock);hardware=s->started&&!s->stopping;IOLockUnlock(s->lock);}
    root=p->boolean(hardware);
  }
  else{
    const int keys[]={p->string("PropertyType"),p->string("ReadWriteStatus")};const int values[]={p->string("Boolean"),p->string("ReadOnly")};
    const int name=p->string("UsingHardwareAcceleratedVideoDecoder"),type=p->dict(keys,values,2);root=p->dict(&name,&type,1);
  }
  Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.plist(value?cc(",val"):cc(",sup"),*p,root);send(c,w,b);delete p;
}
}
extern "C" {
bool droidvm_vthost_available(void){return piano_video_native_ready();}
void *droidvm_vthost_client_open(void *transport,bool (*sendFn)(void *,const uint8_t *,uint32_t),task_t task,int pid,vtclient::Identity identity) {
  Client *c=new Client();if(!c)return nullptr;c->lock=IOLockAlloc();if(!c->lock){delete c;return nullptr;}
  c->transport=transport;c->send=sendFn;c->task=task;c->pid=pid;c->identity=identity;
  proc_name(pid,c->name,sizeof c->name);   // row 66: the +dec gate reads it; empty when the process cannot be named
  return c;
}
void droidvm_vthost_client_close(void *host){Client *c=static_cast<Client *>(host);if(!c)return;encoder::destroy(c->encoderSession);destroy(c->session);destroy(c->second);
  for(auto *&p:c->parked){destroy(p);p=nullptr;}
  IOLockFree(c->lock);delete c;}
bool piano_video_vt_timing_init(){timingLock=IOLockAlloc();return timingLock!=nullptr;}
void piano_video_latency_report(char *text,unsigned long size){
  timing::Histogram snapshot;
  IOLockLock(timingLock);
  const uint32_t sid=lastTimingId;
  (timingSession?timingSession->latency:lastLatency).snapshot(snapshot);
  IOLockUnlock(timingLock);
  unsigned long used=0;
  auto append=[&](const char *fmt,auto... args){
    if(used<size){
      const int n=snprintf(text+used,size-used,fmt,args...);
      if(n>0) used+=static_cast<unsigned>(n);
    }
  };
  append("session %08x bucket-upper-us",sid);
  for(auto bound:timing::upperUs) append(" %u",bound);
  append(" %s","inf");
  const char *names[]={"accept-submit","submit-EBD","submit-FBD","FBD-copied","FBD-direct-installed",
                       "ready-guest-ACK","ACK-next-accept","submit-interval"};
  static_assert(sizeof(names)/sizeof(*names)==timing::Stages);
  for(unsigned stage=0;stage<timing::Stages;++stage){
    append("\n%s",names[stage]);
    for(auto n:snapshot.counts[stage]) append(" %llu",(unsigned long long)n);
  }
}
void piano_video_vt_timing_report(char *text,unsigned long size){
  struct Range {
    uint64_t min=UINT64_MAX, sum=0, max=0;
    void add(uint64_t v){ if (v<min) min=v; sum+=v; if (v>max) max=v; }
  } ranges[4];
  IOLockLock(timingLock);
  const unsigned count=historyCount;
  for (unsigned i=0;i<count;++i) {
    const auto &t=history[i];
    ranges[0].add(t.lookup);ranges[1].add(t.copy);ranges[2].add(t.close);ranges[3].add(t.ack);
  }
  IOLockUnlock(timingLock);
  snprintf(text,size,"copy-frames %u min/avg/max",count);
  const char *names[]={"lookup-us","map-copy-unmap-us","close-us","demt-ack-wait-us"};
  for(unsigned i=0;i<4;++i){
    const unsigned long used=strlen(text);
    if (used+1>=size) break;
    const auto &r=ranges[i];
    snprintf(text+used,size-used," %s %llu/%llu/%llu",names[i],count?r.min:0,count?r.sum/count:0,r.max);
  }
}
void piano_video_vt_report(char *text,unsigned long size){
  const VtStats &v=gVt;
  snprintf(text,size,"park-ms %u created %llu refused-client-busy %llu refused-other %llu started %llu declined-envelope %llu rejected-format %llu "
    "native-busy %llu prepare-failed %llu closed %llu parked %llu parked-frames %llu retired %llu frames-in %u frames-out %u errors %u "
    "last-error stage %u value %d last-refused pid %d idle-ms %llu pending %u last-declined %ux%u last-native-busy pid %d rc %d"
    " au-cap %u largest-au %llu au-refused-over-cap %llu message-refused %llu lease-recovered %llu"
    " retired-on-second-dec %llu quiet-wait-timeouts %llu in-flight-max %u replies-at-accept %llu out-of-order-prevented %llu"
    " concurrent-high-water %u second-session-admits %llu\n",
    __atomic_load_n(&piano_video_vt_park_ms,__ATOMIC_ACQUIRE),(unsigned long long)v.created,(unsigned long long)v.refusedBusy,
    (unsigned long long)v.refusedOther,(unsigned long long)v.started,(unsigned long long)v.declined,(unsigned long long)v.rejected,
    (unsigned long long)v.nativeBusy,(unsigned long long)v.prepareFailed,(unsigned long long)v.closed,(unsigned long long)v.parked,
    (unsigned long long)v.parkedFrames,(unsigned long long)v.retired,droidvm_vthost_frames_in,droidvm_vthost_frames_out,droidvm_vthost_errors,
    droidvm_vthost_error_stage,droidvm_vthost_error_value,v.lastRefusedPid,(unsigned long long)v.lastRefusedIdleMs,v.lastRefusedPending,
    v.lastDeclinedWidth,v.lastDeclinedHeight,v.lastBusyPid,v.lastNativeBusy,
    contract::auCapBytes(),(unsigned long long)v.largestAu,(unsigned long long)v.refusedAuCap,(unsigned long long)v.refusedMessage,
    (unsigned long long)piano_video_lease_recovered,(unsigned long long)v.retired2nd,(unsigned long long)v.quietTimeouts,
    __atomic_load_n(&v.inFlightMax,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&v.repliesAtAccept,__ATOMIC_RELAXED),
    (unsigned long long)__atomic_load_n(&v.orderPrevented,__ATOMIC_RELAXED),v.liveMax,(unsigned long long)v.secondAdmits);
  // piano-video-codecs (non-zero only): who asked for a stub VP9/AV1 session.
  if(__atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE)){
    const unsigned long used=strlen(text);
    if(used+1<size)snprintf(text+used,size-used,"vp09-asked %llu av01-asked %llu\n",
      (unsigned long long)v.vp09Asked,(unsigned long long)v.av01Asked);
  }
  DecodeStats *codecs[] = {&avcStats, &hevcStats, &vp9Stats};
  for (auto *stats : codecs) {
    const unsigned long used = strlen(text);
    if (used + 1 >= size) break;
    const auto read = [](const unsigned long long &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); };
    snprintf(text+used,size-used,"%s admitted-narrow %llu admitted-wide %llu frames-out %llu "
      "declined-rate-high %llu declined-rate-unknown %llu declined-level %llu declined-workload %llu declined-envelope %llu rejected-format %llu "
      "admit-unknown %llu declined-rate-measured %llu measured-millifps %llu admitted-level-high %llu\n",
      stats == &vp9Stats ? "vp9" : stats == &avcStats ? "avc" : "hevc", read(stats->narrow),read(stats->wide),read(stats->frames),
      read(stats->rate),read(stats->unknown),read(stats->level),read(stats->workload),read(stats->envelope),read(stats->format),
      read(stats->admitUnknown),read(stats->measuredTrips),read(stats->measuredMilliFps),read(stats->admittedLevelHigh));
  }
  const char *names[] = {"webkit-gpu","chrome-gpu","vt-xpc","other"};
  for (unsigned i=0; i<sizeof names / sizeof names[0]; ++i) {
    const unsigned long used=strlen(text);
    if (used+1>=size) break;
    const auto &stats=clientStats[i];
    snprintf(text+used,size-used,"%s admitted %llu declined %llu frames-out %llu\n",names[i],
             __atomic_load_n(&stats.admitted,__ATOMIC_RELAXED),__atomic_load_n(&stats.declined,__ATOMIC_RELAXED),
             __atomic_load_n(&stats.frames,__ATOMIC_RELAXED));
  }
}
void droidvm_vthost_uuid_removed(void *host,const uint8_t *uuid){
  auto *c=static_cast<Client *>(host);
  if(!c)return;
  IOLockLock(c->lock);
  if(Session *live=findSession(c,uuid))abandonDecoder(c,live);
  unsigned slot=0;
  if(Session *p=parkedSession(c,uuid,&slot)){c->parked[slot]=nullptr;destroy(p);}
  auto *s=c->encoderSession;
  if(s&&!memcmp(s->uuid,uuid,16)) encoder::abandonSession(c);
  IOLockUnlock(c->lock);
}
static int droidvm_vthost_message_impl(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces);
int droidvm_vthost_message(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces) {
  const int rc=droidvm_vthost_message_impl(host,m,n,ids,surfaces);
  piano_video_native_wake();   // every guest message may have made worker-visible state; the workers re-check
  return rc;
}
static int droidvm_vthost_message_impl(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces) {
  Client *c=static_cast<Client *>(host);Header h;if(!c||!m)return -1;
  if(n>contract::kMaxMessageBytes){++gVt.refusedMessage;return -1;}   // counted only for the size case
  if(!header(m,n,h))return -1;
  if(h.type==cc("dcan")){
    if(frameLogging()) IOLog("PianoVideoVT V5b: dcan received request %llu pid %d bytes %u flags %u\n",h.request,c->pid,n,h.flags);
    if(h.flags!=FlagRequest&&h.flags!=0){
      IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision message-flags status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
      return -1;
    }
  }
  if(!contract::message(m,n)){
    if(h.type==cc("dcan"))IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision message-layout status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
    return -1;
  }
  if(pianovideo::vtencode::operation(h.type)){
    IOLockLock(c->lock);
    if(piano_video_native_encoder_enabled()||c->encoderSession){
      reapAbandonedDecoder(c);
      const int rc=encoder::dispatch(c,h,m,n,ids,surfaces);
      IOLockUnlock(c->lock);
      return rc;
    }
    IOLockUnlock(c->lock);
  }
  Session *s;
  if(h.flags==FlagGuestReply){
    // Row 66 v3: a reply reaches the live decoder that owns the reply's UUID, whichever slot it is in.
    s=findSession(c,h.uuid);
    if(!s)return -1;
    int32_t error=kDecodeError;paramS32(m,n,cc(",err"),error);Param uuid;bool hasSurface=false;
    if(h.type==cc("Dbuf")&&!error){
      hasSurface=surfaces==1&&ids&&ids[0]&&param(m,n,cc(",uui"),uuid)&&uuid.type==cc("=uui")&&uuid.size==16;
      if(!hasSurface)error=kDecodeError;
    }
    IOLockLock(s->lock);
    auto &e=s->emitted;
    const bool emitted=e.ack.matches(h.request,h.type);
    auto &guest=emitted?e.ack:s->guest;
    if(!guest.matches(h.request,h.type)||guest.expired(nowMs())||s->abandoning||(s->stopping&&h.type!=cc("Demt"))){
      IOLockUnlock(s->lock);return -1;
    }
    const uint64_t ackUs=h.type==cc("Demt")?nowUs():0;
    if(h.type==cc("Demt") && h.request==s->timedAckRequest){
      if(!error){
        if(s->timedImage) s->latency.add(timing::ReadyAck,s->timedReadyUs,ackUs);
        if(s->ackCount<pianovideo::stream::Credits) s->pendingAckUs[s->ackCount++]=ackUs;
      }
      s->timedAckRequest=0;
    }
    if(emitted){e.replyError=error;e.waitUs=ackUs-e.sentUs;}
    else{
      s->replyError=error;s->replyHasSurface=hasSurface;
      if(hasSurface){s->replySurfaceID=ids[0];memcpy(s->replyUuid,uuid.value,16);}
      if(h.type==cc("Demt"))s->ackWaitUs=ackUs-s->emitUs;
    }
    guest.reply(h.request,h.type);
    if(h.type==cc("Dbuf")&&!hasSurface){
      __atomic_fetch_add(&piano_video_direct_dbuf_unavailable,1,__ATOMIC_RELAXED);
      if(error==kPoolAllocationThreshold)
        __atomic_fetch_add(&piano_video_direct_pool_pressure,1,__ATOMIC_RELAXED);
    }
    IOLockUnlock(s->lock);
    if (error || frameLogging())
      IOLog("PianoVideoVT V5a: guest reply %c%c%c%c request %llu status %d surface %u\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,error,unsigned(hasSurface));
    return 0;
  }
  if(h.flags!=FlagRequest&&h.flags!=0){
    if(h.type==cc("dfrm")){
      IOLog("PianoVideoVT V5a: input rejected malformed-or-unsupported before-DMA 1\n");
      IOLog("PianoVideoVT V5c: dfrm request %llu flags %u decision unsupported-fragment-or-flags transport-error-emit 1 status %d\n",h.request,h.flags,kBadData);
    }
    return kBadData;
  }
  IOLockLock(c->lock);
  reapAbandonedDecoder(c);
  s=findSession(c,h.uuid);const bool owned=s&&!s->abandoning;
  if(h.type==cc("decs")||h.type==cc("encs"))inventory(c,h);
  else if(h.type==cc("dcap"))capabilities(c,h,m,n);
  else if(contract::jpegMessage(h.type)){
    // Its own session UUID, never a decoder's: answered before the session check (VT-JCAP.md).
    bool sent=false;
    if(h.flags&FlagRequest){uint8_t b[128];const uint32_t size=contract::jpegReply(h,b,sizeof b);sent=size&&c->send(c->transport,b,size);if(sent)droidvm_vthost_replies=droidvm_vthost_replies+1;else failure(nullptr,20,kDecodeError);}
    IOLog("PianoVideoVT V9j: %c%c%c%c request %llu pid %d no-hardware-JPEG status %d no-jca 1 software-JPEG-fallback 1 sent %u\n",
      int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,c->pid,contract::kNoHardwareJpeg,unsigned(sent));
  }
  else if(h.type==cc("+dec")){
    encoder::reapAbandoned(c);
    int32_t codec=0;
    const bool haveCodec=paramS32(m,n,cc(",cod"),codec);
    if (haveCodec && (uint32_t(codec)==cc("hvc1") || uint32_t(codec)==cc("vp09"))) {
      const bool hevc=uint32_t(codec)==cc("hvc1");
      // Keep the one-shot yield for WebKit flush paths.
      auto &until=hevc ? c->yieldHevcUntilMs : c->yieldVp9UntilMs;
      const bool retry=until && nowMs()<=until;
      until=0;
      if (retry || (hevc && !c->identity.offersHevc(wideHevcForDecode()))) {
        c->recordDecline();
        const bool sent=status(c,h,retry ? kDecoderUnavailable : kUnsupported);
        IOLockUnlock(c->lock);return sent ? 0 : kDecodeError;
      }
    }
    // A new decoder may reuse a parked predecessor's UUID: that one is gone for the client.
    {unsigned slot=0;if(Session *old=parkedSession(c,h.uuid,&slot)){c->parked[slot]=nullptr;destroy(old);}}
    // Row 66 v4: up to Client::Live decoders per client, but only as many at once as the native layer hosts
    // (piano_video_native_session_limit; the wide kext answers 2, the narrow fallback 1). With a slot and a native session to spare the new decoder is
    // created beside the running one, which keeps its lease and its pictures. Otherwise a predecessor goes first: the live
    // decoder whose UUID this request reuses, else (at the limit) each live decoder in turn through the park/retire gate.
    const unsigned capacity=piano_video_native_session_limit();
    const unsigned limit=capacity<Client::Live?capacity:Client::Live;
    Session *const live[Client::Live]={c->session,c->second};
    bool free=true;
    if(s)free=retireForNewDecoder(c,s);   // the live decoder whose UUID this request reuses goes first, as before
    else for(Session *old:live){          // so does one the client already gave up whose worker is still closing
      if(free&&old&&old->abandoning)free=retireForNewDecoder(c,old);
    }
    if(free&&liveSessions(c)>=limit)      // at the limit: retire only until one slot is free
      for(Session *old:live){if(!free||liveSessions(c)<limit)break;free=retireForNewDecoder(c,old);}
    if(!free||liveSessions(c)>=limit||(c->encoderSession&&!memcmp(c->encoderSession->uuid,h.uuid,16))||
      !haveCodec||!codecAdmitted(uint32_t(codec))){
      c->recordDecline();
      if(liveSessions(c)){
        // A decoder of this client is still open and the native layer hosts no further session: VideoToolbox takes its next
        // decoder (software VCPHEVC in VTDecoderXPCService) for the VT session it is creating, for that session's whole life.
        // Loud on purpose (row 66 v4): the status and the limit travel with the line, so a software aerial is never silent.
        ++gVt.refusedBusy;gVt.lastRefusedPid=c->pid;
        IOLog("PianoVideoVT state: +dec pid %d refused: the client's decoder is still open (idle %llu ms, pending %u, park-ms %u); "
          "+dec status %d, VideoToolbox selects software for this VT session: the native layer hosts %u decoder session(s) at a time "
          "(two leases and two arenas when the wide reservation is held; each 4K Main10 session is 454 MiB, two are 908 MiB; no further arena)\n",
          c->pid,gVt.lastRefusedIdleMs,gVt.lastRefusedPending,__atomic_load_n(&piano_video_vt_park_ms,__ATOMIC_ACQUIRE),
          kUnsupported,capacity);
      }else ++gVt.refusedOther;
      status(c,h,kUnsupported);
    }else{
      s=new Session();if(s)s->lock=IOLockAlloc();
      if(!s||!s->lock){delete s;c->recordDecline();status(c,h,kNoMemory);}
      else{
        s->selectedCodec=uint32_t(codec);s->client=c;memcpy(s->uuid,h.uuid,16);
        // Row 66: the one client whose every frame must complete inside its DecodeFrame call.
        s->syncCompletion=aerialsClient(c);
        Plist *p=new Plist();
        if(!p){destroy(s);c->recordDecline();status(c,h,kNoMemory);IOLockUnlock(c->lock);return 0;}
        uint8_t b[320];const int key=p->string("VTHostBuildVersion"),value=p->string("PianoVideo native V9 bounded AVC HEVC");const int info=p->dict(&key,&value,1);
        Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",hin"),*p,info);
        const bool sent=send(c,w,b);delete p;
        if(!sent){destroy(s);c->recordDecline();IOLockUnlock(c->lock);return kDecodeError;}
        Session **slot=freeLiveSlot(c);   // null only if the client holds its limit (counted above as a refusal)
        if(!slot){destroy(s);c->recordDecline();status(c,h,kUnsupported);IOLockUnlock(c->lock);return 0;}
        *slot=s;droidvm_vthost_sessions=droidvm_vthost_sessions+1;++gVt.created;s->lastFrameMs=nowMs();
        const unsigned live=liveSessions(c);
        if(live>gVt.liveMax)gVt.liveMax=live;
        if(live>1){
          ++gVt.secondAdmits;
          IOLog("PianoVideoVT row66 v4: +dec pid %d admitted beside a live decoder (live %u, client limit %u, native limit %u): "
            "both decode in hardware, each closes alone\n",c->pid,live,limit,capacity);
        }
        IOLog("PianoVideoVT V9: +dec selected com.unixnu.pianovideo.decoder.%s codec %08x pid %d\n",
          uint32_t(codec)==cc("hvc1")?"hevc":uint32_t(codec)==cc("vp09")?"vp9":uint32_t(codec)==cc("av01")?"av1":"avc",
          uint32_t(codec),c->pid);
        IOLog("PianoVideoVT V6p: session-client per-copy invalidate56 release1 no-address-cache\n");
        IOLog("PianoVideoVT V7e: reply-window4 credits%u software-finish no-EOS\n", pianovideo::stream::Credits);
      }
    }
  }else if(Session *p=owned?nullptr:parkedSession(c,h.uuid)){
    // A parked decoder owns no native session and no worker. Its teardown messages are answered; a picture fails alone
    // (Apple's transport-error completion), which tells the client to make a new decoder.
    unsigned slot=0;parkedSession(c,h.uuid,&slot);
    if(h.type==cc("dfrm")){++gVt.parkedFrames;IOLockUnlock(c->lock);return kBadState;}
    if(h.type==cc("-dec")){c->parked[slot]=nullptr;destroy(p);}
    else if(h.type==cc("dinv")){closeIdle(p);status(c,h,(p->closeError||p->completionError)?kDecodeError:0);}
    else if(h.type==cc("dcan")){uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.s32(cc(",can"),0);send(c,w,b);}
    else if(h.flags&FlagRequest)status(c,h,kBadState);
  }else if(!owned){
    if(h.type==cc("dfrm")){IOLockUnlock(c->lock);return kBadState;} // guest transport-error path retires its frame
    const bool sent=(h.flags&FlagRequest)?status(c,h,kBadState):false;
    if(h.type==cc("dcan"))IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision uuid-session status %d can-absent 1 transport %u\n",h.request,c->pid,kBadState,unsigned(sent));
  }
  else switch(h.type){
    case cc("dsta"):{
      const int rc=start(s,h,m,n);IOLockUnlock(c->lock);return rc;
    }
    case cc("dcan"):{
      contract::FormatReport r;const bool valid=descriptor(c,s->wideHevcAtStart,s->wideAvcAtStart,s->config.hevcHighLevel,h,m,n,r,s->formatScratch);
      IOLockLock(s->lock);const bool active=s->started&&!s->stopping&&!s->admissionDecline;IOLockUnlock(s->lock);
      const bool can=active&&valid&&s->config.same(s->formatScratch);uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.s32(cc(",can"),can?1:0);
      const bool sent=send(c,w,b);
      if(!can || !sent || frameLogging()){
        IOLog("PianoVideoVT V5b: dcan request %llu pid %d active %u decision %s status 0 ,can %u transport %u side-effect-free 1\n",h.request,c->pid,unsigned(active),active?r.decision:"inactive-session",unsigned(can),unsigned(sent));
        IOLog("PianoVideoVT V5a: dcan ,can %u side-effect-free 1\n",unsigned(can));
      }
      break;
    }
    case cc("dsts"):case cc("dtil"):status(c,h,kUnsupported);IOLog("PianoVideoVT V5a: tiles rejected before-DMA 1\n");break;
    case cc("dfrm"):{
      contract::InputReport r;const int error=queue(s,m,n,h.request,r);
      // A rejected request belongs to Apple's immediate error completion path.
      // Returning an error and later sending Demt would complete it twice.
      // AVC-4K.md: the message and sample sizes of a refused frame say whether the guest sends an AU above the 1 MiB bound
      // in one message (the next gap for high-rate 4K IDR pictures). Errors only, so not at the picture rate.
      // The measured-rate transition has its own rate-limited diagnostic.
      if(error && r.decision!=kMeasuredRateDecline){
        if(r.decision&&!strcmp(r.decision,"sample-not-qualified")&&r.bytes>contract::auCapBytes())++gVt.refusedAuCap;
        IOLog("PianoVideoVT AVC-4K: dfrm refused request %llu message-bytes %u sample-bytes %u au-cap %u decision %s status %d\n",
          h.request,n,r.bytes,contract::auCapBytes(),r.decision?r.decision:"-",error);
      }
      if(error){IOLockUnlock(c->lock);return error;}
      auto *f=s->frames.find(uint64_t(r.token));
      const bool synchronous=f->completion.synchronous;
      const bool pace=s->config.hevcHighLevel&&nowUs()<s->hevcPacer.readyUs;
      const bool deferred=synchronous||pace||!s->frames.replyReady()||s->frames.nextAdmission()!=f;
      bool sent=false;
      if(s->pipeline&&!(r.flags&1)&&frameLogging())
        IOLog("PianoVideoVT V9: sync admitted token %llu request %llu ordered callback 1 selector-return 1\n",uint64_t(r.token),h.request);
      if(synchronous){
        if (frameLogging())
          IOLog("PianoVideoVT V9: sync admitted token %llu request %llu worker-ready 1 selector-return 1 deadline-ms 8000\n",uint64_t(r.token),h.request);
      }else if(deferred){
        const unsigned budget=(r.flags&1)?900:unsigned(pianovideo::stream::Completion::SyncDeadlineMs);
        auto &in=s->inputs[unsigned(f-s->frames.frames)];in.reply=h.request;in.deadline=nowMs()+budget;
        if (frameLogging())
          IOLog("PianoVideoVT V7e: admission held token %llu request %llu live %u pending %u deadline-ms %u selector-return 1\n",
          uint64_t(r.token),h.request,s->frames.published(),s->frames.pending,budget);
      }else sent=answerAdmission(s,*f,h.request);
      const bool published=sent&&!s->stopping;
      IOLockUnlock(s->lock);
      if ((!sent && !deferred) || frameLogging())
        IOLog("PianoVideoVT V6: dfrm request %llu token %llu decision %s status %d reply-enqueued %u published %u\n",
        h.request,uint64_t(r.token),r.decision,error,unsigned(sent),unsigned(published));
      if(!deferred&&!sent){IOLockUnlock(c->lock);return kDecodeError;}
      break;
    }
    case cc("dfin"):{
      IOLockLock(s->lock);
      if (s->admissionDecline && !s->frames.pending && !s->emitted.ack.type && !s->invalidating && !s->firstError) {
        IOLockUnlock(s->lock);status(c,h,0);break;
      }
      const auto decision=pianovideo::stream::finishDecision(s->started,s->invalidating,s->firstError!=0,
        s->workerRunning,s->stopping,s->finishWanted);
      const bool schedule=decision==pianovideo::stream::FinishDecision::Schedule;
      if(schedule){s->finishWanted=true;s->finishRequest=h.request;}
      IOLockUnlock(s->lock);
      if(!schedule)status(c,h,decision==pianovideo::stream::FinishDecision::Failed?kDecodeError:kBadState);break;
    }
    case cc("dinv"):{
      IOLockLock(s->lock);
      const bool running=s->workerRunning,duplicate=s->invalidateRequest!=0;
      if(!duplicate){s->invalidating=true;s->stopping=true;if(running){s->invalidateRequest=h.request;s->invalidateDeadline=nowMs()+900;}}
      IOLockUnlock(s->lock);
      // Return selector3 so Apple's send mutex and our user-client lock are
      // free for terminal Demt ACKs. The worker owns the deferred dinv reply.
      if(duplicate)status(c,h,kBadState);
      else if(!running){closeIdle(s);status(c,h,(s->closeError||s->completionError)?kDecodeError:0);}
      break;
    }
    // Row 66 v3: both address the session the message names (s is owned here), never the client's other decoder.
    case cc("-dec"):abandonDecoder(c,s);break;
    case cc("dsup"):properties(c,h,false);break;
    case cc("dcop"):{Param p;char key[96]="";if(param(m,n,cc(",key"),p)&&plistString(p.value,p.size,key,sizeof key)&&!strcmp(key,"UsingHardwareAcceleratedVideoDecoder"))properties(c,h,true,s);else status(c,h,-12900);break;}
    case cc("dset"):case cc("dmul"):status(c,h,-12900);break;
    default:droidvm_vthost_unknown=droidvm_vthost_unknown+1;droidvm_vthost_last_unknown=h.type;if(h.flags&FlagRequest)status(c,h,-12900);break;
  }
  IOLockUnlock(c->lock);return 0;
}
}
