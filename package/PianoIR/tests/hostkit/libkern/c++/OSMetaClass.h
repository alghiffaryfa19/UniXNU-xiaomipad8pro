// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of libkern's OSMetaClass core: OSObject with a plain refcount, and the declare/define macros
// reduced to the constructors the macros produce on the device. No meta classes, no registry.
#pragma once
#include <stddef.h>

typedef uint32_t UInt32;
typedef uint64_t UInt64;
typedef int32_t SInt32;
typedef uint64_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef int IOReturn;
typedef size_t vm_size_t;

class OSObject {
 public:
  virtual ~OSObject() = default;
  void retain() { ++refs_; }
  void release() { if (--refs_ == 0) delete this; }
  virtual bool init() { return true; }
  virtual void free() {}

 protected:
  OSObject() = default;

 private:
  unsigned refs_ = 1;
};

class OSMetaClassBase : public OSObject {};
class OSDictionary : public OSObject {};

#define OSDeclareDefaultStructors(className) \
 public:                                     \
  className();                               \
  ~className() override;                     \
                                             \
 private:

#define OSDefineMetaClassAndStructors(className, superClass) \
  className::className() : superClass() {}                   \
  className::~className() {}

#define OSTypeAlloc(className) (new className)
#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
#define OSSafeReleaseNULL(object) \
  do {                            \
    if (object) (object)->release(); \
    (object) = nullptr;             \
  } while (0)
