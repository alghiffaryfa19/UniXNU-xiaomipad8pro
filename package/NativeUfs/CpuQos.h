// SPDX-License-Identifier: BSD-2-Clause-Patent
// CpuQos.h: an Android-style CPU latency hold while NativeUfs waits for commands (UniXNU-piano 2026-11-29, ufs-qos; written for
// UniXNU-piano: Linux's ufs-qcom votes a CPU latency QoS while requests are in flight; nothing is taken from its code).
//
// With completion by interrupt a waiting thread sleeps, and its CPU (and CPU 0, which takes the controller's interrupt) may enter an
// idle state whose exit costs more than the command: on this tablet `ret` (piano-cpuidle=1) exits in 129 us. The tablet's bench of
// 2026-11-29 (spin 0, depth 31): machdep.piano_cpuidle_level 1 -> 0 took 4 KiB QD1 reads from 7765 to 11644 IOPS and QD8 from 57609
// to 74282. The hold does the same only while there is I/O: from the first wait until the waits have stopped for `linger`, every CPU
// that goes idle takes no state slower than `limitUs` to leave (the kernel's piano_cpuidle_latency_hold, k27 0061; any limit below
// ret's 129 us leaves WFI). Released by a timer `linger` after the last wait ended, at a system sleep, and when switched off.
//
// Port:  uint64_t now(); uint64_t ticks(uint32_t us);
//        int hold(uint32_t limitUs) (-1: none); void release(int handle); bool wanted() (the completion waits can sleep now);
//        void arm(uint64_t delayTicks) (the release timer: calls ufsQosTimer once after the delay); void lock(); void unlock();
#pragma once
#include <stdint.h>

struct UfsQos {
  uint32_t limitUs = 0;          // 0: off
  uint32_t lingerUs = 10000;
  // UniXNU-piano 2026-11-29 (ufs-ahit): the auto-hibernate idle time when it is shorter (0 none). Past it the link is in Hibern8 and
  // the next command pays the controller's exit (hundreds of us) whatever the CPUs do, so holding them in WFI longer buys nothing.
  uint32_t lingerCapUs = 0;
  uint32_t waits = 0;            // waits in progress
  uint64_t lastIdle = 0;         // when the waits went to zero
  int handle = -1;
  bool armed = false;
  uint64_t holds = 0, releases = 0, heldTicks = 0, since = 0;
};

static inline uint32_t ufsQosLinger (const UfsQos &q)
{
  const uint32_t linger = __atomic_load_n (&q.lingerUs, __ATOMIC_RELAXED), cap = __atomic_load_n (&q.lingerCapUs, __ATOMIC_RELAXED);
  return cap && cap < linger ? cap : linger;
}

// Under port.lock(): take the hold if it is wanted and not held.
template <class Port>
static void ufsQosTake (Port &port, UfsQos &q)
{
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 || !q.limitUs || !port.wanted ()) return;
  const int h = port.hold (q.limitUs);
  if (h < 0) return;
  __atomic_store_n (&q.handle, h, __ATOMIC_SEQ_CST);
  ++q.holds;
  q.since = port.now ();
}

// Under port.lock(): give it back.
template <class Port>
static void ufsQosGive (Port &port, UfsQos &q)
{
  const int h = __atomic_load_n (&q.handle, __ATOMIC_SEQ_CST);
  if (h < 0) return;
  __atomic_store_n (&q.handle, -1, __ATOMIC_SEQ_CST);
  port.release (h);
  ++q.releases;
  q.heldTicks += port.now () - q.since;
}

// A wait begins (any thread). The fast path is one atomic add and one load.
template <class Port>
static void ufsQosBegin (Port &port, UfsQos &q)
{
  __atomic_add_fetch (&q.waits, 1U, __ATOMIC_SEQ_CST);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 || !__atomic_load_n (&q.limitUs, __ATOMIC_RELAXED)) return;
  port.lock ();
  ufsQosTake (port, q);
  port.unlock ();
}

// A wait ended: the last one starts the linger (one timer at a time; the timer re-arms itself while waits keep coming).
template <class Port>
static void ufsQosEnd (Port &port, UfsQos &q)
{
  if (__atomic_sub_fetch (&q.waits, 1U, __ATOMIC_SEQ_CST)) return;
  __atomic_store_n (&q.lastIdle, port.now (), __ATOMIC_SEQ_CST);
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) < 0) return;
  if (!__atomic_exchange_n (&q.armed, true, __ATOMIC_SEQ_CST)) port.arm (port.ticks (ufsQosLinger (q)));
}

// The timer: release once no wait has run for `linger`; else look again when it would be due. A wait that began while the hold was
// being released takes it again here (it saw the hold still held on its fast path).
template <class Port>
static void ufsQosTimer (Port &port, UfsQos &q)
{
  port.lock ();
  __atomic_store_n (&q.armed, false, __ATOMIC_SEQ_CST);
  const uint64_t now = port.now (), linger = port.ticks (ufsQosLinger (q));
  if (__atomic_load_n (&q.handle, __ATOMIC_SEQ_CST) >= 0 && !__atomic_load_n (&q.waits, __ATOMIC_SEQ_CST)) {
    const uint64_t idle = __atomic_load_n (&q.lastIdle, __ATOMIC_SEQ_CST);
    if (now - idle >= linger) {
      ufsQosGive (port, q);
      if (__atomic_load_n (&q.waits, __ATOMIC_SEQ_CST)) ufsQosTake (port, q);
    } else {
      __atomic_store_n (&q.armed, true, __ATOMIC_SEQ_CST);
      port.arm (idle + linger - now);
    }
  }
  port.unlock ();
}

// The live switch (limit 0: off now), a system sleep (release now; the next wait takes it again).
template <class Port>
static void ufsQosSet (Port &port, UfsQos &q, uint32_t limitUs, uint32_t lingerUs)
{
  port.lock ();
  ufsQosGive (port, q);
  __atomic_store_n (&q.limitUs, limitUs, __ATOMIC_RELAXED);
  if (lingerUs) __atomic_store_n (&q.lingerUs, lingerUs, __ATOMIC_RELAXED);
  if (__atomic_load_n (&q.waits, __ATOMIC_SEQ_CST)) ufsQosTake (port, q);
  port.unlock ();
}
template <class Port>
static void ufsQosQuiesce (Port &port, UfsQos &q)
{
  port.lock ();
  ufsQosGive (port, q);
  port.unlock ();
}
