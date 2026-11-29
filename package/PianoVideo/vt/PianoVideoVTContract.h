// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// V5a qualification contract, deliberately narrower than general AVC decoding.
#pragma once
#include "PianoVideoCadence.h"
#include "PianoVideoVTWire.h"
#include "PianoVideoNative.h"
#include "../VideoFixture.h"
#include "PianoVideoCodec.h"
namespace pianovideo { namespace vtcontract {
constexpr uint32_t kMaxAuBytes = 1u << 20;
constexpr uint32_t kMaxAuBytesWide = 4u << 20;   // G16: piano-video-au-4m
// Bound snapshots independently of the native AU limit. Rejected frames still
// need completion; a dfrm error reply alone does not retire a VT frame.
constexpr uint32_t kMaxMessageBytes = 4u << 20;
constexpr uint32_t kMaxSurfaceBytes = 64u << 20; // bounded NV12/P010 task wiring
constexpr uint32_t kParameterBytes = 35; // start4+SPS22+start4+PPS5
constexpr unsigned kMaxSidebandSurfaces = 5;

// G16 (AVC-4K.md section 1.7): piano-video-au-4m (default 0) raises the one-access-unit bound to 4 MiB. Boot-latched in
// PianoVideo.cpp's readArgs, so a session's staging allocation and its free always agree. Defined in vt/PianoVideoVTHost.cpp.
extern "C" volatile uint32_t piano_video_au_4m;
inline uint32_t auCapBytes() { return piano_video_au_4m ? kMaxAuBytesWide : kMaxAuBytes; }

inline bool sendScalars(const uint64_t *input, unsigned inputs, uint64_t *output, unsigned outputs)
{
  return input && inputs >= 1 && inputs <= 1 + kMaxSidebandSurfaces && output && outputs >= 1;
}

inline bool sidebandSurfaces(const uint64_t *slots, unsigned count, bool strictPadding,
                             uint32_t (&ids)[kMaxSidebandSurfaces], unsigned &used)
{
  used = 0;
  if (count > kMaxSidebandSurfaces || (count && !slots)) return false;
  for (; used < count && slots[used]; ++used) {
    if (slots[used] > UINT32_MAX) return false;
    ids[used] = uint32_t(slots[used]);
  }
  if (strictPadding)
    for (unsigned i = used; i < count; ++i)
      if (slots[i]) return false;
  return true;
}

// Same metadata for inventory registration and the global dcap query.
// Apple's profile and level numbers are separate from the HFI enums.
inline int capabilities(vtwire::Plist &p,bool hevc,bool wide = false,bool hevcL61 = false) {
  const int profileValues[]={p.integer(hevc?1:66),p.integer(hevc?2:77),hevc?-1:p.integer(100)};
  const int profiles=p.array(profileValues,hevc?2:3);
  const int keys[]={p.string("VTIsHardwareAccelerated"),p.string("VTMaxDecodeLevel"),p.string("VTMaxPlaybackLevel")};
  const uint32_t level=hevc?codec::hevcMaxLevel(wide,hevcL61):codec::avcMaxLevel(wide);
  const int values[]={p.boolean(true),p.integer(level),p.integer(level)};
  const int support=p.dict(keys,values,3);
  const int perKeys[]={p.string(hevc?"1":"66"),p.string(hevc?"2":"77"),hevc?-1:p.string("100")};
  const int perValues[]={support,support,support};
  const int per=p.dict(perKeys,perValues,hevc?2:3);
  const int rootKeys[]={p.string("VTSupportedProfiles"),p.string("VTPerProfileSupport")};
  const int rootValues[]={profiles,per};return p.dict(rootKeys,rootValues,2);
}
inline int inventoryEntry(vtwire::Plist &p,bool hevc,bool wide = false,bool hevcL61 = false) {
  const int type=p.string(hevc?"hvc1":"avc1");
  const int keys[]={p.string("VTCodecType"),p.string("CMClassImplementationName"),p.string("IsPreferredInternalPlugin"),p.string("VTRating"),p.string("CMClassImplementationID"),p.string("VTDecoderCapabilities")};
  const int values[]={p.array(&type,1),p.string(hevc?"PianoVideo native bounded HEVC Main Main10":"PianoVideo native bounded AVC High"),p.boolean(false),p.integer(400),p.string(hevc?"com.unixnu.pianovideo.decoder.hevc":"com.unixnu.pianovideo.decoder.avc"),capabilities(p,hevc,wide,hevcL61)};
  return p.dict(keys,values,6);
}
// PV JPEG: CMPhoto's hardware JPEG path in a guest (VTParavirtualizedJPEGSession: jcap when the session is created, then jdec/jenc).
// This endpoint has no JPEG codec. A 27.3 host without one answers jcap with ,err -17506 (CMPhoto's status when its hardware JPEG
// codec cannot be opened) and no ,jca capability dictionary; the guest's session create then fails and CMPhoto decodes in software.
// jdec/jenc need a session only a successful jcap creates; they get the same answer. Each request is answered, never dropped.
constexpr int kNoHardwareJpeg = -17506;
inline bool jpegMessage(uint32_t type) {
  return type == vtwire::cc("jcap") || type == vtwire::cc("jdec") || type == vtwire::cc("jenc");
}
inline uint32_t jpegReply(const vtwire::Header &h, uint8_t *out, uint32_t cap) {
  vtwire::Writer w(out, cap);
  w.header(h.type, vtwire::FlagReply, h.uuid, h.request);
  w.s32(vtwire::cc(",err"), kNoHardwareJpeg);
  return w.ok() ? w.size() : 0;
}
inline uint32_t completionInfo(uint32_t flags,bool image,int error) {return (flags&1)|((image&&!error)?0u:2u);}
inline bool atoms(const uint8_t *p, uint32_t n) {
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a;
  unsigned count = 0;
  while (at != end) if (++count > 128 || !vtwire::next(at, end, a)) return false;
  return true;
}
inline bool unique(const uint8_t *p, uint32_t n, uint32_t type, vtwire::Atom &result) {
  if (!atoms(p, n)) return false;
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a; bool found = false;
  while (vtwire::next(at, end, a)) if (a.type == type) {
    if (found) return false;
    found = true; result = a;
  }
  return found;
}
// G16: with piano-video-au-4m a whole AU above 1 MiB already fits this 4 MiB message bound; the sample bound is what gates it.
inline bool message(const uint8_t *p, uint32_t n) {
  if (!p || n < vtwire::HeaderBytes || n > kMaxMessageBytes || !atoms(p, n)) return false;
  const uint8_t *at = p + vtwire::HeaderBytes, *end = p + n;
  vtwire::Atom a;
  while (vtwire::next(at, end, a)) {
    if (a.type != vtwire::cc("para") || a.size < 8) return false;
    const uint8_t *q = p + vtwire::HeaderBytes;
    vtwire::Atom b;
    while (q < at - a.size - 8 && vtwire::next(q, end, b))
      if (vtwire::be32(b.body) == vtwire::be32(a.body)) return false;
  }
  return true;
}
// Read only the bounded slice-header prefix needed for the supported progressive
// Baseline SPS (POC type2). Emulation prevention is skipped without an extra copy.
struct Bits {
  const uint8_t *p; uint32_t n, byte = 0, bit = 0, zeros = 0; bool good = true;
  uint32_t read(unsigned count) {
    uint32_t v = 0;
    for (unsigned i = 0; i < count; ++i) {
      if (!bit && byte < n && zeros >= 2 && p[byte] == 3) { ++byte; zeros = 0; }
      if (byte >= n) { good = false; return 0; }
      v = (v << 1) | ((p[byte] >> (7-bit)) & 1);
      if (++bit == 8) { zeros = p[byte] ? 0 : zeros + 1; ++byte; bit = 0; }
    }
    return v;
  }
  uint32_t ue() {
    unsigned leading = 0;
    while (good && !read(1)) if (++leading > 20) { good = false; return 0; }
    return good ? ((1u << leading) - 1 + read(leading)) : 0;
  }
};
inline bool idr(const uint8_t *p, uint32_t n, uint32_t cap = kMaxAuBytes) {
  if (!p || n < 4 || n > cap - kParameterBytes - 4 || p[0] != 0x65) return false;
  Bits b{p + 1, n - 1};
  const uint32_t first = b.ue(), slice = b.ue(), pps = b.ue();
  const uint32_t frame = b.read(4), id = b.ue();
  // No P/B slices or multiple slices/pictures; one IDR starts the only AU.
  return b.good && first == 0 && (slice == 2 || slice == 7) && pps == 0 && frame == 0 && id <= 65535;
}
inline bool sample(const uint8_t *p, uint32_t n, uint32_t cap = kMaxAuBytes) {
  return p && n >= 8 && n <= cap - kParameterBytes && vtwire::be32(p) == n - 4 && idr(p + 4, n - 4, cap);
}
inline bool normalizedAu(const uint8_t *p, uint32_t n, uint32_t cap = kMaxAuBytes) {
  if (!p || n < kParameterBytes + 8 || n > cap || memcmp(p, session::kAccessUnit, kParameterBytes)) return false;
  const uint8_t start[4] = {0, 0, 0, 1};
  if (memcmp(p + kParameterBytes, start, 4) || !idr(p + kParameterBytes + 4, n - kParameterBytes - 4, cap)) return false;
  // Another Annex-B start code is a second slice/AU or unsupported NAL. Reject
  // forbidden raw 00 00 {00,01,02}; emulation-prevented fixture passes.
  for (uint32_t i = kParameterBytes + 5; i + 2 < n; ++i)
    if (!p[i] && !p[i+1] && p[i+2] < 3) return false;
  return true;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap) {
  if (!sample(p, n, cap) || !out || cap < n + kParameterBytes) return 0;
  memcpy(out, session::kAccessUnit, kParameterBytes);
  vtwire::put32(out + kParameterBytes, 1);
  memcpy(out + kParameterBytes + 4, p + 4, n - 4);
  const uint32_t bytes = n + kParameterBytes;
  return normalizedAu(out, bytes, cap) ? bytes : 0;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const codec::Config &cfg, bool prepend) {
  return codec::normalize(p,n,out,cap,cfg,prepend);
}
// Target version6 indexed keys are stable table positions, confirmed in the
// decoded 27.3 initializer: SampleDescriptionExtensionAtoms=49 (0x1972d1cd8),
// avcC=105 and sinf=109 (0x1972d2038). hvcC=112: array starts
// sp+8 at 0x1972d1a48; hvcC constant 0x1e406ca10 is stored at sp+0x388
// at 0x1972d2090. These are target table positions, not FourCC ordering.
inline bool dictionaryEntry(const uint8_t *p, uint32_t n, uint16_t index, const char *name, vtwire::Atom &out, bool *present = nullptr) {
  if (!atoms(p,n)) return false;
  const uint8_t *at=p,*end=p+n; vtwire::Atom item; bool found=false;
  while (vtwire::next(at,end,item)) {
    if (item.type != vtwire::cc("keyv") || !atoms(item.body,item.size)) return false;
    const uint8_t *q=item.body,*e=q+item.size;vtwire::Atom key,value;
    if (!vtwire::next(q,e,key) || !vtwire::next(q,e,value) || q!=e) return false;
    bool match=false;
    if (key.type==vtwire::cc("idxk")) {
      if (key.size!=2) return false;
      match=(uint32_t(key.body[0])|(uint32_t(key.body[1])<<8))==index;
    } else if (key.type==vtwire::cc("strk")) {
      char text[128];if(!vtwire::plistString(key.body,key.size,text,sizeof text))return false;
      match=!strcmp(text,name);
    } else return false;
    if (match) { if(present)*present=true;if(found)return false;found=true;out=value; }
  }
  return found;
}
inline bool plistData(const uint8_t *p,uint32_t n,const uint8_t *&bytes,uint32_t &count) {
  if (!p || n<41 || memcmp(p,"bplist00",8))return false;
  const uint8_t *t=p+n-32;const unsigned os=t[6];
  if (!os || os>8 || t[7]!=1 || vtwire::be64(t+8)!=1 || vtwire::be64(t+16)!=0)return false;
  const uint64_t table=vtwire::be64(t+24);if(table<9 || table>n-32 || os>n-32-table)return false;
  uint64_t at=0;for(unsigned i=0;i<os;++i)at=(at<<8)|p[table+i];
  if(at<8 || at>=table || (p[at]&0xf0)!=0x40)return false;
  uint64_t length=p[at++]&15;
  if(length==15){if(at>=table || (p[at]&0xf0)!=0x10 || (p[at]&15)>3)return false;
    const unsigned size=1u<<(p[at++]&15);if(size>table-at)return false;
    length=0;for(unsigned i=0;i<size;++i)length=(length<<8)|p[at++];
  }
  if(length>UINT32_MAX || length!=table-at)return false;
  bytes=p+at;count=uint32_t(length);return true;
}
// The vp09 configuration atom's key shape in the SampleDescriptionExtensionAtoms
// dictionary is not pinned (hvcC is idxk 112, avcC 105; vpcC has no pinned index),
// so the vp09 walk accepts the one datv entry whose bplist payload parses as an
// admitted vpcC. The vpcC shape check is tight (12/20 bytes, version, profile
// 0/2 with its tied depth, limited-range 4:2:0 and a defined level), and a second
// parseable entry is refused, so no other configuration atom can be misread.
inline bool vp9Configuration(const uint8_t *p,uint32_t n,codec::Config &incoming,
                             const uint8_t *&bytes,uint32_t &count) {
  if (!atoms(p,n)) return false;
  const uint8_t *at=p,*end=p+n; vtwire::Atom item; bool found=false;
  while (vtwire::next(at,end,item)) {
    if (item.type != vtwire::cc("keyv") || !atoms(item.body,item.size)) return false;
    const uint8_t *q=item.body,*e=q+item.size;vtwire::Atom key,value;
    if (!vtwire::next(q,e,key) || !vtwire::next(q,e,value) || q!=e) return false;
    if (value.type!=vtwire::cc("datv")) continue;
    const uint8_t *raw=nullptr;uint32_t rawBytes=0;
    vp9::Config candidate;
    if (!plistData(value.body,value.size,raw,rawBytes) || !vp9::parseVpcC(raw,rawBytes,candidate)) continue;
    if (found) return false;
    found=true;bytes=raw;count=rawBytes;
  }
  return found && codec::parseVp9(bytes,count,incoming);
}
// The av01 shape of the same walk (the SampleDescriptionExtensionAtoms dictionary carries no
// pinned av1C index either): the one datv entry whose bplist payload parses as an admitted
// av1C (four header bytes, Main 8-bit 4:2:0, level <= 6.1). A second parseable entry is refused.
inline bool av1Configuration(const uint8_t *p,uint32_t n,codec::Config &incoming,
                             const uint8_t *&bytes,uint32_t &count) {
  if (!atoms(p,n)) return false;
  const uint8_t *at=p,*end=p+n; vtwire::Atom item; bool found=false;
  while (vtwire::next(at,end,item)) {
    if (item.type != vtwire::cc("keyv") || !atoms(item.body,item.size)) return false;
    const uint8_t *q=item.body,*e=q+item.size;vtwire::Atom key,value;
    if (!vtwire::next(q,e,key) || !vtwire::next(q,e,value) || q!=e) return false;
    if (value.type!=vtwire::cc("datv")) continue;
    const uint8_t *raw=nullptr;uint32_t rawBytes=0;
    if (!plistData(value.body,value.size,raw,rawBytes) || !codec::parseAv1(raw,rawBytes,incoming)) continue;
    if (found) return false;
    found=true;bytes=raw;count=rawBytes;
  }
  return found;
}
inline bool exceedsWideHevcSize(uint32_t width, uint32_t height) {
  return width && height && !((width | height) & 1) &&
         (width > session::kWideHevcWidth || height > session::kWideHevcHeight);
}
inline bool sampleFormat(const vtwire::Atom &fdsc,const codec::Config &cfg,codec::Config &incoming, bool *overEnvelope = nullptr) {
  using namespace vtwire; Atom media,codec,dimensions,extensions,dictionary,description,configuration;
  auto le32=[](const uint8_t *p){uint32_t v;memcpy(&v,p,4);return v;};
  if (!unique(fdsc.body,fdsc.size,cc("mdia"),media) || media.size!=4 || le32(media.body)!=cc("vide") ||
      !unique(fdsc.body,fdsc.size,cc("codc"),codec) || codec.size!=4 || le32(codec.body)!=cfg.format() ||
      !unique(fdsc.body,fdsc.size,cc("vdim"),dimensions) || dimensions.size!=8 ||
      !unique(fdsc.body,fdsc.size,cc("extn"),extensions) || !unique(extensions.body,extensions.size,cc("dict"),dictionary))return false;
  Atom protection; bool protectedData=false;
  dictionaryEntry(dictionary.body,dictionary.size,101,"CommonEncryptionProtected",protection,&protectedData);
  dictionaryEntry(dictionary.body,dictionary.size,102,"CommonEncryptionTrackEncryptionBox",protection,&protectedData);
  dictionaryEntry(dictionary.body,dictionary.size,103,"CommonEncryptionOriginalFormat",protection,&protectedData);
  if (protectedData || !dictionaryEntry(dictionary.body,dictionary.size,49,"SampleDescriptionExtensionAtoms",description) || description.type!=cc("dict"))return false;
  const uint8_t *p=nullptr;uint32_t n=0;
  if (cfg.isAv1()) {
    if (!av1Configuration(description.body,description.size,incoming,p,n)) return false;
    dictionaryEntry(description.body,description.size,109,"sinf",protection,&protectedData);
    dictionaryEntry(description.body,description.size,105,"avcC",protection,&protectedData);
    dictionaryEntry(description.body,description.size,112,"hvcC",protection,&protectedData);
    dictionaryEntry(description.body,description.size,999,"vpcC",protection,&protectedData);
    if(protectedData)return false;
    incoming.av1.width = cfg.s.width; incoming.av1.height = cfg.s.height;
    incoming.s.codedWidth = cfg.s.width; incoming.s.codedHeight = cfg.s.height;
  } else if (cfg.isVp9()) {
    if (!vp9Configuration(description.body,description.size,incoming,p,n)) return false;
    dictionaryEntry(description.body,description.size,109,"sinf",protection,&protectedData);
    dictionaryEntry(description.body,description.size,105,"avcC",protection,&protectedData);
    dictionaryEntry(description.body,description.size,112,"hvcC",protection,&protectedData);
    if(protectedData)return false;
    incoming.vp9.width = le32(dimensions.body); incoming.vp9.height = le32(dimensions.body+4);
    if (overEnvelope) *overEnvelope = !codec::nativeAdmitted(incoming,true);
  } else {
    if (!dictionaryEntry(description.body,description.size,cfg.isHevc()?112:105,cfg.isHevc()?"hvcC":"avcC",configuration) || configuration.type!=cc("datv"))return false;
    dictionaryEntry(description.body,description.size,109,"sinf",protection,&protectedData);
    dictionaryEntry(description.body,description.size,cfg.isHevc()?105:112,cfg.isHevc()?"avcC":"hvcC",protection,&protectedData);
    if(protectedData)return false;
    if (!plistData(configuration.body,configuration.size,p,n)) return false;
    if (overEnvelope && cfg.isHevc() && exceedsWideHevcSize(le32(dimensions.body),le32(dimensions.body+4))) {
      *overEnvelope = true;
      return false;
    }
    if (!(cfg.isHevc()?codec::parseHevc(p,n,incoming):codec::parseAvc(p,n,incoming,true))) return false;
  }
  const auto width = le32(dimensions.body), height = le32(dimensions.body+4);
  if (width == cfg.s.width && height == cfg.s.height && cfg.same(incoming)) return true;
  if (overEnvelope && cfg.isHevc() && width == incoming.s.width && height == incoming.s.height) {
    codec::Rate rate{};
    *overEnvelope = !codec::allowed(codec::avcHevcAdmission(incoming, true, rate, cfg.hevcHighLevel));
  }
  return false;
}
__attribute__((noinline)) inline bool sampleFormat(const vtwire::Atom &fdsc,const codec::Config &cfg) {
  codec::Config incoming;
  return sampleFormat(fdsc,cfg,incoming);
}
struct InputReport {
  FrameClock clock;
  codec::Rate vp9Duration;
  int64_t token = 0;
  bool hasToken = false, transportReject = false;
  uint32_t flags = 0;
  codec::Picture picture;
  uint32_t parameterType = 0, bytes = 0;
  const uint8_t *data = nullptr;
  const char *decision = "frame-parameter";
  // IINA.md: the caller's sample table carried no size and no timing entries, so Apple's
  // serializer sent neither ssiz nor stia (the FFmpeg/mpv shape). Reported for the host's
  // once-per-session note; the byte-exact rules are unchanged when either atom is present.
  bool sampleTableAbsent = false, overEnvelope = false;
};
inline FrameClock decodeCadenceClock(const codec::Config &cfg, FrameClock media, int64_t arrivalUs) {
  // Slow motion can retain the source's media clock while scheduling fewer
  // decode requests per second. For paced HEVC, report the arrival cadence.
  if (cfg.hevcHighLevel || media.source == FrameClock::None)
    return {FrameClock::Arrival, arrivalUs, 0};
  return media;
}
inline bool inputRequest(const uint8_t *m, uint32_t n, InputReport &r, const codec::Config *cfg = nullptr,
                         codec::Config *scratch = nullptr, uint32_t cap = kMaxAuBytes) {
  r = InputReport{};
  if (!message(m,n) || !(r.hasToken = vtwire::paramS64(m,n,vtwire::cc(",frm"),r.token))) return false;
  vtwire::Param p; vtwire::Atom sbuf,sdat;
  if (cfg) {
    if (!vtwire::param(m,n,vtwire::cc(",frm"),p) || p.type != vtwire::cc("=s64") || p.size != 8) { r.transportReject = true; return false; }
    r.decision = "decode-flags";
    if (!vtwire::param(m,n,vtwire::cc(",dfl"),p) || p.type != vtwire::cc("=u32") || p.size != 4) { r.transportReject = true; return false; }
    r.flags = vtwire::be32(p.value);
    // selector3 only enqueues; a separate worker owns synchronous completion.
    if (r.flags & ~15u) { r.transportReject = true; return false; }
    r.decision = "unsupported-frame-options";
    if (vtwire::param(m,n,vtwire::cc(",fop"),p)) { r.transportReject = true; return false; }
  }
  r.decision = "sample-parameter";
  if (!vtwire::param(m,n,vtwire::cc(",sbf"),p)) return false;
  r.parameterType = p.type;
  if (p.type != vtwire::cc("=sbf")) return false;
  r.decision = "sbuf-layout";
  if (!unique(p.value,p.size,vtwire::cc("sbuf"),sbuf)) return false;
  r.decision = "sdat-layout";
  if (!unique(sbuf.body,sbuf.size,vtwire::cc("sdat"),sdat)) return false;
  r.data = sdat.body; r.bytes = sdat.size; r.decision = "sample-not-qualified";
  if (cfg) {
    r.decision = "sample-metadata";
    vtwire::Atom number, sizes, timing, outputPts, protectedAtom;
    auto le32 = [](const uint8_t *q) { uint32_t v; memcpy(&v,q,4); return v; };
    // Payloads here are memory blocks in the target serializer, unlike BE atoms
    // and PV scalar parameters (decoded 27.3 AppendNumSamples/SizeArray).
    // Apple writes ssiz and stia only when the caller supplied sample-size and sample-timing
    // entries (27.3 serializer, IINA.md §1); FFmpeg/mpv samples carry neither. When absent the
    // sample size is the AU data length (already r.bytes). The optional media clock feeds the wide workload guard.
    const bool sizesPresent = vtwire::find(sbuf.body,sbuf.size,vtwire::cc("ssiz"),sizes);
    const bool timingPresent = vtwire::find(sbuf.body,sbuf.size,vtwire::cc("stia"),timing);
    r.sampleTableAbsent = !sizesPresent && !timingPresent;
    if (!unique(sbuf.body,sbuf.size,vtwire::cc("nsmp"),number) || number.size != 4 || le32(number.body) != 1 ||
        (sizesPresent && (!unique(sbuf.body,sbuf.size,vtwire::cc("ssiz"),sizes) || sizes.size != 4 || le32(sizes.body) != r.bytes)) ||
        (timingPresent && (!unique(sbuf.body,sbuf.size,vtwire::cc("stia"),timing) || timing.size != 72))) return false;
    auto finiteTime = [&](const uint8_t *q, bool required) {
      const uint32_t scale = le32(q+8), flags = le32(q+12);
      if (!required && flags == 0) return true; // explicitly invalid DTS is legal
      return (flags & 1) && !(flags & ~3u) && scale && scale <= 0x7fffffffu;
    };
    if (timingPresent && (!finiteTime(timing.body,false) || !finiteTime(timing.body+24,true) || !finiteTime(timing.body+48,false))) return false;
    // vpcC supplies no rate. A serialized sample may supply an exact
    // CMTime duration even when its clock is synthetic or discontinuous.
    if (cfg->isVp9() && timingPresent && le32(timing.body+12) == 1) {
      int64_t ticks;
      memcpy(&ticks,timing.body,sizeof ticks);
      if (ticks > 0) r.vp9Duration.add(le32(timing.body+8),uint64_t(ticks),"sample-duration");
    }
    const bool hasOutputPts = vtwire::find(sbuf.body,sbuf.size,vtwire::cc("opts"),outputPts);
    if (hasOutputPts &&
        (!unique(sbuf.body,sbuf.size,vtwire::cc("opts"),outputPts) || outputPts.size != 24 || !finiteTime(outputPts.body,true))) return false;
    if (timingPresent && !r.clock.read(timing.body+48,FrameClock::Decode))
      r.clock.read(timing.body+24,FrameClock::Presentation);
    if (r.clock.source == FrameClock::None && hasOutputPts)
      r.clock.read(outputPts.body,FrameClock::OutputPresentation);
    if (vtwire::find(sbuf.body,sbuf.size,vtwire::cc("crpt"),protectedAtom) ||
        vtwire::find(sbuf.body,sbuf.size,vtwire::cc("kdcr"),protectedAtom)) return false;
    r.decision = "sample-format-change";
    vtwire::Atom fdsc;
    if (vtwire::find(sbuf.body,sbuf.size,vtwire::cc("fdsc"),fdsc) &&
        (!unique(sbuf.body,sbuf.size,vtwire::cc("fdsc"),fdsc) ||
         !(scratch ? sampleFormat(fdsc,*cfg,*scratch,&r.overEnvelope) : sampleFormat(fdsc,*cfg))))return false;
    r.decision = "sample-not-qualified";
    if (!codec::accessUnit(r.data,r.bytes,*cfg,&r.picture,cap)) return false;
  } else if (!sample(r.data,r.bytes,cap)) return false;
  r.decision = "accept"; return true;
}
struct FormatReport {
  uint32_t parameterType = 0, bytes = 0, declared = 0, codec = 0, width = 0, height = 0;
  uint32_t extensionBytes = 0, atomBytes = 0, avcBytes = 0;
  codec::Admission admission = codec::Admission::Envelope;
  codec::Rate rate;
  bool terminalZero = false, declinedEnvelope = false;
  const char *decision = "missing-fds";
};
// QuickTime ImageDescription extensions alone may end in a zero u32. The
// native CM bridge includes it in the declared size. Recognize it only at an
// atom boundary and at the exact end; message/sample atoms remain strict.
inline bool imageExtensions(const uint8_t *p, uint32_t n, uint32_t &atomBytes, bool &terminalZero) {
  atomBytes = 0; terminalZero = false;
  if (!p) return false;
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a;
  unsigned count = 0;
  while (at != end) {
    if (end - at == 4 && !vtwire::be32(at)) { terminalZero = true; atomBytes = n - 4; return true; }
    if (++count > 128 || !vtwire::next(at, end, a)) return false;
  }
  atomBytes = n;
  return true;
}
// wide: the HEVC envelope's switch; wideAvc: the AVC one (AVC-4K.md). Each is the wide boot reservation and the caller's policy.
inline bool formatParsed(const vtwire::ImageDescription &d, FormatReport *report, codec::Config &parsed,
                         bool wide, bool wideAvc, bool hevcL61) {
  using namespace vtwire;
  FormatReport local;
  FormatReport &r = report ? *report : local;
  r.codec = d.codec; r.width = d.width; r.height = d.height; r.extensionBytes = d.extensionsSize;
  r.avcBytes = 0;
  r.declinedEnvelope = false;
  r.decision = "extension-layout";
  if (!imageExtensions(d.extensions, d.extensionsSize, r.atomBytes, r.terminalZero)) return false;
  r.decision = "codec";
  const bool hevc=d.codec==cc("hvc1"), vp9=d.codec==cc("vp09"), av1=d.codec==cc("av01");
  if (d.codec != cc("avc1") && !hevc && !vp9 && !av1) return false;
  const bool envelope=(hevc || vp9 || av1) ? wide : wideAvc;
  r.decision = "dimensions";
  // VP9/AV1 have no parameter sets, so their widest syntax bound is the hardware's
  // coded area, not the envelope: the envelope itself is the decline decision below.
  const uint32_t maxWidth=(vp9||av1)?4096u:hevc?3840u:session::kWideAvcWidth,
    maxHeight=(vp9||av1)?2176u:hevc?2160u:session::kWideAvcHeight;
  if (!d.width || !d.height || d.width > maxWidth || d.height > maxHeight || ((d.width | d.height) & 1)) return false;
  r.decision = av1?"av1C-missing-or-duplicate":vp9?"vpcC-missing-or-duplicate":hevc?"hvcC-missing-or-duplicate":"avcC-missing-or-duplicate";
  Atom parameter;
  if (!unique(d.extensions, r.atomBytes, av1?cc("av1C"):vp9?cc("vpcC"):hevc?cc("hvcC"):cc("avcC"), parameter)) return false;
  r.avcBytes = parameter.size;
  r.decision = av1?"av1C-configuration":vp9?"vpcC-configuration":hevc?"hvcC-configuration":"avcC-configuration";
  if (av1) {
    if (!codec::parseAv1(parameter.body,parameter.size,parsed)) return false;
    parsed.av1.width = d.width; parsed.av1.height = d.height;
    parsed.s.width = d.width; parsed.s.height = d.height;
    parsed.s.codedWidth = d.width; parsed.s.codedHeight = d.height;
    parsed.depth = parsed.av1.bitDepth;
  } else if (vp9) {
    if (!codec::parseVp9(parameter.body,parameter.size,parsed)) return false;
    parsed.vp9.width = d.width; parsed.vp9.height = d.height;
    parsed.s.width = d.width; parsed.s.height = d.height;
    parsed.s.codedWidth = d.width; parsed.s.codedHeight = d.height;
    parsed.depth = parsed.vp9.bitDepth;
    parsed.s.level = parsed.vp9.hfiLevel();
  } else if (!(hevc?codec::parseHevc(parameter.body,parameter.size,parsed):codec::parseAvc(parameter.body,parameter.size,parsed,true)) ||
      d.width != parsed.s.width || d.height != parsed.s.height) return false;
  // AVC is parsed to its widest syntax so that a stream outside the envelope in force is reported as such, not as bad syntax.
  r.decision = av1?"av1-native-envelope":vp9?"vp9-native-envelope":hevc?"hevc-native-envelope":"avc-native-envelope";
  if (!av1) {
    r.rate = {};
    r.admission = vp9 ? codec::vp9Admission(parsed.vp9,envelope,r.rate) : codec::avcHevcAdmission(parsed,envelope,r.rate,hevcL61);
    switch (r.admission) {
      case codec::Admission::Timing: r.decision = "coded-rate-unknown"; break;
      case codec::Admission::RateLimit: r.decision = "coded-rate-high"; break;
      case codec::Admission::Level: r.decision = "level-high"; break;
      case codec::Admission::Workload: r.decision = "level-workload"; break;
      default: break;
    }
    if (!codec::allowed(r.admission)) { r.declinedEnvelope = true; return false; }
  } else if (!codec::nativeAdmitted(parsed,envelope)) {
    r.declinedEnvelope = true;
    return false;
  }
  Atom protectedAtom;
  r.decision = "protected-or-codec-mismatch";
  if (find(d.extensions, r.atomBytes, cc("sinf"), protectedAtom) ||
      ((vp9||av1) && (find(d.extensions, r.atomBytes, cc("avcC"), protectedAtom) ||
               find(d.extensions, r.atomBytes, cc("hvcC"), protectedAtom))) ||
      (av1 && find(d.extensions, r.atomBytes, cc("vpcC"), protectedAtom)) ||
      (!(vp9||av1) && find(d.extensions, r.atomBytes, hevc?cc("avcC"):cc("hvcC"), protectedAtom))) return false;
  Atom colr;
  if(find(d.extensions,r.atomBytes,cc("colr"),colr)) {
    if(!unique(d.extensions,r.atomBytes,cc("colr"),colr)||colr.size<10)return false;
    if(vtwire::be32(colr.body)==cc("nclx") && (colr.size!=11 || (colr.body[10]&0x80)))return false;
  }
  parsed.hevcHighLevel = hevc && parsed.s.level > session::kWideHevcLevel;
  r.decision = "accept";
  return true;
}
// Keep the optional result's large parser record off callers that already
// supplied storage. Kernel paths always provide their heap/session object.
__attribute__((noinline)) inline bool formatUnstored(const vtwire::ImageDescription &d,FormatReport *report,
                                                    bool wide,bool wideAvc,bool hevcL61) {
  codec::Config parsed;return formatParsed(d,report,parsed,wide,wideAvc,hevcL61);
}
inline bool format(const vtwire::ImageDescription &d, FormatReport *report = nullptr, codec::Config *config = nullptr,
                   bool wide = false, bool wideAvc = false, bool hevcL61 = false) {
  return config?formatParsed(d,report,*config,wide,wideAvc,hevcL61):formatUnstored(d,report,wide,wideAvc,hevcL61);
}
// Shared by dsta/dcan and by the real CoreMedia serializer host test.
inline bool formatRequest(const uint8_t *m, uint32_t n, FormatReport &r, codec::Config *config = nullptr, bool wide = false,
                          bool wideAvc = false, bool hevcL61 = false) {
  using namespace vtwire;
  r = FormatReport{};
  r.decision = "message-layout";
  if (!message(m, n)) return false;
  Param p;
  r.decision = "missing-fds";
  if (!param(m, n, cc(",fds"), p)) return false;
  r.parameterType = p.type; r.bytes = p.size;
  if (p.size >= 4) r.declared = be32(p.value);
  r.decision = "fds-type";
  if (p.type != cc("=fds")) return false;
  ImageDescription d;
  r.decision = "image-description";
  if (!imageDescription(p.value, p.size, d)) return false;
  r.codec = d.codec; r.width = d.width; r.height = d.height; r.extensionBytes = d.extensionsSize;
  r.decision = "declared-size";
  if (r.declared != p.size) return false;
  return format(d, &r, config, wide, wideAvc, hevcL61);
}
inline bool extent(uint64_t offset, uint64_t stride, uint64_t rows, uint64_t width, uint64_t size) {
  return rows && width && stride >= width && offset <= size && width <= size-offset && rows-1 <= (size-offset-width)/stride;
}
inline bool layout(const native::Layout &l, uint64_t length) {
  const bool hevc=l.codec==vtwire::cc("hvc1"), vp9=l.codec==vtwire::cc("vp09"), av1=l.codec==vtwire::cc("av01"), ten=l.bitdepth==10;
  // The native side only reports admitted geometries; AVC's bounds here are its widest (codec::nativeAdmitted gates them).
  const uint32_t vp9Width=ten?codec::kVp9MaxWidth:codec::kVp9WideWidth;
  const uint32_t vp9Height=ten?codec::kVp9MaxHeight:codec::kVp9WideHeight;
  const uint32_t vp9CodedHeight=ten?codec::kVp9MaxCodedHeight:codec::kVp9WideCodedHeight;
  const uint32_t sampleBytes=ten?2:1,
    maxWidth=av1?codec::kAv1WideWidth:vp9?vp9Width:hevc?3840:session::kWideAvcWidth,
    maxHeight=av1?codec::kAv1WideHeight:vp9?vp9Height:hevc?2160:session::kWideAvcHeight;
  const uint32_t expectedStride=((l.codedWidth*sampleBytes+(ten?255:127))&~(ten?255u:127u));
  return (hevc||vp9||av1||l.codec==vtwire::cc("avc1")) && (!ten||hevc||vp9) && (l.bitdepth==8||ten) &&
    l.width >= 96 && l.height >= 96 && l.width <= maxWidth && l.height <= maxHeight && !((l.width|l.height)&1) &&
    l.codedWidth >= l.width && l.codedWidth <= maxWidth && l.codedHeight >= l.height && l.codedHeight <= (av1?codec::kAv1WideCodedHeight:vp9?vp9CodedHeight:hevc?2176u:session::kWideAvcCodedHeight) &&
    !((l.codedWidth|l.codedHeight|l.cropLeft|l.cropTop)&1) &&
    l.cropLeft <= l.codedWidth-l.width && l.cropTop <= l.codedHeight-l.height &&
    l.stride == expectedStride && l.scanlines == ((l.codedHeight+31)&~31u) &&
    uint64_t(l.yOffset) == uint64_t(l.cropTop)*l.stride+uint64_t(l.cropLeft)*sampleBytes &&
    uint64_t(l.uvOffset) == uint64_t(l.stride)*l.scanlines+uint64_t(l.cropTop/2)*l.stride+uint64_t(l.cropLeft)*sampleBytes &&
    l.bytes <= length && l.bytes <= kMaxSurfaceBytes && l.format == vtwire::cc(ten?"x420":"420v") &&
    !(l.yOffset & (sampleBytes-1)) && !(l.uvOffset & (sampleBytes-1)) &&
    extent(l.yOffset,l.stride,l.height,uint64_t(l.width)*sampleBytes,l.bytes) &&
    extent(l.uvOffset,l.stride,l.height/2,uint64_t(l.width)*sampleBytes,l.bytes) &&
    uint64_t(l.yOffset)+uint64_t(l.height-1)*l.stride+uint64_t(l.width)*sampleBytes <= l.uvOffset;
}
struct Plane { uint64_t width = 0, height = 0, offset = 0, stride = 0; uint32_t nonlinear = 0; };
struct Surface {
  uint64_t base = 0, size = 0; uint32_t id = 0, format = 0, planes = 0; Plane plane[2];
};
inline bool surface(const Surface &s, uint32_t width = 320, uint32_t height = 240, uint32_t format = vtwire::cc("420v")) {
  const bool ten=format==vtwire::cc("x420");const uint64_t rowBytes=uint64_t(width)*(ten?2:1);
  return (ten||format==vtwire::cc("420v")) && width >= 96 && height >= 96 && width <= (ten?3840u:session::kWideAvcWidth) &&
    height <= 2160 && !((width|height)&1) &&
    s.base && s.size && s.size <= kMaxSurfaceBytes && s.base <= UINT64_MAX-s.size && s.format == format && s.planes == 2 &&
    s.plane[0].width == width && s.plane[0].height == height && s.plane[1].width == width/2 && s.plane[1].height == height/2 &&
    !s.plane[0].nonlinear && !s.plane[1].nonlinear &&
    !(s.plane[0].offset&(ten?1u:0u)) && !(s.plane[1].offset&(ten?1u:0u)) &&
    !(s.plane[0].stride&(ten?1u:0u)) && !(s.plane[1].stride&(ten?1u:0u)) &&
    extent(s.plane[0].offset,s.plane[0].stride,height,rowBytes,s.size) && extent(s.plane[1].offset,s.plane[1].stride,height/2,rowBytes,s.size) &&
    s.plane[1].offset >= s.plane[0].offset + uint64_t(height-1)*s.plane[0].stride + rowBytes;
}
// Native 27.3 IOSurface lookup lock result. Plane+0x6c is a byte:
// IOSurfaceClientGetBytesPerRowOfPlane 0x1876b7978 uses ldrb, as does
// GetBaseAddressOfPlane 0x1876b7c2c. Neighbouring bytes are not this flag.
inline bool surfaceResult(const uint8_t *b, uint32_t n, uint32_t id, Surface &v, uint32_t width = 320, uint32_t height = 240, uint32_t format = vtwire::cc("420v")) {
  if (!b || n != 0xc68) return false;
  auto u64 = [&](uint32_t at) { uint64_t x; memcpy(&x,b+at,8); return x; };
  auto u32 = [&](uint32_t at) { uint32_t x; memcpy(&x,b+at,4); return x; };
  v.base=u64(0); v.id=u32(0x18); v.size=u64(0x20); v.format=u32(0x48); v.planes=u32(0x58);
  for (unsigned p=0;p<2;++p) {
    const uint32_t at=0x88+p*0x98;
    v.plane[p]={u64(at),u64(at+8),u64(at+0x18),u64(at+0x20),b[at+0x6c]};
  }
  return v.id==id && surface(v,width,height,format);
}
// All calls under the session lock. Invalid input does not consume the one-AU
// budget. Cancellation suppresses success, settles an accepted frame once.
struct RejectedFrame { int64_t token = 0; int error = 0; };
// Independent of the single accepted AU. A full queue fails the transport, so
// the guest's send-error path completes its frame without losing a token.
struct RejectedFrames {
  static constexpr unsigned Capacity = 8;
  RejectedFrame frames[Capacity];
  unsigned head = 0, count = 0;
  bool push(int64_t token, int error) {
    if (!error || count == Capacity) return false;
    frames[(head + count) % Capacity] = {token,error}; ++count; return true;
  }
  bool pop(RejectedFrame &frame) {
    if (!count) return false;
    frame = frames[head]; head = (head + 1) % Capacity; --count; return true;
  }
};
struct State {
  bool started = false, accepted = false, completed = false, terminal = false, cancelled = false;
  bool accept() { if (!started || accepted || terminal || cancelled) return false; accepted = true; return true; }
  bool complete() { if (!accepted || completed) return false; completed = true; return true; }
  bool success() const { return accepted && !completed && !cancelled; }
  // VT's WaitForAsynchronousFrames calls FinishDelayedFrames even after a
  // rejected sample. No native input means nothing to drain or terminate.
  void finish() { if (accepted) terminal = true; }
  void cancel() { cancelled = terminal = true; }
};
} }
