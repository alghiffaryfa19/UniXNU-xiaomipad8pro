# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise boot presence, the direct sysctl handler and the prepare latch."""
import os
from pathlib import Path
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1])
tree = Path(sys.argv[2]) if len(sys.argv) > 2 else video
native = (tree / 'PianoVideo.cpp').read_text()
extra = (tree / 'PianoVideoExtraRam.cpp').read_text()


def section(source, first, end):
    start = source.index(first)
    return source[start:source.index(end, start)]


boot_store = next(line for line in native.splitlines() if '__atomic_store_n(&piano_video_direct_mode,' in line)
publish_choice = section(native, '      choice.mode=uint16_t(owner->directMode);', '    }') if 'choice.mode=uint16_t' in native else ''
unit = build / 'direct_mode.cpp'
unit.write_text('''
#if __has_include("VideoDirectMode.h")
#include "VideoDirectMode.h"
#define HAS_DIRECT_CHOICE 1
using namespace pianovideo;
DirectChoice gLastDirectChoice;
#endif
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
struct sysctl_req { const int *newptr; int output=0, error=0; };
struct sysctl_oid {};
bool root=false, hasBootArg=false;
uint32_t bootMode=0;
''' + section(native, 'volatile uint32_t piano_video_direct_mode', ';') + ''';
bool PE_parse_boot_argn(const char *arg, void *value, size_t size) {
  assert(!std::strcmp(arg,"piano-video-direct")&&size==sizeof bootMode);
  if(hasBootArg)std::memcpy(value,&bootMode,size);
  return hasBootArg;
}
int kauth_cred_get() { return 0; }
bool kauth_cred_issuser(int) { return root; }
int sysctl_handle_int(sysctl_oid *,int *value,int,sysctl_req *req) {
  req->output=*value;
  if(req->newptr)*value=*req->newptr;
  return req->error;
}
''' + section(native, 'uint32_t bootArg(', 'void readArgs()') + '''
void loadBootSetting() {
''' + boot_store + '''
}
'''
    + section(extra, 'int directHandler(', 'int directStateHandler(')
    + '''
unsigned prepare(unsigned width,unsigned height,[[maybe_unused]] bool webKit) {
  struct { struct { uint32_t width,height; } s; } config{{width,height}};
  [[maybe_unused]] const auto *format=&config;
  struct { uint32_t directMode; } session{}, *owner=&session;
''' + section(native, '  owner->tx.accessUnit=nullptr;owner->tx.accessUnitBytes=0;\n', '  int rc=0;').split('\n', 1)[1]
    + publish_choice + '''
  return owner->directMode;
}
void expectPrepared(unsigned width,unsigned height,bool webKit,unsigned mode,const char *source) {
  // The parent builds this same probe and fails here for absent + wide.
  assert(prepare(width,height,webKit)==mode);
#ifdef HAS_DIRECT_CHOICE
  DirectChoice last;
  __atomic_load(&gLastDirectChoice,&last,__ATOMIC_ACQUIRE);
  assert(last.mode==mode&&!std::strcmp(last.sourceName(),source));
#else
  (void)source;
#endif
}
int main() {
#ifdef HAS_DIRECT_CHOICE
  assert(!std::strcmp(gLastDirectChoice.sourceName(),"none"));
#endif
  loadBootSetting();
  const auto defaultSetting=piano_video_direct_mode;
  sysctl_req read{};
  assert(!directHandler(nullptr,nullptr,0,&read)&&read.output==0);
  expectPrepared(3840,2160,false,2,"default");
  expectPrepared(4096,1080,false,2,"default");
  expectPrepared(1920,1080,false,0,"default");
  expectPrepared(3840,2160,true,0,"default");
  expectPrepared(1920,1080,true,0,"default");
  expectPrepared(3840,2160,false,2,"default");

  int value=0;
  sysctl_req write{&value};
  assert(directHandler(nullptr,nullptr,0,&write)==EPERM);
  root=true;
  write.error=EFAULT;
  assert(directHandler(nullptr,nullptr,0,&write)==EFAULT&&piano_video_direct_mode==defaultSetting);
  write.error=0;
  assert(!directHandler(nullptr,nullptr,0,&write)&&piano_video_direct_mode==0);
#ifdef HAS_DIRECT_CHOICE
  assert(gLastDirectChoice.mode==2&&gLastDirectChoice.source==DirectChoice::Source::Default);
#endif
  for(value=0;value<=2;++value){
    assert(!directHandler(nullptr,nullptr,0,&write));
    assert(!directHandler(nullptr,nullptr,0,&read)&&read.output==value);
    expectPrepared(3840,2160,false,value,"explicit");
    expectPrepared(1920,1080,true,value,"explicit");
  }
  assert(directHandler(nullptr,nullptr,0,&write)==EINVAL&&piano_video_direct_mode==2);
  value=-1;
  assert(directHandler(nullptr,nullptr,0,&write)==EINVAL&&piano_video_direct_mode==2);
  hasBootArg=true;
  for(bootMode=0;bootMode<=3;++bootMode){
    loadBootSetting();
    expectPrepared(3840,2160,false,bootMode>2?2:bootMode,"explicit");
  }
  std::puts("direct mode PASS: absent vs explicit, dimensions, WebKit, boot clamp, root sysctl and next-prepare latch");
}
''')
binary = build / 'direct_mode_host'
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                '-I', str(tree), str(unit), '-o', str(binary)], check=True)
subprocess.run([str(binary)], check=True)
