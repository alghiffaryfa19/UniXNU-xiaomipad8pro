// SPDX-License-Identifier: GPL-2.0-or-later
// PianoIR's IOUserClient (included by PianoIR.cpp): ONE method, selector 0 (kPianoIrSelectorTransmit), a structure in and out.
// The in is a PianoIrTxIn (the exact size is required: IOConnectCallStructMethod from tooling/native/piano-ir); the out is a
// PianoIrTxOut carrying the errno-style result in err - the kern_return is always kIOReturnSuccess for a well-formed call, the
// transmit's own answer (-EINVAL/-ENODEV/-EPERM/-EBUSY/-ETIMEDOUT/-EIO) is in out.err (documented deviation: the result crosses
// as data, not as an IOReturn). The client is only offered to a task with kIOClientPrivilegeAdministrator (run the tool with
// sudo); any other type gets kIOReturnBadArgument, other selectors kIOReturnUnsupported.
#pragma once
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include "PianoIrMsg.h"

class PianoIR;   // PianoIR.cpp; its transmit(const PianoIrTxIn *, PianoIrTxOut *) -> errno-style int

class PianoIrUc : public IOUserClient {
  OSDeclareDefaultStructors(PianoIrUc)
  PianoIR *fOwner = nullptr;   // retained
  task_t fTask = nullptr;
  uint32_t fType = 0;
  uint64_t fCalls = 0;
  bool fOwnerRetained = false;

 public:
  bool initWithOwner(PianoIR *owner, task_t task, uint32_t type);
  IOReturn clientClose() override;
  void free() override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch, OSObject *target,
                          void *reference) override;
};

OSDefineMetaClassAndStructors(PianoIrUc, IOUserClient)

bool PianoIrUc::initWithOwner(PianoIR *owner, task_t task, uint32_t type)
{
  if (!owner || !IOUserClient::init()) return false;
  owner->retain();
  fOwner = owner;
  fOwnerRetained = true;
  fTask = task;
  fType = type;
  return true;
}

IOReturn PianoIrUc::clientClose()
{
  if (fOwner) fOwner->noteUserClient("closed", fTask, fType, fCalls);
  if (!isInactive()) terminate();
  return kIOReturnSuccess;
}

void PianoIrUc::free()
{
  if (fOwnerRetained) OSSafeReleaseNULL(fOwner);
  else fOwner = nullptr;
  IOUserClient::free();
}

IOReturn PianoIrUc::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *)
{
  if (!fOwner) return kIOReturnNotReady;
  if (!args) return kIOReturnNotReady;
  ++fCalls;
  if (selector != kPianoIrSelectorTransmit) {
    fOwner->noteSelector(selector, args->structureInputSize, args->structureOutputSize, args->scalarInputCount, 0,
                         kIOReturnUnsupported, fCalls);
    return kIOReturnUnsupported;
  }
  // The in must be exactly a PianoIrTxIn: IOConnectCallStructMethod passes it as a pointer when it fits the inline buffer and
  // as an OOL memory descriptor when it does not (4112 bytes is over the inline size); both forms are read here, and a wrong
  // size is refused. Never place PianoIrTxIn (4112 B) on the 16 KiB kernel stack (ANALYSIS-5), and always prepare()/complete()
  // an OOL user-memory descriptor before readBytes()/writeBytes() (matching PianoWifi80211.h).
  struct DescPrep {
    IOMemoryDescriptor *desc = nullptr;
    IODirection dir = kIODirectionNone;
    bool prepared = false;
    explicit DescPrep(IOMemoryDescriptor *d, IODirection direction) : desc(d), dir(direction)
    {
      if (desc && desc->prepare(dir) == kIOReturnSuccess) prepared = true;
    }
    ~DescPrep()
    {
      if (prepared && desc) desc->complete(dir);
    }
    bool ok() const { return !desc || prepared; }
  };
  PianoIrTxIn *stagedIn = nullptr;
  const PianoIrTxIn *in = nullptr;
  if (args->structureInput && args->structureInputSize == sizeof(PianoIrTxIn)) {
    in = static_cast<const PianoIrTxIn *>(args->structureInput);
  } else if (args->structureInputDescriptor && args->structureInputDescriptor->getLength() == sizeof(PianoIrTxIn)) {
    DescPrep inPrep(args->structureInputDescriptor, kIODirectionOut);
    stagedIn = inPrep.ok() ? static_cast<PianoIrTxIn *>(IOMallocData(sizeof(PianoIrTxIn))) : nullptr;
    // readBytes returns the number of bytes copied (the repo convention: NativeUfs.cpp, PianoWifiUcTransport.h): a short
    // read is the failure, a full read is success.
    if (!stagedIn || args->structureInputDescriptor->readBytes(0, stagedIn, sizeof(PianoIrTxIn)) != sizeof(PianoIrTxIn)) {
      if (stagedIn) IOFreeData(stagedIn, sizeof(PianoIrTxIn));
      fOwner->noteSelector(selector, args->structureInputSize, args->structureOutputSize, args->scalarInputCount, 0,
                           kIOReturnBadArgument, fCalls);
      return kIOReturnBadArgument;
    }
    in = stagedIn;
  } else {
    fOwner->noteSelector(selector, args->structureInputSize, args->structureOutputSize, args->scalarInputCount, 0,
                         kIOReturnBadArgument, fCalls);
    return kIOReturnBadArgument;
  }
  PianoIrTxOut out = {};
  const int err = fOwner->transmit(in, &out);
  if (stagedIn) IOFreeData(stagedIn, sizeof(PianoIrTxIn));
  const bool haveOut = args->structureOutput && args->structureOutputSize >= sizeof(PianoIrTxOut);
  const bool haveDesc = args->structureOutputDescriptor &&
                        args->structureOutputDescriptor->getLength() >= sizeof(PianoIrTxOut);
  if (!haveOut && !haveDesc) {
    fOwner->noteSelector(selector, args->structureInputSize, args->structureOutputSize, args->scalarInputCount, 0,
                         kIOReturnBadArgument, fCalls);
    return kIOReturnBadArgument;
  }
  if (haveOut) {
    bcopy(&out, args->structureOutput, sizeof(PianoIrTxOut));
  } else {
    DescPrep outPrep(args->structureOutputDescriptor, kIODirectionIn);
    if (!outPrep.ok() || args->structureOutputDescriptor->writeBytes(0, &out, sizeof(PianoIrTxOut)) != sizeof(PianoIrTxOut)) {
      fOwner->noteSelector(selector, args->structureInputSize, args->structureOutputSize, args->scalarInputCount, err,
                           kIOReturnBadArgument, fCalls);
      return kIOReturnBadArgument;
    }
  }
  fOwner->noteSelector(selector, args->structureInputSize, args->structureOutputSize, args->scalarInputCount, err,
                       kIOReturnSuccess, fCalls);
  return kIOReturnSuccess;   // the result is in out.err (documented deviation, see the header note)
}
