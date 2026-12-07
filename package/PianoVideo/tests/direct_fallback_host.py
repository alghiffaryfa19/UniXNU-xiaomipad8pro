# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Drive the production native arm and release functions with a modeled video bank."""
import os
from pathlib import Path
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1])
source = (video / 'PianoVideo.cpp').read_text()


def section(first, end):
    start = source.index(first)
    return source[start:source.index(end, start)]


unit = build / 'direct_fallback.cpp'
unit.write_text('''
#include "VideoDecodeControls.h"
#include "VideoDirect.h"
#include "VideoStreamState.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianovideo;
using namespace pianovideo::session;
using IOByteCount = uint64_t;
constexpr int kIOReturnSuccess=0, kIOMapAnywhere=0, kIOMemoryMapperNone=0;
#define OSSafeReleaseNULL(p) do { (p)->release(); (p)=nullptr; } while (0)
void *kernel_task=nullptr;
void note(const char *, ...) {}
uint64_t nowUs() { return 1; }
void cleanToPoc(const uint8_t *, uint64_t) {}
void IOFreeData(void *p, size_t) { delete[] static_cast<uint64_t *>(p); }

struct IOMemoryMap {
  uint64_t length;
  uint64_t getLength() { return length; }
  uintptr_t getVirtualAddress() { return 0; }
  void release() { delete this; }
};
struct IOMemoryDescriptor {
  uint64_t page, length;
  unsigned refs=1, wires=0;
  uint64_t getLength() { return length; }
  void retain() { ++refs; }
  void release() { assert(refs>1); --refs; }
  int prepare() { ++wires; return 0; }
  void complete() { assert(wires); --wires; }
  uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *span, int) {
    assert(wires&&offset<length);
    if(span)*span=4096;
    return page+offset;
  }
  IOMemoryMap *createMappingInTask(void *, unsigned, int) { return new IOMemoryMap{length}; }
};

struct KernelHw {
  bool timeout=false;
  uint32_t cb=0x10000;
  void wr(uint64_t addr, uint32_t val) {
    assert(val==0xffffffffu&&(addr==kSmmu+cb+vsmmu::kTlbiAll||addr==kSmmu+cb+vsmmu::kTlbSync));
  }
  uint32_t rd(uint64_t addr) { assert(addr==kSmmu+cb+vsmmu::kTlbStatus);return timeout; }
  void delayUs(unsigned) {}
  void note(const char *, ...) {}
  void cleanToPoc(const uint64_t *, uint64_t) {}
};
template<class Hw> struct Bringup {
  Hw hw;
  WriteLog writes;
  Ops<Hw> ops{hw,writes};
  struct { uint32_t cb() { return 0x10000; } } plan;
  struct { uint64_t *arenaPages=nullptr; } dma;
  Layout layout;
  vsmmu::Tables tables;
};
Bringup<KernelHw> gBringup;
namespace pianovideo {
namespace codec { struct Config {}; }
namespace diagnostic { struct History {}; }
namespace session {
template<class Core> struct SelfTest {
  bool rawStarted=true;
  struct { int error=0; } r;
  struct { unsigned n=2; } psc;
  struct { bool rawHeld[stream::Raws]={}; } ledger;
  unsigned armed=~0u;
  SelfTest(Core &, Layout &) {}
  int fail(int code) { return r.error=code; }
  bool qualificationTrace() const { return false; }
  int armOutput(unsigned i) { armed=i;return 0; }
};
}
}
''' + section('struct DirectTarget {', 'struct NativeOwner {') + '''
struct NativeOwner {
  Bringup<KernelHw> &core;
  Layout &layout;
  decltype(core.dma) &dma;
  SelfTest<Bringup<KernelHw>> tx;
  IOMemoryDescriptor *loans[stream::Raws] = {};
  uint32_t directMode = 0;
  DirectSlots slots;
  DirectTarget targets[DirectSlots::Max];
  IOMemoryDescriptor *uncertainMemory = nullptr;
  int uncertainSlot = -1;
  uint64_t *directPages = nullptr;
  uint32_t directPageCap = 0, plannedStride = 0, plannedScanlines = 0;
  int armed = -1;
  bool armedDirect = false;
  NativeOwner() : core(gBringup), layout(core.layout), dma(core.dma), tx(core,layout) {}
};
''' + section('// machdep.piano_video_direct_state.', '} gDirectStats;') + '''} gDirectStats;
NativeOwner *gNativeOwner[2] = {};
stream::Owner gNativeDecoderState[2];
struct NativeOp { ~NativeOp() {} };
NativeOwner *nativeOwner(uint32_t sid) { return gNativeDecoderState[0].owns(sid) ? gNativeOwner[0] : nullptr; }
''' + section('namespace {\nuint64_t directKey', 'extern "C" void piano_video_direct_report')
    + section('extern "C" int piano_video_native_output_arm', 'extern "C" void piano_video_native_cancel')
    + '''
static void run(bool oldMapping, bool restoreTimeout)
{
  auto &core=gBringup;
  assert(core.layout.init(320,240));
  const auto arenaBytes=core.layout.arenaBytes();
  const unsigned count=vsmmu::sessionTablePages(arenaBytes);
  std::vector<uint64_t> words(count*512), arena(arenaBytes/4096), uc(vsmmu::kUcPages);
  for(unsigned i=0;i<arena.size();++i)arena[i]=0x900000000ull+4096ull*i;
  for(unsigned i=0;i<uc.size();++i)uc[i]=0x8d0000000ull+4096ull*i;
  core.tables={words.data(),0x8e0000000ull,count};
  core.dma.arenaPages=arena.data();
  assert(vsmmu::build(core.tables,uc.data(),unsigned(uc.size()),0x8e1000000ull));
  assert(buildArena(core.tables,core.layout,arena.data(),arenaBytes));
  const auto pristine=words;
  const Buffer &slot0=*core.layout.find(Raw,0),&slot1=*core.layout.find(Raw,1);
  NativeOwner owner;
  gNativeOwner[0]=&owner;gNativeDecoderState[0]={};gDirectStats={};
  uint32_t sid;
  assert(!gNativeDecoderState[0].acquire(&sid));
  const uint64_t bytes=core.layout.rawBytes();
  owner.directMode=2;owner.plannedStride=core.layout.picStride();owner.plannedScanlines=core.layout.picScanlines();
  owner.directPageCap=bytes/4096;owner.directPages=new uint64_t[owner.directPageCap];
  IOMemoryDescriptor old{0xa00000000ull,bytes}, next{0xa10000000ull,bytes}, later{0xa20000000ull,bytes};
  core.hw.timeout=false;
  if(oldMapping){
    assert(!piano_video_native_output_arm(sid,1,&old,41)&&owner.tx.armed==1&&old.wires==1);
    owner.armed=-1; // the worker consumed the first FBD and returned its loan
  }
  core.hw.timeout=true;
  const unsigned previousArm=owner.tx.armed;
  const int failed=piano_video_native_output_arm(sid,2,&next,42);
  assert(failed==kErrSmmu&&owner.tx.r.error==kErrSmmu&&owner.tx.armed==previousArm);
  assert(next.wires==1&&next.refs==2&&old.wires==unsigned(oldMapping));
  assert(vsmmu::walk(core.tables,slot0.iova())==arena[slot0.off/4096]);
  assert(vsmmu::walk(core.tables,slot1.iova())==next.page);
  assert(piano_video_native_output_arm(sid,3,&later,43)==kErrSmmu&&owner.tx.armed==previousArm&&!later.wires);
  assert(next.wires==1&&gDirectStats.tlbFailures==1);
  core.hw.timeout=restoreTimeout;
  const int rc=directRelease(owner); // native close has confirmed the HFI fence
  assert(words==pristine);
  if(restoreTimeout){
    assert(rc==kErrSmmu&&next.wires==1&&old.wires==unsigned(oldMapping));
    assert(gDirectStats.leaked==1&&!gDirectStats.restored);
    // Simulate reboot of the model by confirming the invalidation now.
    core.hw.timeout=false;assert(!directRelease(owner));
  }else assert(!rc&&!gDirectStats.leaked);
  assert(!next.wires&&!old.wires&&next.refs==1&&old.refs==1&&gDirectStats.restored==1);
}

int main()
{
  for(bool oldMapping:{false,true})for(bool restoreTimeout:{false,true})run(oldMapping,restoreTimeout);
  std::puts("direct retarget failure PASS: four install/eviction and restore-timeout combinations");
}
''')
binary = build / 'direct_fallback_host'
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                '-I', str(video), '-I', str(video.parent / 'include'), str(unit), '-o', str(binary)], check=True)
subprocess.run([str(binary)], check=True)
