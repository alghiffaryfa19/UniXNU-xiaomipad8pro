// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PianoVideo's HFI waits on the IRIS A2H interrupt (event audit #32): SPI 174 / GIC INTID 206 (VideoHw.h kIrisSpi,
// level high; Linux iris_probe.c:305-315 requests that line and iris_hfi_queue.c:120 services it). The kernel's Hw
// (PianoVideo.cpp) owns the attach, the A2H clear (write-to-clear kCpuCsA2hSoftIntClr), PianoIrq.h's SpiLine storm
// guard and MissGuard and the wake word - the DpuFlip.cpp pattern. This portable layer only asks its Hw for the
// word: videoIrqGen/videoIrqWait/videoIrqWatchdog/videoIrqMiss are an optional duck-typed set, detected here once
// per instantiation. Hw models without the set (the bring-up ladder, the scripted peers) keep the exact polled
// path: every fallback is one sleepMs(1) step, and the wait's own deadline stays the bound. No standard-library
// headers: the kernel's kext compile has none.
#pragma once
#include <stdint.h>

namespace pianovideo {
namespace vidirq {

template <bool C> struct Tag {};
template <class T> T &declared();   // never defined: only decltype sees it

template <class Hw>
struct Capable {
  template <class T>
  static auto test(int) -> decltype(uint32_t(declared<T &>().videoIrqGen()),
                                    bool(declared<T &>().videoIrqWait(uint32_t(), uint32_t())),
                                    uint32_t(declared<T &>().videoIrqWatchdog()),
                                    void(declared<T &>().videoIrqMiss()), char());
  template <class> static short test(...);
  static constexpr bool value = sizeof(test<Hw>(0)) == sizeof(char);
};

// The ISR's generation: arm before a pump, so a kick that lands during it ends the next wait immediately.
template <class Hw> uint32_t gen(Hw &hw, Tag<true>) { return hw.videoIrqGen(); }
template <class Hw> uint32_t gen(Hw &, Tag<false>) { return 0; }
template <class Hw> uint32_t gen(Hw &hw) { return gen(hw, Tag<Capable<Hw>::value>()); }

// One bounded wait step for the HFI answer: woken by the IRIS A2H handler or a wire kick, else one sleep of the
// whole remaining budget on a live line. Not wake-capable or the line retired (storm guard, misses,
// piano-video-irq=0): the polled path, exactly one sleepMs(1) per step. True when the word moved since `seen`.
template <class Hw> bool wait(Hw &hw, uint32_t seen, uint32_t ms, Tag<true>) { return hw.videoIrqWait(seen, ms); }
template <class Hw> bool wait(Hw &hw, uint32_t, uint32_t, Tag<false>)
{
  hw.sleepMs(1);
  return false;
}
template <class Hw> bool wait(Hw &hw, uint32_t seen, uint32_t ms) { return wait(hw, seen, ms, Tag<Capable<Hw>::value>()); }

// The ISR-recorded A2H-watchdog bit (0 on Hw models without the line; the polled status read keeps its own sample).
template <class Hw> uint32_t watchdog(Hw &hw, Tag<true>) { return hw.videoIrqWatchdog(); }
template <class Hw> uint32_t watchdog(Hw &, Tag<false>) { return 0; }
template <class Hw> uint32_t watchdog(Hw &hw) { return watchdog(hw, Tag<Capable<Hw>::value>()); }

// A wait that ran out its whole budget: one missed interrupt; the Hw's guard retires the line after a run of them.
template <class Hw> void miss(Hw &hw, Tag<true>) { hw.videoIrqMiss(); }
template <class Hw> void miss(Hw &, Tag<false>) {}
template <class Hw> void miss(Hw &hw) { miss(hw, Tag<Capable<Hw>::value>()); }

}  // namespace vidirq
}  // namespace pianovideo
