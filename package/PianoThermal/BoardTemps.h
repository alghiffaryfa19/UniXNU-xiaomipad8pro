// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal B6: the snapshot of a round that the ADC thread publishes, and package/include/PianoBoardTemps.h's answer built from
// it (which channel is which role, validity, age). Portable: the kext (PianoThermalAdc.cpp, which adds the sequence count) and
// tests/adc_host.cpp include it. docs/drivers/thermal.md section 12.
#ifndef PIANO_THERMAL_BOARD_TEMPS_H
#define PIANO_THERMAL_BOARD_TEMPS_H
#include <stdint.h>
#include "PianoBoardTemps.h"
#include "Perf.h"
#include "PmicAdc.h"

namespace pianothermal::adc {

constexpr uint32_t kFreshPeriods = 3;   // a reading counts for three periods (a round may be late by a slow conversion or two)

struct Snapshot {
  uint32_t state = PIANO_BOARD_TEMPS_OFF, rounds = 0, periodMs = 0, validMask = 0, disabledMask = 0;
  uint32_t carriedPeriodMs = 0, darkPeriodMs = 0;
  uint32_t pinHeldMask = 0;
  int32_t milliC[kChannelCount] = {};
  uint64_t atUs[kChannelCount] = {};
};

inline Snapshot snapshotOf(const Board &b, uint32_t periodMs)
{
  Snapshot s;
  s.state = b.adc.stopped != Err::none ? PIANO_BOARD_TEMPS_STOPPED : b.rounds ? PIANO_BOARD_TEMPS_RUNNING : PIANO_BOARD_TEMPS_STARTING;
  s.rounds = b.rounds;
  s.periodMs = periodMs;
  for (unsigned i = 0; i < kChannelCount; ++i) {
    const ChannelState &c = b.ch[i];
    if (c.valid) {
      s.validMask |= 1u << i;
      s.milliC[i] = c.last.milliC;
      s.atUs[i] = c.atUs;
    } else if (c.enabled && c.pinHeld && c.pin.known() && !c.pin.highZ()) {
      s.pinHeldMask |= 1u << i;
      s.atUs[i] = c.atUs;
    }
    if (!c.enabled) s.disabledMask |= 1u << i;
  }
  return s;
}

inline uint64_t sampleAgeMs(const Snapshot &s, unsigned i, uint64_t nowUs)
{
  return s.atUs[i] && nowUs >= s.atUs[i] ? (nowUs - s.atUs[i]) / 1000 : UINT64_MAX;
}

inline uint64_t sampleAgeLimitMs(const Snapshot &s, uint32_t freshPeriods, uint32_t transitionPeriodMs)
{
  if (transitionPeriodMs) return uint64_t(transitionPeriodMs) * freshPeriods + PIANO_GPU_TEMPS_TRANSITION_MARGIN_MS;
  return uint64_t(s.periodMs) * freshPeriods;
}

inline bool usableSample(const Snapshot &s, unsigned i, uint64_t ageMs, uint32_t freshPeriods, uint32_t transitionPeriodMs = 0)
{
  const uint32_t bit = 1u << i;
  return s.state == PIANO_BOARD_TEMPS_RUNNING && s.periodMs && (s.validMask & bit) && !(s.disabledMask & bit) &&
         s.milliC[i] >= kMinMilliC && s.milliC[i] <= kMaxMilliC && ageMs <= sampleAgeLimitMs(s, freshPeriods, transitionPeriodMs);
}

inline bool coolRound(const Snapshot &s, uint64_t nowUs)
{
  for (unsigned i = 0; i < kChannelCount; ++i) {
    if ((s.disabledMask | s.pinHeldMask) & (1u << i)) continue;
    if (!usableSample(s, i, sampleAgeMs(s, i, nowUs), 1) || s.milliC[i] < 10000 || s.milliC[i] >= 40000)
      return false;
  }
  return s.validMask != 0;
}

// The answer for the charging roles (PIANO_BOARD_TEMP_BATTERY.. in Role order). Returns the valid count, -1 for a bad argument.
inline int fillBoardTemps(const Snapshot &s, uint64_t nowUs, piano_board_temps *t)
{
  if (!t || t->version != PIANO_BOARD_TEMPS_VERSION) return -1;
  t->state = s.state;
  t->valid = t->disabled = 0;
  t->period_ms = s.periodMs;
  t->rounds = s.rounds;
  int n = 0;
  for (unsigned r = 0; r < PIANO_BOARD_TEMP_COUNT; ++r) {
    t->milli_c[r] = 0;
    t->age_ms[r] = 0;
    const int channel = roleIndex(Role(r));
    if (channel < 0) continue;
    const unsigned i = unsigned(channel);
    if (s.disabledMask & (1u << i)) t->disabled |= 1u << r;
    const uint64_t ageMs = sampleAgeMs(s, i, nowUs);
    if (!usableSample(s, i, ageMs, kFreshPeriods)) continue;
    t->valid |= 1u << r;
    t->milli_c[r] = s.milliC[i];
    t->age_ms[r] = uint32_t(ageMs);
    ++n;
  }
  return n;
}

inline uint32_t gpuTransitionPeriodMs(const Snapshot &s, bool displayDark)
{
  // The wait can lengthen before the next round is published. After publication, carry the older period for one round.
  const uint32_t liveMs = displayDark && s.darkPeriodMs > s.periodMs ? s.darkPeriodMs : s.periodMs;
  if (liveMs == s.periodMs && (!s.carriedPeriodMs || s.carriedPeriodMs == s.periodMs)) return 0;
  return liveMs > s.carriedPeriodMs ? liveMs : s.carriedPeriodMs;
}

inline bool fillGpuTemps(const Snapshot &s, uint64_t nowUs, piano_gpu_temps *t, bool displayDark = false)
{
  if (!t || (t->version != PIANO_GPU_TEMPS_VERSION && t->version != PIANO_GPU_TEMPS_VERSION_1)) return false;
  uint32_t transitionPeriodMs = 0;
  if (t->version == PIANO_GPU_TEMPS_VERSION) {
    transitionPeriodMs = gpuTransitionPeriodMs(s, displayDark);
    t->transition_period_ms = transitionPeriodMs;
  }
  t->state = s.state; t->valid = t->disabled = 0; t->period_ms = s.periodMs; t->rounds = s.rounds;
  const int channels[2] = {channelIndex("msm"), channelIndex("quiet")};
  for (unsigned r = 0; r < 2; ++r) {
    t->milli_c[r] = 0; t->age_ms[r] = 0; t->sample_us[r] = 0;
    const int channel = channels[r];
    if (channel < 0) continue;
    const unsigned i = unsigned(channel);
    if (s.disabledMask & (1u << i)) t->disabled |= 1u << r;
    if (!(s.validMask & (1u << i)) || s.state != PIANO_BOARD_TEMPS_RUNNING) continue;
    const uint64_t age = sampleAgeMs(s, i, nowUs);
    t->sample_us[r] = s.atUs[i]; t->age_ms[r] = age > UINT32_MAX ? UINT32_MAX : uint32_t(age);
    t->milli_c[r] = s.milliC[i];
    if (usableSample(s, i, age, 2, transitionPeriodMs)) t->valid |= 1u << r;
  }
  return true;
}

// gpu/fullopp1: the virtual skin sensor's inputs and the XO thermistor (PIANO_SKIN_TEMPS_VERSION), the same freshness rule as
// fillGpuTemps (a reading counts for two periods). Version 2 also carries the skin policy (skinPolicy: machdep.piano_cpufreq_skin_policy,
// 1 the hardware safety envelope); a version-1 structure is filled without it (it ends before the field).
inline bool fillSkinTemps(const Snapshot &s, uint64_t nowUs, piano_skin_temps *t, uint32_t freshPeriods = 2, uint32_t skinPolicy = 0,
                          uint32_t transitionPeriodMs = 0)
{
  if (!t || (t->version != PIANO_SKIN_TEMPS_VERSION && t->version != PIANO_SKIN_TEMPS_VERSION_1)) return false;
  if (t->version == PIANO_SKIN_TEMPS_VERSION) t->skin_policy = skinPolicy == 1 ? 1u : 0u;
  t->state = s.state; t->valid = t->disabled = 0; t->period_ms = s.periodMs; t->rounds = s.rounds;
  const int channels[PIANO_SKIN_COUNT] = {channelIndex("batt"), channelIndex("quiet"), channelIndex("charger"), channelIndex("wifi"),
                                          channelIndex("msm"), channelIndex("xo")};
  for (unsigned r = 0; r < PIANO_SKIN_COUNT; ++r) {
    t->milli_c[r] = 0; t->age_ms[r] = 0; t->sample_us[r] = 0;
    const int channel = channels[r];
    if (channel < 0) continue;
    const unsigned i = unsigned(channel);
    if (s.disabledMask & (1u << i)) t->disabled |= 1u << r;
    if (!(s.validMask & (1u << i)) || s.state != PIANO_BOARD_TEMPS_RUNNING) continue;
    const uint64_t age = sampleAgeMs(s, i, nowUs);
    t->sample_us[r] = s.atUs[i]; t->age_ms[r] = age > UINT32_MAX ? UINT32_MAX : uint32_t(age);
    t->milli_c[r] = s.milliC[i];
    if (usableSample(s, i, age, freshPeriods, transitionPeriodMs)) t->valid |= 1u << r;
  }
  const unsigned charger = unsigned(channels[PIANO_SKIN_CHARGER]);
  const bool pinHeld = s.state == PIANO_BOARD_TEMPS_RUNNING && s.periodMs &&
                       (s.pinHeldMask & ~s.disabledMask & (1u << charger)) &&
                       sampleAgeMs(s, charger, nowUs) <= sampleAgeLimitMs(s, freshPeriods, transitionPeriodMs);
  const perf::Skin skin = perf::virtualSkin(t->milli_c, t->valid, pinHeld);
  t->virtual_milli_c = skin.milliC;
  t->virtual_valid = skin.valid;
  t->virtual_used = skin.used;
  return true;
}

static_assert(int(Role::battery) == PIANO_BOARD_TEMP_BATTERY && int(Role::charger) == PIANO_BOARD_TEMP_CHARGER &&
                  int(Role::connector) == PIANO_BOARD_TEMP_CONNECTOR && int(Role::connector2) == PIANO_BOARD_TEMP_CONNECTOR2,
              "the API's indices are the roles'");
static_assert(int(PIANO_SKIN_BATTERY) == int(perf::kSkinBattery) && int(PIANO_SKIN_QUIET) == int(perf::kSkinQuiet) &&
                  int(PIANO_SKIN_CHARGER) == int(perf::kSkinCharger) && int(PIANO_SKIN_WIFI) == int(perf::kSkinWifi) &&
                  int(PIANO_SKIN_MSM) == int(perf::kSkinMsm),
              "the skin API's first five are the virtual sensor's inputs in its order");

}  // namespace pianothermal::adc
#endif
