/* monitor_parse.h - parsers for the tablet's monitor data sources.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 *
 * Everything userland can read about the tablet's CPU/GPU frequency, temperatures and power:
 *   machdep.piano_cpufreq_state  PianoThermal/PianoThermal.cpp:759  key=value, sections by " | ",
 *                                per cluster "cN now_mhz=... ceil_mhz=... limit_mhz=...", skin_mC,
 *                                power_state=... charger_mw=, battery_ma=, soc_pct=, env ... batt_mC=
 *   machdep.piano_gpu_state      PianoA830/board/PianoA830.cpp:2085 via adreno830_gpu_state
 *                                (adreno830/Adreno830Start.cpp:3427): key=value, deci-C temperatures,
 *                                or "none (the fullopp guard has not reported yet)"
 *   machdep.piano_policy         PianoPolicy/PianoPolicy.cpp:213: a human status snapshot, shown
 *                                as-is, never parsed
 *   the ioreg subtree of the PianoPower service (one dump: the node carrying the "PianoCharge"
 *   dict, whose child is the AppleSmartBattery): PianoCharge { InputMW mW, IBUS mA, VBUS mV,
 *   ChargePathName }, battery { Voltage mV, Amperage mA (negative = discharging),
 *   InstantAmperage mA, Temperature centi-C, CurrentCapacity %, PianoNetPowerMW mW (+ charging),
 *   PianoChargePathName, ExternalConnected, IsCharging }
 *
 * All sysctls are CTLFLAG_RD|CTLFLAG_LOCKED (world-readable; only writes need root) and the
 * ioreg properties are plain setProperty objects, so none of this needs root. The parsers are
 * append-only tolerant: fields the kext appends later, and truncated/garbled lines, parse to
 * whatever is present and leave the rest at "missing".
 *
 * Pure C99, no macOS includes: piano-top, the PianoMonitor app's C core and the host tests
 * all include this one header. The real captured strings the selftests run on live in
 * tests/fixtures (shared with PianoMonitor.app's Swift parsers).
 */
#ifndef MONITOR_PARSE_H
#define MONITOR_PARSE_H

#include <stddef.h>

#define MONITOR_MAX_CLUSTERS 8

/* machdep.piano_cpufreq_state. Missing fields keep have_* = 0. */
struct monitor_cpufreq {
  unsigned clusters;                            /* cN sections seen */
  struct {
    long now_mhz, ceil_mhz, perfcap_mhz, limit_mhz;
    unsigned char have_now, have_ceil, have_perfcap, have_limit;
  } cl[MONITOR_MAX_CLUSTERS];
  long skin_mC;          unsigned char have_skin, skin_valid;
  long charger_mw;       unsigned char have_charger;
  long battery_ma;       unsigned char have_battery_ma;
  long soc_pct;          unsigned char have_soc;
  long batt_mC;          unsigned char have_batt, batt_valid;
  char power_state[24];  unsigned char have_power_state;
};

/* machdep.piano_gpu_state. have = 0 before the fullopp guard's first report. */
struct monitor_gpu {
  unsigned char have;
  long long at_us;
  long lvl, mhz, cap, cap_mhz, want;
  char why[24], bind[24];
  long skin_dC, raw_dC, filt_dC, xo_dC;
  unsigned char skin_ok;
};

/* the ioreg AppleSmartBattery + parent PianoCharge dict. milli units as published. */
struct monitor_battery {
  long voltage_mv;        unsigned char have_voltage;
  long long amperage_ma;  unsigned char have_amperage;      /* negative = discharging */
  long long instant_ma;   unsigned char have_instant;
  long temperature_cC;    unsigned char have_temperature;   /* centi-C */
  long net_mw;            unsigned char have_net;           /* PianoNetPowerMW, + charging */
  long input_mw;          unsigned char have_input;         /* PianoCharge InputMW */
  long ibus_ma;           unsigned char have_ibus;
  long vbus_mv;           unsigned char have_vbus;
  long capacity_pct;      unsigned char have_capacity;
  unsigned char external, charging, have_external, have_charging;
  char path_name[64];     unsigned char have_path;          /* ChargePathName / PianoChargePathName */
};

/* Shared tokenizer: walk "key=value" tokens separated by spaces; '|' ends a section.
 * Returns the next token start, nul-terminating the token in place is NOT done: the caller
 * gets [start,end) bounds. */
static const char *mon_next_token(const char *s, const char **tok, const char **end)
{
  while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '|') s++;
  if (!*s) return 0;
  *tok = s;
  while (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '|') s++;
  *end = s;
  return s;
}

static long long mon_num(const char *v, const char *end)
{
  long long out = 0;
  int neg = 0;
  if (v < end && (*v == '-' || *v == '+')) neg = *v++ == '-';
  for (; v < end && *v >= '0' && *v <= '9'; ++v) out = out * 10 + (*v - '0');
  return neg ? -out : out;
}

static void mon_copy(char *dst, size_t cap, const char *v, const char *end)
{
  size_t n = (size_t)(end - v);
  if (n >= cap) n = cap - 1;
  for (size_t i = 0; i < n; ++i) dst[i] = v[i];
  dst[n] = 0;
}

/* Parse one key=value token into *o when the key is one of the monitored ones.
 * cur: the current cluster index (from a "cN" token), or -1 outside the cluster sections. */
static void mon_cpufreq_token(struct monitor_cpufreq *o, const char *tok, const char *end, int cur)
{
  const char *eq = 0;
  for (const char *p = tok; p < end; ++p)
    if (*p == '=') { eq = p; break; }
  if (!eq) return;                       /* a bare token ("c0", "res_ms" garbage): nothing */
  const char *v = eq + 1;
  const size_t klen = (size_t)(eq - tok);
  /* the cluster marker "cN" has no '='; this handles "c0" and any future "cN" */
  #define IS_KEY(k) (klen == sizeof k - 1 && __builtin_memcmp(tok, k, sizeof k - 1) == 0)
  if (IS_KEY("skin_mC"))        { o->skin_mC = mon_num(v, end); o->have_skin = 1; }
  else if (IS_KEY("skin_valid")) o->skin_valid = (unsigned)mon_num(v, end) != 0;
  else if (IS_KEY("charger_mw"))  { o->charger_mw = mon_num(v, end); o->have_charger = 1; }
  else if (IS_KEY("battery_ma"))  { o->battery_ma = mon_num(v, end); o->have_battery_ma = 1; }
  else if (IS_KEY("soc_pct"))     { o->soc_pct = mon_num(v, end); o->have_soc = 1; }
  else if (IS_KEY("batt_mC"))     { o->batt_mC = mon_num(v, end); o->have_batt = 1; }
  else if (IS_KEY("batt_valid"))  o->batt_valid = (unsigned)mon_num(v, end) != 0;
  else if (IS_KEY("power_state")) { mon_copy(o->power_state, sizeof o->power_state, v, end); o->have_power_state = 1; }
  else if (cur >= 0 && cur < MONITOR_MAX_CLUSTERS) {
    if (IS_KEY("now_mhz"))    { o->cl[cur].now_mhz = mon_num(v, end); o->cl[cur].have_now = 1; }
    else if (IS_KEY("ceil_mhz"))     { o->cl[cur].ceil_mhz = mon_num(v, end); o->cl[cur].have_ceil = 1; }
    else if (IS_KEY("perfcap_mhz"))  { o->cl[cur].perfcap_mhz = mon_num(v, end); o->cl[cur].have_perfcap = 1; }
    else if (IS_KEY("limit_mhz"))    { o->cl[cur].limit_mhz = mon_num(v, end); o->cl[cur].have_limit = 1; }
  }
  #undef IS_KEY
}

static int parse_cpufreq_state(const char *s, struct monitor_cpufreq *o)
{
  int cur = -1;
  for (;;) {
    const char *tok, *end;
    s = mon_next_token(s, &tok, &end);
    if (!s) break;
    /* a bare "cN" token selects the cluster the following keys belong to */
    if (tok[0] == 'c' && tok + 1 < end && tok[1] >= '0' && tok[1] <= '9') {
      long v = 0; const char *p = tok + 1;
      for (; p < end && *p >= '0' && *p <= '9'; ++p) v = v * 10 + (*p - '0');
      if (p == end) {                     /* exactly "cN": a cluster marker, not "clk=..." */
        if (v >= 0 && v < MONITOR_MAX_CLUSTERS) {
          if ((unsigned)v + 1 > o->clusters) o->clusters = (unsigned)v + 1;
          cur = (int)v;
        } else cur = -1;
        continue;
      }
    }
    mon_cpufreq_token(o, tok, end, cur);
  }
  return o->clusters > 0 || o->have_skin;
}

static void mon_gpu_token(struct monitor_gpu *o, const char *tok, const char *end)
{
  const char *eq = 0;
  for (const char *p = tok; p < end; ++p)
    if (*p == '=') { eq = p; break; }
  if (!eq) return;
  const char *v = eq + 1;
  const size_t klen = (size_t)(eq - tok);
  #define IS_KEY(k) (klen == sizeof k - 1 && __builtin_memcmp(tok, k, sizeof k - 1) == 0)
  if (IS_KEY("at_us"))     o->at_us = mon_num(v, end);
  else if (IS_KEY("lvl"))     o->lvl = (long)mon_num(v, end);
  else if (IS_KEY("mhz"))     o->mhz = (long)mon_num(v, end);
  else if (IS_KEY("cap_mhz")) o->cap_mhz = (long)mon_num(v, end);
  else if (IS_KEY("want"))    o->want = (long)mon_num(v, end);
  else if (IS_KEY("why"))     mon_copy(o->why, sizeof o->why, v, end);
  else if (IS_KEY("bind"))    mon_copy(o->bind, sizeof o->bind, v, end);
  else if (IS_KEY("skin_dC")) o->skin_dC = (long)mon_num(v, end);
  else if (IS_KEY("raw_dC"))  o->raw_dC = (long)mon_num(v, end);
  else if (IS_KEY("filt_dC")) o->filt_dC = (long)mon_num(v, end);
  else if (IS_KEY("xo_dC"))   o->xo_dC = (long)mon_num(v, end);
  else if (IS_KEY("skin_ok")) o->skin_ok = (unsigned)mon_num(v, end) != 0;
  #undef IS_KEY
}

static int parse_gpu_state(const char *s, struct monitor_gpu *o)
{
  o->have = 1;
  const char *p = s;
  while (*p == ' ' || *p == '\t' || *p == '\n') p++;
  /* "none (the fullopp guard has not reported yet)" - and anything without key=value */
  if (p[0] != 'a' || p[1] != 't' || p[2] != '_') o->have = 0;
  for (;;) {
    const char *tok, *end;
    s = mon_next_token(s, &tok, &end);
    if (!s) break;
    mon_gpu_token(o, tok, end);
  }
  return o->have;
}

/* One "Key" = value / "Key"=value line piece (ioreg plaintext, -w0: never wraps). */
static const char *mon_find_key(const char *s, const char *key)
{
  const size_t klen = __builtin_strlen(key);
  for (; s[0]; ++s) {
    if (s[0] != '"' || __builtin_strncmp(s + 1, key, klen) != 0 || s[klen + 1] != '"') continue;
    const char *v = s + klen + 2;
    while (*v == ' ') v++;
    if (*v != '=') continue;
    v++;
    while (*v == ' ') v++;
    return v;
  }
  return 0;
}

static long long mon_ireg_num(const char *v)
{
  /* ioreg prints unsigned 64-bit: "Amperage" = 18446744073709550673 is -10943 mA.
   * Cast through the unsigned value: the wrap recovers the driver's signed number. */
  unsigned long long u = 0;
  while (*v >= '0' && *v <= '9') { u = u * 10ull + (unsigned)(*v - '0'); v++; }
  return (long long)u;
}

static void mon_ireg_str(char *dst, size_t cap, const char *v)
{
  size_t n = 0;
  if (*v == '"') {
    v++;
    while (v[n] && v[n] != '"' && n + 1 < cap) { dst[n] = v[n]; n++; }
  } else {
    while (v[n] && v[n] != ',' && v[n] != '}' && v[n] != '\n' && n + 1 < cap) { dst[n] = v[n]; n++; }
  }
  dst[n] = 0;
}

static int parse_ioreg_battery(const char *s, struct monitor_battery *o)
{
  const char *v;
  if ((v = mon_find_key(s, "Voltage")) && *v >= '0' && *v <= '9') { o->voltage_mv = (long)mon_ireg_num(v); o->have_voltage = 1; }
  if ((v = mon_find_key(s, "Amperage")) && (*v == '-' || (*v >= '0' && *v <= '9'))) { o->amperage_ma = mon_ireg_num(v); o->have_amperage = 1; }
  if ((v = mon_find_key(s, "InstantAmperage")) && (*v == '-' || (*v >= '0' && *v <= '9'))) { o->instant_ma = mon_ireg_num(v); o->have_instant = 1; }
  if ((v = mon_find_key(s, "Temperature")) && (*v == '-' || (*v >= '0' && *v <= '9'))) { o->temperature_cC = (long)mon_ireg_num(v); o->have_temperature = 1; }
  if ((v = mon_find_key(s, "PianoNetPowerMW")) && (*v == '-' || (*v >= '0' && *v <= '9'))) { o->net_mw = (long)mon_ireg_num(v); o->have_net = 1; }
  if ((v = mon_find_key(s, "InputMW")) && (*v == '-' || (*v >= '0' && *v <= '9'))) { o->input_mw = (long)mon_ireg_num(v); o->have_input = 1; }
  if ((v = mon_find_key(s, "IBUS")) && (*v == '-' || (*v >= '0' && *v <= '9'))) { o->ibus_ma = (long)mon_ireg_num(v); o->have_ibus = 1; }
  if ((v = mon_find_key(s, "VBUS")) && (*v == '-' || (*v >= '0' && *v <= '9'))) { o->vbus_mv = (long)mon_ireg_num(v); o->have_vbus = 1; }
  if ((v = mon_find_key(s, "CurrentCapacity")) && (*v == '-' || (*v >= '0' && *v <= '9'))) { o->capacity_pct = (long)mon_ireg_num(v); o->have_capacity = 1; }
  if ((v = mon_find_key(s, "ExternalConnected"))) {
    if (*v == 'Y') { o->external = 1; o->have_external = 1; }
    else if (*v == 'N') { o->external = 0; o->have_external = 1; }
  }
  if ((v = mon_find_key(s, "IsCharging"))) {
    if (*v == 'Y') { o->charging = 1; o->have_charging = 1; }
    else if (*v == 'N') { o->charging = 0; o->have_charging = 1; }
  }
  if ((v = mon_find_key(s, "ChargePathName")) && *v == '"') { mon_ireg_str(o->path_name, sizeof o->path_name, v); o->have_path = 1; }
  else if ((v = mon_find_key(s, "PianoChargePathName")) && *v == '"') { mon_ireg_str(o->path_name, sizeof o->path_name, v); o->have_path = 1; }
  return o->have_voltage || o->have_input || o->have_path;
}

/* Watts the two sign conventions produce:
 * battery W  = V(mV) x A(mA) / 1e6, negative = discharging (the Mac convention the driver
 *              follows: "InstantAmperage", PianoPower/PianoBattery.cpp:88)
 * system est = charger input W minus the packs' flow (PianoNetPowerMW, + charging, when published;
 *              else V x A). Charging: input minus the battery charge power (pad1: 8.4 W in - 5.2 W
 *              chg = 3.2 W). Discharging: input minus a negative = the battery discharge power
 *              plus whatever input feeds the system; without input, the discharge alone. */
static double monitor_battery_watts(const struct monitor_battery *b)
{
  if (!b->have_voltage || !b->have_instant) return 0;
  return (double)b->voltage_mv * (double)b->instant_ma / 1e6;
}
static double monitor_system_watts(const struct monitor_battery *b, double battery_w)
{
  const double pack_w = b->have_net ? (double)b->net_mw / 1000.0 : battery_w;
  if (b->have_input) return (double)b->input_mw / 1000.0 - pack_w;
  return -pack_w;                          /* on battery: the draw is the pack's discharge */
}
static double monitor_temp_c_mC(long mc)      { return (double)mc / 1000.0; }
static double monitor_temp_c_dC(long dc)      { return (double)dc / 10.0; }

#endif /* MONITOR_PARSE_H */
