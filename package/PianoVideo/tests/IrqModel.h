// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The host twin of PianoVideo.cpp's KernelHw interrupt members (K11 #32): PianoIrq.h's pure StormGuard and MissGuard
// over a virtual wake word, plus the modeled async firmware completion and A2H watchdog. attached=false is
// piano-video-irq=0 (and every refused attach); lineDown a tripped storm guard; the miss guard retires the line
// after three waits that ran out their whole budget in a row. The Hw embeds this and owns `clock` (host µs, advanced
// by sleepMs) and `sleepSpins` (the audited poll-step counter, bumped by its own sleepMs only).
#pragma once
#include <stdint.h>
#include "../../common/PianoIrq.h"

template <class Hw>
struct IrqModel {
  bool attached = false;
  bool lineDown = false;
  uint32_t gen = 0, watchdogSticky = 0;
  uint64_t strays = 0;
  pianoirq::StormGuard storm = pianoirq::stormGuard(100000, 4);   // 100 ms in host µs; four strays trip it
  pianoirq::MissGuard miss = pianoirq::missGuard(3);
  uint64_t fireAtUs = 0, watchdogAtUs = 0;
  void *fireContext = nullptr;
  void (*fireWork)(void *) = nullptr;
  // The "firmware" completes at atUs (independent of the interrupt path: a polled Hw still sees the message, only
  // later and through poll steps); the "ISR" then acks the A2H bit and kicks.
  void armFire(uint64_t atUs, void (*work)(void *), void *context)
  {
    if (fireWork) return;   // the first deferral schedules; later ones only queue their messages
    fireAtUs = atUs;
    fireWork = work;
    fireContext = context;
  }
  void disarmFire()
  {
    fireAtUs = 0;
    fireContext = nullptr;
    fireWork = nullptr;
  }
  void armWatchdog(uint64_t atUs) { watchdogAtUs = atUs; }
  void irqFire()   // the ISR: the A2H bit cleared, the wake word moved
  {
    if (attached && !lineDown) ++gen;
  }
  void irqStray()   // a handler entry with neither the A2H nor the watchdog bit: SpiLine's storm guard
  {
    ++strays;
    if (!lineDown && storm.stray(hw()->clock)) lineDown = true;
  }
  bool live() const { return attached && !lineDown && !miss.dead; }
  uint32_t videoIrqGen() const { return gen; }
  uint32_t videoIrqWatchdog() const { return watchdogSticky; }
  void videoIrqMiss()
  {
    if (live() && miss.miss()) hw()->note("video irq: %u HFI waits in a row ran out their budget: the HFI waits poll", miss.run);
  }
  // The modeled line: a live wait runs its own virtual-time loop (no poll step) until the kick, the watchdog or the
  // bound; a retired line keeps the exact polled step, where the Hw's sleepMs also advances the firmware.
  bool videoIrqWait(uint32_t seen, uint32_t ms)
  {
    if (!live()) {
      hw()->sleepMs(1);
      return false;
    }
    const uint64_t end = hw()->clock + uint64_t(ms) * 1000 + 999;
    for (;;) {
      if (watchdogAtUs && hw()->clock >= watchdogAtUs) {   // the A2H watchdog asserts; the ISR records it and kicks
        watchdogAtUs = 0;
        watchdogSticky = 1;
        irqFire();
        continue;
      }
      if (fireWork && hw()->clock >= fireAtUs) {   // the firmware writes the msgq; the line asserts; the ISR kicks
        const auto work = fireWork;
        auto *context = fireContext;
        disarmFire();
        work(context);
        if (!miss.dead) miss.delivered();
        irqFire();
        continue;
      }
      if (gen != seen) return true;
      if (hw()->clock >= end) return false;
      hw()->clock += 100;
    }
  }
  Hw *hw() { return static_cast<Hw *>(this); }
  const Hw *hw() const { return static_cast<const Hw *>(this); }
};
