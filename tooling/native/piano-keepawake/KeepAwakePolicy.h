// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-keepawake's decision (no I/O; host-tested by tests/keepawake_policy_host.c): which power assertions it holds.
//
// The rule (docs/userland.md section 6a):
//   - /private/var/piano/keepawake.force present: the four assertions of `caffeinate -dims`, always (the hand-installed job of
//     2026-11-17 that this unit replaces). PreventSystemSleep among them keeps a requested sleep in dark wake on AC.
//   - on external power AND with the USB debug link up (PianoUsbNet's IOLinkStatus valid and active: the Mac runs the NCM data
//     interface): PreventUserIdleSystemSleep only, so the tablet never idle-sleeps under a remote session. The lid, the power
//     key and `pmset sleepnow` still sleep it (IOPMLib.h: the system may still sleep for lid close and other sleep reasons; no
//     effect in dark wake). With /private/var/piano/keepawake.display present also PreventUserIdleDisplaySleep (a webcam-watched
//     session); the USB console needs no display.
//   - otherwise (on battery, no cable, a charger that is not the Mac, the power source unknown): nothing; macOS's own idle sleep.
#ifndef PIANO_KEEPAWAKE_POLICY_H
#define PIANO_KEEPAWAKE_POLICY_H
#include <stdint.h>
#include <string.h>

enum ka_power { KA_POWER_UNKNOWN = 0, KA_POWER_BATTERY = 1, KA_POWER_EXTERNAL = 2 };
enum ka_link { KA_LINK_ABSENT = 0, KA_LINK_DOWN = 1, KA_LINK_UP = 2 };   // no PianoUsbNet / its link down / up
enum ka_mode { KA_MODE_NONE = 0, KA_MODE_DEBUG = 1, KA_MODE_FORCE = 2 };

// One bit per assertion, in caffeinate -dims's order.
enum {
  KA_IDLE_SYSTEM = 1u << 0,    // PreventUserIdleSystemSleep
  KA_IDLE_DISPLAY = 1u << 1,   // PreventUserIdleDisplaySleep
  KA_SYSTEM = 1u << 2,         // PreventSystemSleep
  KA_DISK = 1u << 3,           // PreventDiskIdle
  KA_COUNT = 4,
  KA_ALL = (1u << KA_COUNT) - 1,
};

// IONetworkMedium.h: kIONetworkLinkValid (IFM_AVALID) and kIONetworkLinkActive (IFM_ACTIVE)
enum { KA_LINK_VALID = 0x1, KA_LINK_ACTIVE = 0x2 };

struct ka_inputs {
  enum ka_power power;
  enum ka_link link;
  int force;     // keepawake.force present
  int display;   // keepawake.display present
};

struct ka_want {
  enum ka_mode mode;
  unsigned mask;
};

static inline struct ka_want ka_decide(struct ka_inputs in)
{
  struct ka_want w = {KA_MODE_NONE, 0};
  if (in.force) {
    w.mode = KA_MODE_FORCE;
    w.mask = KA_ALL;
  } else if (in.power == KA_POWER_EXTERNAL && in.link == KA_LINK_UP) {
    w.mode = KA_MODE_DEBUG;
    w.mask = KA_IDLE_SYSTEM | (in.display ? (unsigned)KA_IDLE_DISPLAY : 0u);
  }
  return w;
}

// A PianoUsbNet controller's IOLinkStatus (HAVE 0: the property is missing or not a number): up only when valid and active.
static inline enum ka_link ka_link_from_status(int have, uint64_t status)
{
  if (!have) return KA_LINK_DOWN;
  return (status & (KA_LINK_VALID | KA_LINK_ACTIVE)) == (KA_LINK_VALID | KA_LINK_ACTIVE) ? KA_LINK_UP : KA_LINK_DOWN;
}

// Several controllers (never expected; a re-published one): up when any is up, absent only when there is none.
static inline enum ka_link ka_link_merge(enum ka_link a, enum ka_link b)
{
  return a > b ? a : b;
}

// IOPSGetProvidingPowerSourceType: "AC Power" is external. "Battery Power", and "UPS Power" (the computer on a UPS's battery),
// are not; NULL or anything else is unknown, which holds nothing.
static inline enum ka_power ka_power_from_type(const char *type)
{
  if (!type) return KA_POWER_UNKNOWN;
  if (!strcmp(type, "AC Power")) return KA_POWER_EXTERNAL;
  if (!strcmp(type, "Battery Power") || !strcmp(type, "UPS Power")) return KA_POWER_BATTERY;
  return KA_POWER_UNKNOWN;
}

static inline const char *ka_type_name(unsigned index)
{
  static const char *const names[KA_COUNT] = {"PreventUserIdleSystemSleep", "PreventUserIdleDisplaySleep", "PreventSystemSleep",
                                              "PreventDiskIdle"};
  return index < KA_COUNT ? names[index] : "?";
}

static inline const char *ka_mode_name(enum ka_mode m)
{
  return m == KA_MODE_FORCE ? "force" : m == KA_MODE_DEBUG ? "debug" : "none";
}

static inline const char *ka_power_name(enum ka_power p)
{
  return p == KA_POWER_EXTERNAL ? "external" : p == KA_POWER_BATTERY ? "battery" : "unknown";
}

static inline const char *ka_link_name(enum ka_link l)
{
  return l == KA_LINK_UP ? "up" : l == KA_LINK_DOWN ? "down" : "absent";
}

// MASK's assertion types, comma separated, "none" for 0.
static inline void ka_mask_names(unsigned mask, char *out, size_t size)
{
  if (!size) return;
  out[0] = 0;
  size_t used = 0;
  for (unsigned i = 0; i < KA_COUNT; ++i) {
    if (!(mask & (1u << i))) continue;
    const char *name = ka_type_name(i);
    size_t n = strlen(name) + (used ? 1 : 0);
    if (used + n + 1 > size) break;
    if (used) out[used++] = ',';
    memcpy(out + used, name, strlen(name) + 1);
    used += strlen(name);
  }
  if (!used && size > 4) memcpy(out, "none", 5);
}

// What is held: per assertion, its id and the mode it was taken for.
struct ka_held {
  unsigned mask;
  uint32_t id[KA_COUNT];
  enum ka_mode mode[KA_COUNT];
};

struct ka_ops {
  int (*take)(void *ctx, unsigned index, enum ka_mode mode, uint32_t *id);   // 0 on success
  void (*release)(void *ctx, unsigned index, uint32_t id);
  void *ctx;
};

// Brings HELD to WANT. A missing assertion is taken; an unwanted one released; one taken for the other mode is replaced, the new
// one first, so that type is never dropped in between (its name says why it is held). Returns the number of takes that failed
// (that type stays as it was; the next evaluation tries again).
static inline int ka_reconcile(struct ka_held *held, struct ka_want want, const struct ka_ops *ops)
{
  int failed = 0;
  for (unsigned i = 0; i < KA_COUNT; ++i) {
    const unsigned bit = 1u << i;
    const int have = (held->mask & bit) != 0, need = (want.mask & bit) != 0;
    if (need && (!have || held->mode[i] != want.mode)) {
      uint32_t id = 0;
      if (ops->take(ops->ctx, i, want.mode, &id)) {
        ++failed;
        continue;
      }
      if (have) ops->release(ops->ctx, i, held->id[i]);
      held->id[i] = id;
      held->mode[i] = want.mode;
      held->mask |= bit;
    } else if (!need && have) {
      ops->release(ops->ctx, i, held->id[i]);
      held->id[i] = 0;
      held->mode[i] = KA_MODE_NONE;
      held->mask &= ~bit;
    }
  }
  return failed;
}

#endif
