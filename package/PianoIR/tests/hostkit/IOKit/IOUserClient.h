// SPDX-License-Identifier: GPL-2.0-or-later
// Host-test mock of IOUserClient.h: the client surface PianoIrUc.h compiles against (externalMethod's argument
// structure with both the inline and the descriptor form, and IOMemoryDescriptor's byte accessors).
#pragma once
#include <IOKit/IOService.h>

enum : IOReturn {
  kIOReturnSuccess = 0,
  kIOReturnBadArgument = 0x2c7,
  kIOReturnNoMemory = 0x2bc,
  kIOReturnNotPrivileged = 0x2cb,
  kIOReturnNotReady = 0x2ce,
  kIOReturnUnsupported = 0x2c9,
  kIOReturnError = 0x1,
};

#define kIOClientPrivilegeAdministrator 0
typedef IOOptionBits IODirection;

class IOMemoryDescriptor : public OSObject {
 public:
  virtual IOByteCount getLength();
  virtual IOReturn prepare(IODirection forDirection = kIODirectionNone);
  virtual IOReturn complete(IODirection forDirection = kIODirectionNone);
  virtual size_t readBytes(IOByteCount offset, void *bytes, size_t length);
  virtual size_t writeBytes(IOByteCount offset, const void *bytes, size_t length);
};

class IOExternalMethodArguments {
 public:
  uint32_t selector;
  UInt32 scalarInputCount;
  const uint64_t *scalarInput;
  UInt32 structureInputSize;
  const void *structureInput;
  IOMemoryDescriptor *structureInputDescriptor;
  UInt32 scalarOutputCount;
  uint64_t *scalarOutput;
  UInt32 structureOutputSize;
  void *structureOutput;
  IOMemoryDescriptor *structureOutputDescriptor;
};

class IOExternalMethodDispatch;

class IOUserClient : public IOService {
 public:
  virtual IOReturn clientClose();
  virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                  IOExternalMethodDispatch *dispatch, OSObject *target, void *reference);
  static IOReturn clientHasPrivilege(void *task, int privilege);
  virtual bool attach(IOService *provider);
  virtual bool start(IOService *provider) override;
  virtual void detach(IOService *provider);
  virtual void terminate();
  virtual bool isInactive();
  virtual void free() override;
};
