// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of the power-management core: the IOPMPowerState row and the acknowledge value
// PianoPowerContract.h's powerStates()/kAckNow use.
#pragma once
#include <IOKit/IOService.h>

struct IOPMPowerState {
  unsigned long version;
  unsigned long capabilityFlags;
  unsigned long outputPowerCharacter;
  unsigned long inputPowerRequirement;
  unsigned long staticPower;
  unsigned long unbudgetedPower;
  unsigned long powerForState;
  unsigned long powerToAttain;
  unsigned long timeToAttain;
  unsigned long timeToUpper;
  unsigned long lowerPower;
  unsigned long domainFlags;
};

enum : unsigned long {
  kIOPMPowerStateVersion1 = 1,
  kIOPMPowerOn = 0x0000ff01,
  kIOPMDeviceUsable = 0x00008000,
};

enum : IOReturn { kIOPMAckImplied = 0, kIOPMWillAck = 5 };
