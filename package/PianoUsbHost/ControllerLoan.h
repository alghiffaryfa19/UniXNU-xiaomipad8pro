// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang. A loan's budget starts BEFORE changing roles.
#pragma once
#include <stdint.h>
#include "SmmuIdentity.h"
#include "UsbHostHw.h"
namespace pianousbhost {
enum class LoanPhase:uint8_t { idle, starting, host, returning, parked, device, held };
enum class LoanEnd:uint8_t { none, timeout, unplug, role, relay, failure, overcurrent, smmuFault, release, suspend };

struct LoanFaults {
  uint32_t portsc = 0, fsr = 0;
  bool domainUnavailable = false;
};

inline bool loanDomainReady(bool verified, bool requireGadgetLink, bool configured, bool network)
{
  // A diagnostic loan proves the gadget link before interrupting it. A real UFP can arrive after that link has already dropped.
  return verified && (!requireGadgetLink || (configured && network));
}

// Voluntary stops respect open media below this controller. Hardware/role
// faults still revoke immediately, even when a client has media open.
inline bool loanMustDefer(LoanEnd reason, bool mediaOpen)
{
  return mediaOpen && (reason == LoanEnd::timeout || reason == LoanEnd::release || reason == LoanEnd::suspend);
}

struct ControllerLoan {
  LoanPhase phase=LoanPhase::idle;
  uint64_t deadline=0;
  bool diagnostic=false,sawDevice=false,latched=false;
  bool canBegin() const { return !latched && (phase==LoanPhase::idle || phase==LoanPhase::device); }
  bool begin(uint64_t now,uint32_t budgetMs,bool test) {
    if(!budgetMs || budgetMs>3600000 || !canBegin())return false;
    diagnostic=test;deadline=now+budgetMs;sawDevice=false;latched=true;phase=LoanPhase::starting;return true;
  }
  void started() {if(phase==LoanPhase::starting)phase=LoanPhase::host;}
  LoanEnd end(uint64_t now, bool relay, bool connected, bool hostRole, bool devicePresent, bool fault = false,
              bool strict = false, const LoanFaults &live = {}, LoanEnd requested = LoanEnd::none) {
    if(phase!=LoanPhase::starting && phase!=LoanPhase::host)return LoanEnd::none;
    if (strict && (live.portsc & kPortOvercurrent)) return LoanEnd::overcurrent;
    if (strict && (live.fsr & kFsrFaults)) return LoanEnd::smmuFault;
    if (strict && live.domainUnavailable) return LoanEnd::failure;
    if(fault)return LoanEnd::failure;
    if (!relay && (!diagnostic || strict)) return LoanEnd::relay;
    if (!diagnostic || strict) {
      if (!connected) return LoanEnd::unplug;
      if (!hostRole) return LoanEnd::role;
    }
    if (diagnostic) {
      if (devicePresent) sawDevice = true;
      if (sawDevice && !devicePresent) return LoanEnd::unplug;
    }
    return requested != LoanEnd::none ? requested : now >= deadline ? LoanEnd::timeout : LoanEnd::none;
  }
  bool returning() {
    if(phase!=LoanPhase::starting && phase!=LoanPhase::host)return false;
    phase=LoanPhase::returning;return true;
  }
  void deferReturn() { if (phase == LoanPhase::returning) phase = LoanPhase::host; }
  void returned(bool stopped,bool deviceRole,bool reclaimed) {
    phase=stopped&&deviceRole&&reclaimed?LoanPhase::device:LoanPhase::held;deadline=0;
  }
  void parked(bool safe) {
    phase = safe ? LoanPhase::parked : LoanPhase::held;
    deadline = 0;
  }
  void disconnected() {if (phase != LoanPhase::held && phase != LoanPhase::parked) latched = false;}
};
inline const char *loanEndName(LoanEnd e) {
  switch(e) {case LoanEnd::timeout:return "deadline";case LoanEnd::unplug:return "unplug";
    case LoanEnd::role:return "role";case LoanEnd::relay:return "relay";case LoanEnd::failure:return "failure";
    case LoanEnd::release:return "release";case LoanEnd::suspend:return "suspend";
    case LoanEnd::overcurrent:return "overcurrent";case LoanEnd::smmuFault:return "smmu-fault";default:return "none";}
}
} // namespace pianousbhost
