// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared 27.3 sample and in-band format fixtures.
#pragma once
#include "PianoVideoVTWire.h"
#include <cassert>
#include <vector>
namespace vtfixture {
inline void appendAtom(std::vector<uint8_t> &out,uint32_t kind,const void *p,uint32_t n) {
  const auto at=out.size();out.resize(at+8+n);vtwire::put32(out.data()+at,8+n);vtwire::put32(out.data()+at+4,kind);if(n)memcpy(out.data()+at+8,p,n);
}
// tableMask: bit0 appends ssiz, bit1 appends stia (3 is the QuickTime/AVFoundation shape,
// 0 is FFmpeg/mpv's: 0 size and 0 timing entries, IINA.md). duplicate repeats each emitted
// sample-table atom; the byte-exact checks must still refuse a duplicate.
inline std::vector<uint8_t> frameRequest(const std::vector<uint8_t> &sample,uint32_t flags=1,unsigned count=1,unsigned sizeDelta=0,unsigned timingBytes=72,const std::vector<uint8_t> *format=nullptr,unsigned tableMask=3,bool duplicate=false) {
  using namespace vtwire;
  uint8_t uuid[16]={},head[256]={};Writer w(head,sizeof head);w.header(cc("dfrm"),FlagRequest,uuid,23);w.s64(cc(",frm"),124);w.u32(cc(",dfl"),flags);
  std::vector<uint8_t> body;uint32_t bytes=uint32_t(sample.size())+sizeDelta;uint8_t timing[80]={};
  uint32_t scale=90000,valid=1;memcpy(timing+24+8,&scale,4);memcpy(timing+24+12,&valid,4);
  const int64_t pts=-45000,dts=-90000,epoch=7;
  memcpy(timing+24,&pts,8);memcpy(timing+40,&epoch,8);
  if(tableMask&8){memcpy(timing+48,&dts,8);memcpy(timing+56,&scale,4);memcpy(timing+60,&valid,4);memcpy(timing+64,&epoch,8);}
  if(tableMask&4)appendAtom(body,cc("opts"),timing+24,24);
  appendAtom(body,cc("nsmp"),&count,4);
  if(tableMask&1){appendAtom(body,cc("ssiz"),&bytes,4);if(duplicate)appendAtom(body,cc("ssiz"),&bytes,4);}
  if(tableMask&2){appendAtom(body,cc("stia"),timing,timingBytes);if(duplicate)appendAtom(body,cc("stia"),timing,timingBytes);}
  if(format)appendAtom(body,cc("fdsc"),format->data(),uint32_t(format->size()));appendAtom(body,cc("sdat"),sample.data(),uint32_t(sample.size()));
  std::vector<uint8_t> sbuf;appendAtom(sbuf,cc("sbuf"),body.data(),uint32_t(body.size()));
  std::vector<uint8_t> request(head,head+w.size());const auto at=request.size();request.resize(at+16+sbuf.size());
  put32(request.data()+at,uint32_t(16+sbuf.size()));put32(request.data()+at+4,cc("para"));put32(request.data()+at+8,cc(",sbf"));put32(request.data()+at+12,cc("=sbf"));memcpy(request.data()+at+16,sbuf.data(),sbuf.size());return request;
}
inline std::vector<uint8_t> entry(unsigned key,uint32_t type,const std::vector<uint8_t> &value) {
  std::vector<uint8_t> body;uint8_t idx[2]={uint8_t(key),uint8_t(key>>8)};
  appendAtom(body,vtwire::cc("idxk"),idx,2);appendAtom(body,type,value.data(),uint32_t(value.size()));
  std::vector<uint8_t> out;appendAtom(out,vtwire::cc("keyv"),body.data(),uint32_t(body.size()));return out;
}
inline std::vector<uint8_t> sampleFormatBody(const std::vector<uint8_t> &conf,bool protection=false,bool duplicate=false,uint32_t codecType=vtwire::cc("avc1"),uint32_t width=320,uint32_t height=240,bool stringKey=false) {
  using namespace vtwire;uint8_t plist[4096];Plist pl;int top=pl.data(conf.data(),uint32_t(conf.size()));unsigned n=pl.write(top,plist,sizeof plist);assert(n);
  auto e=entry(codecType==cc("hvc1")?112:105,cc("datv"),{plist,plist+n});
  if(stringKey){
    Plist key;uint8_t name[128];const unsigned bytes=key.write(key.string(codecType==cc("hvc1")?"hvcC":"avcC"),name,sizeof name);
    std::vector<uint8_t> body;appendAtom(body,cc("strk"),name,bytes);appendAtom(body,cc("datv"),plist,n);
    e.clear();appendAtom(e,cc("keyv"),body.data(),uint32_t(body.size()));
  }
  auto descriptions=e;if(duplicate)descriptions.insert(descriptions.end(),e.begin(),e.end());
  if(protection){auto sinf=entry(109,cc("datv"),{plist,plist+n});descriptions.insert(descriptions.end(),sinf.begin(),sinf.end());}
  auto dict=entry(49,cc("dict"),descriptions);std::vector<uint8_t> extn;appendAtom(extn,cc("dict"),dict.data(),uint32_t(dict.size()));
  std::vector<uint8_t> fdsc;uint32_t media=cc("vide"),codec=codecType,dims[2]={width,height};
  appendAtom(fdsc,cc("mdia"),&media,4);appendAtom(fdsc,cc("codc"),&codec,4);appendAtom(fdsc,cc("vdim"),dims,8);appendAtom(fdsc,cc("extn"),extn.data(),uint32_t(extn.size()));return fdsc;
}
} // namespace vtfixture
