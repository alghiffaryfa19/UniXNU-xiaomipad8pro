# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the registered decoder controls with a host stand-in for XNU's sysctl ABI."""
import os
from pathlib import Path
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1])
source = (video / 'PianoVideoExtraRam.cpp').read_text()


def section(first, end):
    start = source.index(first)
    return source[start:source.index(end, start)]


unit = build / 'decode_controls.cpp'
unit.write_text('''
#define KERNEL 1
#include "VideoDecodeControls.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
struct sysctl_req { int *newptr; int output, error; };
struct sysctl_oid { const char *name; int (*handler)(sysctl_oid *,void *,int,sysctl_req *); };
static bool root = false;
int kauth_cred_get(){return 0;}
bool kauth_cred_issuser(int){return root;}
int sysctl_handle_int(sysctl_oid *,int *value,int,sysctl_req *req){
  req->output=*value;
  if(req->newptr)*value=*req->newptr;
  return req->error;
}
constexpr int CTLTYPE_INT=1, CTLFLAG_RW=2, CTLTYPE_STRING=4, CTLFLAG_RD=8;
sysctl_oid gLatencyOid;
void piano_video_latency_report(char *out,unsigned long size){std::snprintf(out,size,"timing");}
int SYSCTL_OUT(sysctl_req *req,const char *out,unsigned long size){
  assert(size==7 && !std::strcmp(out,"timing"));return req->error;
}
void directOid(sysctl_oid &oid,const char *name,int flags,const char *fmt,const char *,decltype(oid.handler) handler){
  if(&oid==&gLatencyOid) assert(flags==(CTLTYPE_STRING|CTLFLAG_RD) && !std::strcmp(fmt,"A"));
  else assert(flags==(CTLTYPE_INT|CTLFLAG_RW) && !std::strcmp(fmt,"I"));
  oid={name,handler};
}
''' + section('namespace pianovideo {', '// constinit')
    + section('struct sysctl_oid gDecodeStageOid', 'int avcWideHandler')
    + section('int latencyHandler(', 'int vtStateHandler(')
    + '\nint main(){\n' + section('  directOid(gDecodeStageOid', '  directOid(gVtPipelineOid')
    + section('    directOid(gLatencyOid', '    directOid(gVtTimingOid') + '''
  assert(!std::strcmp(gDecodeStageOid.name,"piano_video_stage"));
  assert(!std::strcmp(gDecodeQuietOid.name,"piano_video_quiet"));
  assert(!std::strcmp(gDecodeStageFlagsOid.name,"piano_video_stage_linuxflags"));
  assert(!std::strcmp(gDecodeWideOid.name,"piano_video_wide_decode"));
  sysctl_oid *controls[]={&gDecodeStageOid,&gDecodeQuietOid,&gDecodeStageFlagsOid,&gDecodeWideOid};
  for (int i=0;i<4;++i) {
    auto &oid=*controls[i];
    int maximum=i?1:2, value=maximum;
    sysctl_req read{}, write{&value,0,0};
    root=false;
    assert(!oid.handler(&oid,nullptr,0,&read) && read.output==(i==1 || i==3));
    assert(oid.handler(&oid,nullptr,0,&write)==EPERM);
    root=true;
    for(value=0;value<=maximum;++value){
      assert(!oid.handler(&oid,nullptr,0,&write));
      assert(!oid.handler(&oid,nullptr,0,&read) && read.output==value);
    }
    assert(oid.handler(&oid,nullptr,0,&write)==EINVAL);
    value=-1;assert(oid.handler(&oid,nullptr,0,&write)==EINVAL);
    value=0;write.error=EFAULT;assert(oid.handler(&oid,nullptr,0,&write)==EFAULT);
    assert(!oid.handler(&oid,nullptr,0,&read) && read.output==maximum);
  }
  assert(!std::strcmp(gLatencyOid.name,"piano_video_timing"));
  sysctl_req read{};int value=1;sysctl_req write{&value,0,0};
  root=false;assert(gLatencyOid.handler(&gLatencyOid,nullptr,0,&read)==EPERM);
  root=true;assert(!gLatencyOid.handler(&gLatencyOid,nullptr,0,&read));
  assert(gLatencyOid.handler(&gLatencyOid,nullptr,0,&write)==EPERM);
  read.error=EFAULT;assert(gLatencyOid.handler(&gLatencyOid,nullptr,0,&read)==EFAULT);
  std::puts("decode sysctls PASS: four controls and root-only read-only latency text, defaults, bounds and copy errors");
}
''')
binary = build / 'decode_controls_host'
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                '-I', str(video), str(unit), '-o', str(binary)], check=True)
subprocess.run([str(binary)], check=True)
