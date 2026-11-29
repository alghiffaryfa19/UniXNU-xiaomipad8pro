// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host tests of KeepAwakePolicy.h (run by run-keepawake-host.sh):
//   cc -std=c11 -Wall -Wextra -Werror keepawake_policy_host.c -o /tmp/keepawake_policy_host && /tmp/keepawake_policy_host
#include "../KeepAwakePolicy.h"
#include <assert.h>
#include <stdio.h>

struct fake {
  uint32_t next;
  int fail[KA_COUNT];         // takes of that type fail while set
  char log[512];
};

static void note(struct fake *f, const char *what, unsigned index, uint32_t id)
{
  size_t used = strlen(f->log);
  snprintf(f->log + used, sizeof f->log - used, "%s%s:%u", what, ka_type_name(index) + 7, (unsigned)id);   // without "Prevent"
  used = strlen(f->log);
  snprintf(f->log + used, sizeof f->log - used, " ");
}

static int take(void *ctx, unsigned index, enum ka_mode mode, uint32_t *id)
{
  struct fake *f = ctx;
  (void)mode;
  if (f->fail[index]) return -1;
  *id = ++f->next;
  note(f, "+", index, *id);
  return 0;
}

static void release(void *ctx, unsigned index, uint32_t id)
{
  note(ctx, "-", index, id);
}

static struct ka_want decide(enum ka_power p, enum ka_link l, int force, int display)
{
  struct ka_inputs in = {p, l, force, display};
  return ka_decide(in);
}

int main(void)
{
  // 1. The rule, every combination: debug needs external power AND the link up; force wins over everything.
  const enum ka_power powers[] = {KA_POWER_UNKNOWN, KA_POWER_BATTERY, KA_POWER_EXTERNAL};
  const enum ka_link links[] = {KA_LINK_ABSENT, KA_LINK_DOWN, KA_LINK_UP};
  int cases = 0;
  for (unsigned p = 0; p < 3; ++p)
    for (unsigned l = 0; l < 3; ++l)
      for (int force = 0; force < 2; ++force)
        for (int display = 0; display < 2; ++display) {
          struct ka_want w = decide(powers[p], links[l], force, display);
          if (force) {
            assert(w.mode == KA_MODE_FORCE && w.mask == KA_ALL);
          } else if (powers[p] == KA_POWER_EXTERNAL && links[l] == KA_LINK_UP) {
            assert(w.mode == KA_MODE_DEBUG);
            assert(w.mask == (display ? (unsigned)(KA_IDLE_SYSTEM | KA_IDLE_DISPLAY) : (unsigned)KA_IDLE_SYSTEM));
            assert(!(w.mask & (KA_SYSTEM | KA_DISK)));   // never PreventSystemSleep: a requested sleep must not stay in dark wake
          } else {
            assert(w.mode == KA_MODE_NONE && w.mask == 0);   // battery, no cable, a plain charger, unknown power: nothing
          }
          ++cases;
        }
  assert(cases == 36);

  // 2. IOLinkStatus: valid and active is up; valid alone (no Mac yet, PianoUsbNet::start) or nothing readable is down.
  assert(ka_link_from_status(1, KA_LINK_VALID | KA_LINK_ACTIVE) == KA_LINK_UP);
  assert(ka_link_from_status(1, 0x7) == KA_LINK_UP);
  assert(ka_link_from_status(1, KA_LINK_VALID) == KA_LINK_DOWN);
  assert(ka_link_from_status(1, KA_LINK_ACTIVE) == KA_LINK_DOWN);
  assert(ka_link_from_status(1, 0) == KA_LINK_DOWN);
  assert(ka_link_from_status(0, 3) == KA_LINK_DOWN);
  assert(ka_link_merge(KA_LINK_ABSENT, KA_LINK_DOWN) == KA_LINK_DOWN && ka_link_merge(KA_LINK_UP, KA_LINK_DOWN) == KA_LINK_UP &&
         ka_link_merge(KA_LINK_ABSENT, KA_LINK_ABSENT) == KA_LINK_ABSENT);

  // 3. IOPSGetProvidingPowerSourceType's strings.
  assert(ka_power_from_type("AC Power") == KA_POWER_EXTERNAL);
  assert(ka_power_from_type("Battery Power") == KA_POWER_BATTERY);
  assert(ka_power_from_type("UPS Power") == KA_POWER_BATTERY);
  assert(ka_power_from_type(NULL) == KA_POWER_UNKNOWN && ka_power_from_type("") == KA_POWER_UNKNOWN &&
         ka_power_from_type("ac power") == KA_POWER_UNKNOWN);

  // 4. Names.
  char names[160];
  ka_mask_names(0, names, sizeof names);
  assert(!strcmp(names, "none"));
  ka_mask_names(KA_IDLE_SYSTEM, names, sizeof names);
  assert(!strcmp(names, "PreventUserIdleSystemSleep"));
  ka_mask_names(KA_ALL, names, sizeof names);
  assert(!strcmp(names, "PreventUserIdleSystemSleep,PreventUserIdleDisplaySleep,PreventSystemSleep,PreventDiskIdle"));
  char tiny[12];
  ka_mask_names(KA_ALL, tiny, sizeof tiny);   // too small for one name: empty, never past the end
  assert(strlen(tiny) < sizeof tiny);

  // 5. Reconcile: a day of transitions.
  struct fake f = {0};
  struct ka_ops ops = {take, release, &f};
  struct ka_held held = {0};
  assert(ka_reconcile(&held, decide(KA_POWER_BATTERY, KA_LINK_UP, 0, 0), &ops) == 0 && held.mask == 0 && !f.log[0]);
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 0, 0), &ops) == 0);   // plugged into the Mac
  assert(held.mask == KA_IDLE_SYSTEM && held.mode[0] == KA_MODE_DEBUG && !strcmp(f.log, "+UserIdleSystemSleep:1 "));
  f.log[0] = 0;
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 0, 0), &ops) == 0 && !f.log[0]);   // steady: no calls
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 0, 1), &ops) == 0);   // keepawake.display appears
  assert(held.mask == (KA_IDLE_SYSTEM | KA_IDLE_DISPLAY) && !strcmp(f.log, "+UserIdleDisplaySleep:2 "));
  f.log[0] = 0;
  // keepawake.force: the idle-system and display assertions are retaken under the force name, the new one before the old goes
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 1, 1), &ops) == 0 && held.mask == KA_ALL);
  assert(!strcmp(f.log, "+UserIdleSystemSleep:3 -UserIdleSystemSleep:1 +UserIdleDisplaySleep:4 -UserIdleDisplaySleep:2 "
                        "+SystemSleep:5 +DiskIdle:6 "));
  for (unsigned i = 0; i < KA_COUNT; ++i) assert(held.mode[i] == KA_MODE_FORCE);
  f.log[0] = 0;
  assert(ka_reconcile(&held, decide(KA_POWER_BATTERY, KA_LINK_ABSENT, 1, 0), &ops) == 0 && held.mask == KA_ALL && !f.log[0]);
  // force removed, still on the Mac: back to the one debug assertion (retaken under its own name), the rest released
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 0, 0), &ops) == 0 && held.mask == KA_IDLE_SYSTEM);
  assert(!strcmp(f.log, "+UserIdleSystemSleep:7 -UserIdleSystemSleep:3 -UserIdleDisplaySleep:4 -SystemSleep:5 -DiskIdle:6 "));
  f.log[0] = 0;
  assert(ka_reconcile(&held, decide(KA_POWER_BATTERY, KA_LINK_UP, 0, 0), &ops) == 0);   // cable out: battery first
  assert(held.mask == 0 && !strcmp(f.log, "-UserIdleSystemSleep:7 "));
  f.log[0] = 0;
  // a failed take: counted, nothing recorded as held, tried again next time
  f.fail[0] = 1;
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 0, 0), &ops) == 1 && held.mask == 0 && !f.log[0]);
  f.fail[0] = 0;
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 0, 0), &ops) == 0 && held.mask == KA_IDLE_SYSTEM);
  f.log[0] = 0;
  // a failed replacement keeps the old assertion (the type is never dropped)
  f.fail[0] = 1;
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 1, 0), &ops) == 1);
  assert(held.mask == KA_ALL && held.mode[0] == KA_MODE_DEBUG && held.id[0] == 8);
  f.fail[0] = 0;
  assert(ka_reconcile(&held, decide(KA_POWER_EXTERNAL, KA_LINK_UP, 1, 0), &ops) == 0 && held.mode[0] == KA_MODE_FORCE);
  f.log[0] = 0;
  assert(ka_reconcile(&held, decide(KA_POWER_UNKNOWN, KA_LINK_DOWN, 0, 0), &ops) == 0 && held.mask == 0);
  for (unsigned i = 0; i < KA_COUNT; ++i) assert(held.id[i] == 0 && held.mode[i] == KA_MODE_NONE);

  printf("keepawake_policy_host: ok (%d rule cases, reconcile transitions)\n", cases);
  return 0;
}
