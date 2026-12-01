// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpStream.h"

namespace pianodp {

class StreamSession {
 public:
  // Assign and clear only with the previous DPU lease fully drained. The
  // lock-free query may overlap revocation, with the ticket still alive.
  void begin(const DpTrainingTicket &ticket)
  {
    ticket_ = ticket;
    generation_ = ++last_;
    __atomic_store_n(&visible_, true, __ATOMIC_RELEASE);
  }

  void revoke() { __atomic_store_n(&visible_, false, __ATOMIC_RELEASE); }

  void drained() { generation_ = 0; }

  uint64_t generation() const { return generation_; }

  bool current(uint64_t generation) const
  {
    return __atomic_load_n(&visible_, __ATOMIC_ACQUIRE) &&
           generation && generation == generation_ && ticket_.current();
  }

 private:
  DpTrainingTicket ticket_{};
  uint64_t generation_ = 0, last_ = 0;
  bool visible_ = false;
};

} // namespace pianodp
