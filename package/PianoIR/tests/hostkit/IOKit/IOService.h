// SPDX-License-Identifier: GPL-2.0-or-later
// Host-test mock of IOKit/IOService.h: the IOService surface PianoIR.cpp and PianoPowerContract.h compile
// against. Every member is a declaration; the host test TU defines the ones the kext TU calls. The power
// management, matching, notification and interest members exist so the contract header's inline helpers parse.
#pragma once
#include <libkern/c++/OSMetaClass.h>
#include <kern/thread.h>

class IOUserClient;
class OSBoolean;
class OSString;
struct IOPMPowerState;
class IONotifier : public OSObject {
public:
  void remove() {}
};
class IOService;

typedef IOReturn (*IOServiceInterestHandler)(void *target, void *refCon, UInt32 messageType, IOService *provider,
                                             void *argument, vm_size_t argSize);

class IOPlatformExpert : public OSObject {
 public:
  virtual void PMRegisterDevice(IOService *device, IOService *provider);
};

class IOService : public OSObject {
 public:
  virtual bool start(IOService *provider);
  virtual void stop(IOService *provider);
  virtual void free() override;
  virtual IOService *probe(IOService *provider, SInt32 *score);
  virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                 IOUserClient **handler);
  virtual IOReturn setPowerState(unsigned long state, IOService *device);
  virtual void systemWillShutdown(IOOptionBits specifier);

  static OSDictionary *serviceMatching(const char *name);
  static IOService *copyMatchingService(OSDictionary *match);
  static IOService *getPMRootDomain();
  static IONotifier *addMatchingNotification(const void *type, OSDictionary *match,
                                             bool (*handler)(void *target, void *ref, IOService *service,
                                                             IONotifier *notifier),
                                             void *target, void *ref);
  IONotifier *registerInterest(const void *type, IOServiceInterestHandler handler, void *target, void *ref);
  virtual IOReturn callPlatformFunction(const char *functionName, bool waitForFunction, void *param1, void *param2,
                                        void *param3, void *param4);

  void PMinit();
  void PMstop();
  IOReturn registerPowerDriver(IOService *provider, IOPMPowerState *states, unsigned long count);
  IOReturn changePowerStateTo(unsigned long state);
  void registerService();
  bool setProperty(const char *name, unsigned long long value, unsigned int bits);
  bool setProperty(const char *name, const char *value);
  OSBoolean *getProperty(const char *name) const;
  IOService *getProvider() const;
  static IOPlatformExpert *getPlatform();
};

#define gIOPublishNotification ((const void *)1)
#define gIOGeneralInterest ((const void *)2)
