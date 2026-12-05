// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../include/PianoLogVerbose.h"
#include "Policy.h"
#include "BoardTemps.h"
#include "Envelope.h"
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace pianothermal {
struct ThermalLog {
  struct Sensor {
    uint64_t nextNs = 0;
    unsigned suppressed = 0;
  } sensors[kControllers][kMaxSensors] = {};

  static void format(char (&line)[192], const PolicyEvent &e, unsigned uptime, unsigned suppressed) {
    char degrees[16];
    deciText(e.deci, degrees, sizeof degrees);
    const int at = snprintf(line, sizeof line, "[%us] state %s -> %s: %s s%u %s %s C", uptime, stateName(e.before),
                            stateName(e.after), kMap[e.controller].name, e.sensor, kMap[e.controller].sensors[e.sensor].name, degrees);
    if (suppressed && at >= 0 && size_t(at) < sizeof line)
      snprintf(line + at, sizeof line - size_t(at), " (%u flaps suppressed)", suppressed);
  }

  bool transition(const PolicyEvent &e, uint64_t now, bool verbose, unsigned &suppressed) {
    auto &sensor = sensors[e.controller][e.sensor];
    const bool flap = (e.before == State::normal && e.after == State::warm) ||
                      (e.before == State::warm && e.after == State::normal);
    suppressed = 0;
    if (flap && !verbose && now < sensor.nextNs) {
      ++sensor.suppressed;
      return false;
    }
    if (flap) sensor.nextNs = now + 5000000000ull;
    if (!verbose) {
      suppressed = sensor.suppressed;
      sensor.suppressed = 0;
    }
    return true;
  }
};

struct BoardLog {
  static unsigned format(char (&line)[480], unsigned uptime, const adc::Board &board) {
    using namespace adc;
    unsigned held = 0;
    int at = snprintf(line, sizeof line, "[%us] board:", uptime);
    for (unsigned i = 0; i < kChannelCount && at >= 0 && size_t(at) < sizeof line; ++i) {
      const auto &channel = board.ch[i];
      const char *comma = i ? "," : "", *name = kChannels[i].name;
      const size_t left = sizeof line - size_t(at);
      if (channel.valid) {
        const int32_t milli = channel.last.milliC;
        char degrees[16];
        deciText(milli >= 0 ? (milli + 50) / 100 : -((-milli + 50) / 100), degrees, sizeof degrees);
        at += snprintf(line + at, left, "%s %s %s C", comma, name, degrees);
      } else if (channel.enabled && channel.pinHeld) {
        held |= 1u << i;
        const int g = gatePin(i);
        at += snprintf(line + at, left, "%s %s - (gpio%u)", comma, name, g >= 0 ? kThermPins[g].gpio : 0u);
      } else {
        at += snprintf(line + at, left, "%s %s off", comma, name);
      }
    }
    return held;
  }

  pianolog::Changes<6> previous;
  perf::BatteryGuard battery;
  bool changed(const adc::Snapshot &s, unsigned held, bool cool) {
    constexpr unsigned batt = adc::roleIndex(adc::Role::battery);
    const auto heat = battery.update((s.validMask & (1u << batt)) != 0, s.milliC[batt]);
    return previous.changed(s.state, s.validMask, s.disabledMask, held, cool, heat);
  }
};

// Keep the last observation in machdep.piano_cpufreq_state on every sample.
void thermalStatus(bool board, const char *line, bool show);
}
