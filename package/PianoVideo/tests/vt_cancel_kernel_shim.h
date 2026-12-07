// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Host substitutes for the kernel APIs used by the *real* VTHost translation
// unit. No alternative worker or cancellation implementation lives in the test.
#pragma once
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
using task_t=void *;
using proc_t=void *;
using IOReturn=int;
using wait_result_t=int;
using thread_t=std::thread *;
constexpr int kIOReturnNotFound=-1,kIOReturnNotPermitted=-2,kIOReturnNoMemory=-3;
constexpr int kIOMapAnywhere=0,kIODirectionInOut=0,kIOExternalMethodArgumentsCurrentVersion=0,KERN_SUCCESS=0,THREAD_UNINT=0;
constexpr int kIOMapReadOnly=1,kIODirectionOut=2;
inline task_t kernel_task=nullptr;
struct IOLock {std::mutex mutex;std::condition_variable cv;};
inline IOLock *IOLockAlloc(){return new IOLock;}
inline void IOLockFree(IOLock *p){delete p;}
inline void IOLockLock(IOLock *p){p->mutex.lock();}
inline void IOLockUnlock(IOLock *p){p->mutex.unlock();}
inline void IOLockWakeup(IOLock *p,void *,bool){p->cv.notify_all();}
inline void IOLockSleep(IOLock *p,void *,int){std::unique_lock<std::mutex> l(p->mutex,std::adopt_lock);p->cv.wait(l);l.release();}
inline thread_local std::function<void()> beforeKernelSleep;
inline std::atomic<uint64_t> testClockMs{0};
inline void IOSleep(unsigned ms){if(beforeKernelSleep)beforeKernelSleep();std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
inline void *IOMalloc(size_t n){return std::malloc(n);}
inline void *IOMallocZero(size_t n){return std::calloc(1,n);}
inline void IOFree(void *p,size_t){std::free(p);}
// Capture off by default (every existing case sees the no-op it was written against). A case that needs to read the
// kernel log points ioLogCapture at its own vector; only the thread that set it captures, and the worker threads do not.
inline thread_local std::vector<std::string> *ioLogCapture=nullptr;
inline thread_local std::vector<std::string> *workerLogCapture=nullptr;
inline void IOLog(const char *fmt,...){
  if(!ioLogCapture)return;
  char line[1024];va_list ap;va_start(ap,fmt);std::vsnprintf(line,sizeof line,fmt,ap);va_end(ap);
  ioLogCapture->emplace_back(line);
}
inline void clock_get_uptime(uint64_t *t){
  const uint64_t ms=testClockMs.load();
  const auto ticks=ms?std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::milliseconds(ms)):
    std::chrono::steady_clock::now().time_since_epoch();
  *t=uint64_t(ticks.count());
}
inline void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::duration(t)).count());}
inline thread_t current_thread(){return nullptr;}
inline void thread_set_thread_name(thread_t,const char *){}
inline void thread_terminate(thread_t){}
inline thread_local std::thread *kernelThreadJoinTarget=nullptr;
inline void thread_deallocate(thread_t t){
  if(kernelThreadJoinTarget)*kernelThreadJoinTarget=std::move(*t);
  else t->detach();
  delete t;
}
inline int kernel_thread_start(void (*f)(void *,wait_result_t),void *p,thread_t *t){auto *log=workerLogCapture;*t=new std::thread([=]{ioLogCapture=log;f(p,0);});return 0;}
inline bool PE_parse_boot_argn(const char *,void *,size_t){return false;}
extern "C" inline int proc_selfpid(){return 1;}
extern "C" inline task_t proc_task(proc_t){return nullptr;}
inline int proc_name(int,void *,int){return 0;}
inline proc_t proc_find(int){return nullptr;}
inline void proc_rele(proc_t){}
// Hashes are diagnostic only. Allow a stub digest when driving wire admission.
inline thread_local bool stubAdmissionHash=false;
inline thread_local unsigned admissionHashCalls=0;
struct SHA256_CTX {};
inline void SHA256_Init(SHA256_CTX *){assert(stubAdmissionHash);++admissionHashCalls;}
inline void SHA256_Update(SHA256_CTX *,const void *data,size_t bytes){assert(stubAdmissionHash&&data&&bytes);}
inline void SHA256_Final(uint8_t *digest,SHA256_CTX *){assert(stubAdmissionHash);std::memset(digest,0,32);}
class OSObject {
  std::atomic<unsigned> refs{1};
public:
  virtual ~OSObject()=default;
  void retain(){++refs;}
  void release(){if(!--refs)delete this;}
};
#define OSSafeReleaseNULL(p) do {if(p){(p)->release();(p)=nullptr;}} while(0)
#define OSDynamicCast(T,p) dynamic_cast<T *>(p)
class OSDictionary:public OSObject {};
class OSString:public OSObject {
public:
  const char *getCStringNoCopy(){return "";}
  unsigned getLength(){return 0;}
};
class OSIterator:public OSObject {public:OSObject *getNextObject(){return nullptr;}};
struct IOExternalMethodArguments {
  unsigned version=0,selector=0,scalarInputCount=0;
  const uint64_t *scalarInput=nullptr;
  const void *structureInput=nullptr;
  void *structureOutput=nullptr;
  size_t structureInputSize=0,structureOutputSize=0;
};
using IOExternalMethodArgumentsOpaque=IOExternalMethodArguments;
class IOUserClient:public OSObject {
public:
  virtual IOReturn callExternalMethod(uint32_t,IOExternalMethodArguments *){std::abort();}
  virtual IOReturn clientClose(){return 0;}
  OSObject *copyProperty(const char *){return nullptr;}
};
class IOUserClient2022:public IOUserClient {
public:virtual IOReturn externalMethod(uint32_t s,IOExternalMethodArgumentsOpaque *a){return callExternalMethod(s,a);}
};
class IOService:public OSObject {
public:
  inline static IOService *matchingService=nullptr;
  static OSDictionary *nameMatching(const char *){return matchingService?new OSDictionary:nullptr;}
  static IOService *waitForMatchingService(OSDictionary *,uint64_t){
    if(matchingService)matchingService->retain();
    return matchingService;
  }
  static IOService *copyMatchingService(OSDictionary *){return nullptr;}
  virtual IOReturn newUserClient(task_t,task_t,unsigned,void *,IOUserClient **){return -1;}
  OSIterator *getClientIterator(){return nullptr;}
  void setProperty(const char *,const char *){}
};
class IOMemoryMap:public OSObject {
  uintptr_t base;
  uint64_t length;
public:
  IOMemoryMap(uintptr_t b,uint64_t n):base(b),length(n){}
  uintptr_t getVirtualAddress(){return base;}
  uint64_t getLength(){return length;}
};
class IOMemoryDescriptor:public OSObject {
  uintptr_t base=0;
  uint64_t length=0;
public:
  inline static bool (*readSource)(uint64_t,uint64_t,task_t)=nullptr;
  inline static bool allowInOut=false;   // direct output: the destination's own memory, never read or mapped by the host model
  inline static unsigned inOut=0;
  static IOMemoryDescriptor *withAddressRange(uint64_t base,uint64_t bytes,int direction,task_t task){
    if(direction==kIODirectionInOut){
      assert(allowInOut&&base&&bytes);++inOut;
      auto *md=new IOMemoryDescriptor;md->base=base;md->length=bytes;return md;
    }
    assert(direction==kIODirectionOut&&readSource);
    if(!readSource(base,bytes,task))return nullptr;
    auto *md=new IOMemoryDescriptor;
    md->base=base;md->length=bytes;
    return md;
  }
  uint64_t getLength()const{return length;}
  int prepare(){assert(base);return 0;}
  int complete(){assert(base);return 0;}
  IOMemoryMap *createMappingInTask(task_t task,uint64_t,int flags,uint64_t=0,uint64_t=0){
    assert(task==kernel_task&&(flags==(kIOMapAnywhere|kIOMapReadOnly)||(allowInOut&&flags==kIOMapAnywhere))&&base);
    return new IOMemoryMap(base,length);
  }
};

// The borrowed kernel surface exposes its backing descriptor.
class IOSubMemoryDescriptor {
public:
  static IOMemoryDescriptor *withSubRange(IOMemoryDescriptor *parent,uint64_t offset,uint64_t length,int direction){
    assert(parent&&offset==0&&length<=parent->getLength()&&direction==kIODirectionInOut);
    parent->retain();return parent;
  }
};

#ifndef PIANO_VIDEO_VT_ENCODER_HOST_TEST
#include "../vt/PianoVideoNative.h"
extern "C" {
// Row 66 v4: the native layer's concurrent-session limit, as piano_video_native_session_limit() answers it in the kext (2 wide).
// A two-session case raises the stub; every other case keeps the narrow-fallback value 1.
inline std::atomic<unsigned> nativeSessionLimit{1};
inline unsigned piano_video_native_session_limit(){return nativeSessionLimit.load();}
inline bool piano_video_native_encoder_enabled(){return false;}
inline bool piano_video_native_encoder_hevc_enabled(){return false;}
inline int piano_video_native_encoder_reserve(uint32_t,uint32_t *){std::abort();}
inline int piano_video_native_encoder_prepare(uint32_t,const pianovideo::enc::Settings *,uint32_t,uint32_t){std::abort();}
inline int piano_video_native_encoder_submit(uint32_t,const uint8_t *,uint32_t,uint64_t,bool){std::abort();}
inline int piano_video_native_encoder_poll(uint32_t){std::abort();}
inline int piano_video_native_encoder_take(uint32_t,uint8_t *,uint32_t,uint32_t *,uint64_t *){std::abort();}
inline int piano_video_native_encoder_drain(uint32_t){std::abort();}
inline int piano_video_native_encoder_drain_status(uint32_t){std::abort();}
inline int piano_video_native_encoder_resume(uint32_t){std::abort();}
inline int piano_video_native_encoder_close(uint32_t){std::abort();}
}
#endif

// EL0 on the Mac cannot clean a DMA cache line. Keep the worker's actual
// row copy and mapping; vt_surface_host independently checks publish ranges.
struct SurfacePublisher {
  void clean(const uint8_t *p,uint64_t bytes){assert(p&&bytes);}
  void finish(){}
};
