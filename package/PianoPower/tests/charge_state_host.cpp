// The effective charge surface (ChargeState.h): machdep.piano_power_charge is the c17.3 verify's charge
// evidence (OWNER-1720) — the boot-line grep of piano-power-cp-full died on the first governed boot
// (the 2026-12-01 17:22 post-install verify) because the qualified token is a
// compiled default now (ARGS-INVENTORY class A). Host-tested: the governed boot reads full charge on with
// source=default, every explicit override keeps source=arg, and the health limit or a missing pump gates the
// full CV off.
#include "ChargeState.h"

#include <cstdio>
#include <cstring>

static unsigned fails = 0;

static void expect(const char *what, const char *got, const char *want)
{
  if (strcmp(got, want) != 0) {
    ++fails;
    std::printf("FAIL %s:\n  got  %s  want %s", what, got, want);
  }
}

int main()
{
  char buf[128];
  // The governed boot (the installed c17.3 line): both tokens absent, the pump admitted, the health limit off.
  piano_charge_state_text(buf, sizeof buf, 0, 0, 1, 1, 0);
  expect("governed boot", buf,
         "health=0 health_source=default full_charge=1 full_charge_source=default float_mv=4480\n");
  // The old c17.2 line: the token explicit on the boot line — same effective state, source=arg.
  piano_charge_state_text(buf, sizeof buf, 0, 0, 1, 1, 1);
  expect("explicit token", buf,
         "health=0 health_source=default full_charge=1 full_charge_source=arg float_mv=4480\n");
  // piano-power-cp-full=0 on the line: full charge off by argument, the float back at the buck contract's.
  piano_charge_state_text(buf, sizeof buf, 0, 0, 1, 0, 1);
  expect("cp-full=0", buf,
         "health=0 health_source=default full_charge=0 full_charge_source=arg float_mv=4400\n");
  // The owner's no-80%-limit rule violated: piano-power-health=1 on the line gates the full CV off.
  piano_charge_state_text(buf, sizeof buf, 1, 1, 1, 1, 0);
  expect("health=1", buf,
         "health=1 health_source=arg full_charge=0 full_charge_source=default float_mv=4400\n");
  // The pump not admitted (piano-power-cp-mca=0): no full CV even with the cp-full default on.
  piano_charge_state_text(buf, sizeof buf, 0, 0, 0, 0, 0);
  expect("no pump", buf,
         "health=0 health_source=default full_charge=0 full_charge_source=default float_mv=4400\n");
  // A health value from the line (any non-zero acts as on, as gArgs.health always did).
  piano_charge_state_text(buf, sizeof buf, 1, 2, 1, 1, 0);
  expect("health=2", buf,
         "health=1 health_source=arg full_charge=0 full_charge_source=default float_mv=4400\n");

  if (fails) {
    std::printf("charge_state_host: %u FAIL\n", fails);
    return 1;
  }
  std::printf("charge_state_host: OK 6 states\n");
  return 0;
}
