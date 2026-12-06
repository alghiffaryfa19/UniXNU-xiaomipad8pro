/* piano-top - the tablet's CPU/GPU frequency, temperatures and power, one compact line a second.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 *
 * Reads only what the drivers publish (all world-readable, no root needed):
 *   sysctl machdep.piano_cpufreq_state   PianoThermal: per-cluster MHz, skin, battery, charger
 *   sysctl machdep.piano_gpu_state       PianoA830: MHz, level, cap, why, deci-C temperatures
 *   sysctl machdep.piano_policy          PianoPolicy: the human status line (shown, not parsed)
 *   sysctl machdep.piano_gpu_qual607     PianoA830: the qualification flags
 *   ioreg  AppleSmartBattery + its parent's PianoCharge dict (PianoPower): Voltage, Amperage,
 *          InstantAmperage, Temperature, CurrentCapacity, PianoNetPowerMW, InputMW, IBUS, VBUS,
 *          ChargePathName - read directly through IOKit (no ioreg subprocess: < 1 % CPU at 1 Hz)
 *
 *   piano-top                     the line every second
 *   piano-top --json              one JSON object per sample
 *   piano-top --once [--json]     one sample and exit (also the host tests' path)
 *   piano-top --interval 2000     the refresh period in ms (default 1000)
 *   piano-top --policy            also print the full machdep.piano_policy line
 *   piano-top --ireg FILE         parse a captured ioreg dump instead of live IOKit (debug)
 *   piano-top --selftest          assert the parsers against the captured strings (tests/fixtures)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/sysctl.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

#include "monitor_parse.h"

static long long sysctl_str(const char *name, char *buf, size_t cap)
{
  size_t len = cap;
  if (sysctlbyname(name, buf, &len, NULL, 0) != 0) return -1;
  if (len >= cap) len = cap - 1;
  buf[len] = 0;
  return (long long)len;
}

/* ---- the battery side, straight through IOKit (no subprocess) ------------------------------- */

static int cf_i64(CFDictionaryRef d, const char *key, long long *out)
{
  if (!d) return 0;
  const CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingASCII);
  const CFTypeRef v = k ? CFDictionaryGetValue(d, k) : NULL;
  if (k) CFRelease(k);
  if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return 0;
  long long x = 0;
  if (!CFNumberGetValue(v, kCFNumberSInt64Type, &x)) return 0;
  *out = x;
  return 1;
}
static int cf_bool(CFDictionaryRef d, const char *key, unsigned char *out)
{
  if (!d) return 0;
  const CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingASCII);
  const CFTypeRef v = k ? CFDictionaryGetValue(d, k) : NULL;
  if (k) CFRelease(k);
  if (!v) return 0;
  if (CFGetTypeID(v) == CFBooleanGetTypeID()) { *out = CFBooleanGetValue(v) ? 1 : 0; return 1; }
  if (CFGetTypeID(v) == CFNumberGetTypeID()) { long long x = 0; CFNumberGetValue(v, kCFNumberSInt64Type, &x); *out = x != 0; return 1; }
  return 0;
}
static int cf_str(CFDictionaryRef d, const char *key, char *out, size_t cap)
{
  if (!d) return 0;
  const CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingASCII);
  const CFTypeRef v = k ? CFDictionaryGetValue(d, k) : NULL;
  if (k) CFRelease(k);
  if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return 0;
  return CFStringGetCString(v, out, cap, kCFStringEncodingUTF8);
}

static void fill_from_dict(struct monitor_battery *b, CFDictionaryRef d)
{
  long long x;
  if (cf_i64(d, "Voltage", &x)) { b->voltage_mv = (long)x; b->have_voltage = 1; }
  if (cf_i64(d, "InstantAmperage", &x)) { b->instant_ma = x; b->have_instant = 1; }
  else if (cf_i64(d, "Amperage", &x)) { b->instant_ma = x; b->have_instant = 1; }
  if (cf_i64(d, "Temperature", &x)) { b->temperature_cC = (long)x; b->have_temperature = 1; }
  if (cf_i64(d, "PianoNetPowerMW", &x)) { b->net_mw = (long)x; b->have_net = 1; }
  if (cf_i64(d, "CurrentCapacity", &x)) { b->capacity_pct = (long)x; b->have_capacity = 1; }
  if (cf_bool(d, "ExternalConnected", &b->external)) b->have_external = 1;
  if (cf_bool(d, "IsCharging", &b->charging)) b->have_charging = 1;
  if (cf_str(d, "PianoChargePathName", b->path_name, sizeof b->path_name)) b->have_path = 1;
}

static void fill_charge_dict(struct monitor_battery *b, CFDictionaryRef charge)
{
  long long x;
  char path[64];
  if (cf_i64(charge, "InputMW", &x)) { b->input_mw = (long)x; b->have_input = 1; }
  if (cf_i64(charge, "IBUS", &x)) { b->ibus_ma = (long)x; b->have_ibus = 1; }
  if (cf_i64(charge, "VBUS", &x)) { b->vbus_mv = (long)x; b->have_vbus = 1; }
  if (!b->have_path && cf_str(charge, "ChargePathName", path, sizeof path)) {
    memcpy(b->path_name, path, sizeof b->path_name);
    b->have_path = 1;
  }
}

static int read_battery_live(struct monitor_battery *b)
{
  io_iterator_t it = 0;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"), &it)
      != kIOReturnSuccess || !it) return 0;
  const io_registry_entry_t batt = IOIteratorNext(it);
  IOObjectRelease(it);
  if (!batt) return 0;

  CFMutableDictionaryRef props = NULL;
  if (IORegistryEntryCreateCFProperties(batt, &props, kCFAllocatorDefault, 0) == kIOReturnSuccess && props) {
    fill_from_dict(b, props);
    CFRelease(props);
  }
  io_registry_entry_t parent = 0;
  if (IORegistryEntryGetParentEntry(batt, kIOServicePlane, &parent) == kIOReturnSuccess && parent) {
    CFMutableDictionaryRef pp = NULL;
    if (IORegistryEntryCreateCFProperties(parent, &pp, kCFAllocatorDefault, 0) == kIOReturnSuccess && pp) {
      const CFDictionaryRef charge = (CFDictionaryRef)CFDictionaryGetValue(pp, CFSTR("PianoCharge"));
      if (charge && CFGetTypeID(charge) == CFDictionaryGetTypeID()) fill_charge_dict(b, charge);
      CFRelease(pp);
    }
    IOObjectRelease(parent);
  }
  IOObjectRelease(batt);
  return b->have_voltage || b->have_input;
}

/* ---- output ---------------------------------------------------------------------------------- */

static void json_str(const char *s)
{
  putchar('"');
  for (; *s; ++s) {
    if (*s == '"' || *s == '\\') putchar('\\');
    if ((unsigned char)*s < 0x20) { printf("\\u%04x", *s); continue; }
    putchar(*s);
  }
  putchar('"');
}

static int sample(int json, int show_policy, struct monitor_battery *force_ireg)
{
  char cputxt[3200] = "", gputxt[320] = "", policytxt[1400] = "";
  const int have_cpu = sysctl_str("machdep.piano_cpufreq_state", cputxt, sizeof cputxt) >= 0;
  const int have_gpu = sysctl_str("machdep.piano_gpu_state", gputxt, sizeof gputxt) >= 0;
  const int have_policy = sysctl_str("machdep.piano_policy", policytxt, sizeof policytxt) >= 0;
  int qual607 = -1;
  size_t qlen = sizeof qual607;
  sysctlbyname("machdep.piano_gpu_qual607", &qual607, &qlen, NULL, 0);

  struct monitor_cpufreq cpu;
  memset(&cpu, 0, sizeof cpu);
  if (have_cpu) parse_cpufreq_state(cputxt, &cpu);
  struct monitor_gpu gpu;
  memset(&gpu, 0, sizeof gpu);
  if (have_gpu) parse_gpu_state(gputxt, &gpu);

  struct monitor_battery batt;
  memset(&batt, 0, sizeof batt);
  if (force_ireg) batt = *force_ireg;
  else read_battery_live(&batt);

  const double battery_w = monitor_battery_watts(&batt);
  const double pack_w = monitor_pack_watts(&batt);
  const double sys_w = monitor_system_watts(&batt);
  const long long now = (long long)time(NULL);

  if (!json) {
    if (cpu.clusters) {
      printf("CPU");
      for (unsigned i = 0; i < cpu.clusters && i < MONITOR_MAX_CLUSTERS; ++i)
        if (cpu.cl[i].have_now)
          printf(" c%u %ld%s", i, cpu.cl[i].now_mhz, cpu.cl[i].have_ceil ? "" : "");
      printf(" MHz |");
    } else printf("CPU n/a |");
    if (gpu.have)
      printf(" GPU %ld MHz L%ld%s%ld %s |", gpu.mhz, gpu.lvl, gpu.cap_mhz ? "/" : "", gpu.cap_mhz,
             gpu.why[0] ? gpu.why : "?");
    else printf(" GPU n/a |");
    if (cpu.have_skin) printf(" skin %.1f", monitor_temp_c_mC(cpu.skin_mC));
    else printf(" skin -");
    if (gpu.have) printf("/%.1f", monitor_temp_c_dC(gpu.raw_dC));
    if (cpu.have_batt && cpu.batt_valid) printf(" batt %.1f", monitor_temp_c_mC(cpu.batt_mC));
    else if (batt.have_temperature) printf(" batt %.1f", (double)batt.temperature_cC / 100.0);
    printf(" C |");
    if (batt.have_capacity) printf(" batt %ld%%", batt.capacity_pct);
    if (isfinite(pack_w)) {
      printf(" %+.1f W %s", pack_w, pack_w < 0 ? "disch" : pack_w > 0 ? "chg" : "idle");
    } else printf(" batt W -");
    if (batt.have_input) printf(" | in %.1f W", (double)batt.input_mw / 1000.0);
    else printf(" | in -");
    if (batt.have_path) printf(" %s", batt.path_name);
    if (isfinite(sys_w)) printf(" | sys ~%.1f W", sys_w == 0 ? 0.0 : sys_w);
    else printf(" | sys -");
    if (qual607 >= 0) printf(" | q607 %d", qual607);
    printf("\n");
    if (show_policy && have_policy) printf("policy: %s\n", policytxt);
    return 0;
  }

  /* --json */
  printf("{\"t\":%lld", now);
  printf(",\"cpu\":[");
  for (unsigned i = 0; i < cpu.clusters && i < MONITOR_MAX_CLUSTERS; ++i) {
    if (i) printf(",");
    printf("{\"id\":%u", i);
    if (cpu.cl[i].have_now) printf(",\"now_mhz\":%ld", cpu.cl[i].now_mhz); else printf(",\"now_mhz\":null");
    if (cpu.cl[i].have_ceil) printf(",\"ceil_mhz\":%ld", cpu.cl[i].ceil_mhz); else printf(",\"ceil_mhz\":null");
    if (cpu.cl[i].have_perfcap) printf(",\"perfcap_mhz\":%ld", cpu.cl[i].perfcap_mhz); else printf(",\"perfcap_mhz\":null");
    if (cpu.cl[i].have_limit) printf(",\"limit_mhz\":%ld", cpu.cl[i].limit_mhz); else printf(",\"limit_mhz\":null");
    printf("}");
  }
  printf("]");
  if (cpu.have_skin) printf(",\"skin_mC\":%ld,\"skin_valid\":%u", cpu.skin_mC, cpu.skin_valid);
  else printf(",\"skin_mC\":null");
  if (cpu.have_charger) printf(",\"charger_mw\":%ld", cpu.charger_mw); else printf(",\"charger_mw\":null");
  if (cpu.have_soc) printf(",\"soc_pct\":%ld", cpu.soc_pct); else printf(",\"soc_pct\":null");
  if (cpu.have_batt) printf(",\"batt_mC\":%ld,\"batt_valid\":%u", cpu.batt_mC, cpu.batt_valid);
  else printf(",\"batt_mC\":null");
  if (cpu.have_power_state) { printf(",\"power_state\":"); json_str(cpu.power_state); }
  printf(",\"gpu\":");
  if (gpu.have) {
    printf("{\"mhz\":%ld,\"lvl\":%ld,\"cap_mhz\":%ld,\"why\":", gpu.mhz, gpu.lvl, gpu.cap_mhz);
    json_str(gpu.why);
    printf(",\"skin_dC\":%ld,\"raw_dC\":%ld,\"filt_dC\":%ld,\"xo_dC\":%ld}",
           gpu.skin_dC, gpu.raw_dC, gpu.filt_dC, gpu.xo_dC);
  } else printf("null");
  printf(",\"qual607\":%d", qual607);
  printf(",\"batt\":{");
  if (batt.have_voltage) printf("\"voltage_mv\":%ld", batt.voltage_mv); else printf("\"voltage_mv\":null");
  if (batt.have_instant) printf(",\"instant_ma\":%lld", batt.instant_ma); else printf(",\"instant_ma\":null");
  if (isfinite(battery_w)) printf(",\"watts\":%.2f", battery_w);
  else printf(",\"watts\":null");
  if (batt.have_capacity) printf(",\"pct\":%ld", batt.capacity_pct); else printf(",\"pct\":null");
  if (batt.have_temperature) printf(",\"temp_cC\":%ld", batt.temperature_cC); else printf(",\"temp_cC\":null");
  if (batt.have_net) printf(",\"net_mw\":%ld", batt.net_mw); else printf(",\"net_mw\":null");
  if (batt.have_input) printf(",\"input_mw\":%ld", batt.input_mw); else printf(",\"input_mw\":null");
  if (batt.have_ibus) printf(",\"ibus_ma\":%ld", batt.ibus_ma); else printf(",\"ibus_ma\":null");
  if (batt.have_vbus) printf(",\"vbus_mv\":%ld", batt.vbus_mv); else printf(",\"vbus_mv\":null");
  if (batt.have_path) { printf(",\"path\":"); json_str(batt.path_name); } else printf(",\"path\":null");
  if (batt.have_external) printf(",\"external\":%s", batt.external ? "true" : "false");
  else printf(",\"external\":null");
  if (batt.have_charging) printf(",\"charging\":%s", batt.charging ? "true" : "false");
  else printf(",\"charging\":null");
  if (isfinite(sys_w)) printf(",\"sys_w\":%.2f", sys_w); else printf(",\"sys_w\":null");
  printf("}");
  if (have_policy) { printf(",\"policy\":"); json_str(policytxt); }
  printf("}\n");
  return 0;
}

/* ---- the selftest: the captured fixture files (tests/fixtures) and the expectations ---------- */

static char *read_file(const char *path)
{
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n < 0 || n > 16 << 20) { fclose(f); return NULL; }
  char *buf = malloc((size_t)n + 1);
  if (!buf) { fclose(f); return NULL; }
  const size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  buf[got] = 0;
  return buf;
}

static int g_fail;
static void expect(int ok, const char *what)
{
  printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) g_fail++;
}
#define EQ(a, b) ((a) == (b))

static void selftest(const char *dir)
{
  char path[512];
  #define FIXTURE(name) (snprintf(path, sizeof path, "%s/%s", dir, name), path)

  /* the full cpufreq_state: both clusters, skin, power_state, env */
  char *txt;
  if ((txt = read_file(FIXTURE("cpufreq-sample1.txt")))) {
    struct monitor_cpufreq c;
    memset(&c, 0, sizeof c);
    parse_cpufreq_state(txt, &c);
    expect(EQ(c.clusters, 2), "cpufreq: two clusters");
    expect(c.cl[0].have_now && EQ(c.cl[0].now_mhz, 1996), "cpufreq: c0 now 1996");
    expect(EQ(c.cl[0].ceil_mhz, 2745) && EQ(c.cl[0].limit_mhz, 3532), "cpufreq: c0 ceil/limit");
    expect(c.cl[1].have_now && EQ(c.cl[1].now_mhz, 3072), "cpufreq: c1 now 3072");
    expect(EQ(c.cl[1].perfcap_mhz, 3072), "cpufreq: c1 perfcap");
    expect(c.have_skin && EQ(c.skin_mC, 42890) && c.skin_valid, "cpufreq: skin 42890 mC");
    expect(c.have_charger && EQ(c.charger_mw, 7086), "cpufreq: charger 7086 mW");
    expect(c.have_soc && EQ(c.soc_pct, 60), "cpufreq: soc 60");
    expect(c.have_batt && EQ(c.batt_mC, 40900) && c.batt_valid, "cpufreq: batt 40900 mC");
    expect(c.have_power_state && EQ(strcmp(c.power_state, "ac-strong"), 0), "cpufreq: power_state ac-strong");
    free(txt);
  } else { g_fail++; printf("FAIL cpufreq fixture missing\n"); }

  /* the capture-truncated line keeps everything before the cut */
  if ((txt = read_file(FIXTURE("truncated-dtab.txt")))) {
    struct monitor_cpufreq t;
    memset(&t, 0, sizeof t);
    parse_cpufreq_state(txt, &t);
    expect(EQ(t.clusters, 1) && EQ(t.cl[0].now_mhz, 2745) && EQ(t.cl[0].ceil_mhz, 2745),
           "truncated: c0 fields before the cut survive");
    expect(t.cl[0].have_perfcap == 0 && t.clusters == 1, "truncated: cut field absent");
    expect(t.have_skin && EQ(t.skin_mC, 42865), "truncated: skin survives");
    free(txt);
  } else { g_fail++; printf("FAIL truncated fixture missing\n"); }

  /* garbled: no keys, wrong values, an empty string */
  {
    struct monitor_cpufreq g;
    memset(&g, 0, sizeof g);
    expect(!parse_cpufreq_state("", &g) && g.clusters == 0, "garbled: empty line parses to nothing");
    parse_cpufreq_state("perf=1 nonsense @#$ c0 now_mhz=zzz now_mhz=1234", &g);
    expect(EQ(g.cl[0].now_mhz, 1234), "garbled: bad value then good value");
  }

  /* the gpu state */
  if ((txt = read_file(FIXTURE("gpu-sample1.txt")))) {
    struct monitor_gpu u;
    memset(&u, 0, sizeof u);
    parse_gpu_state(txt, &u);
    expect(u.have && EQ(u.mhz, 222) && EQ(u.lvl, 2), "gpu: mhz 222 lvl 2");
    expect(EQ(u.cap_mhz, 1050) && EQ(strcmp(u.why, "demand"), 0), "gpu: cap 1050 why demand");
    expect(EQ(strcmp(u.bind, "skinband"), 0), "gpu: bind skinband");
    expect(EQ(u.skin_dC, 428) && EQ(u.raw_dC, 722) && EQ(u.filt_dC, 736) && EQ(u.xo_dC, 513),
           "gpu: deci-C temperatures");
    free(txt);
  } else { g_fail++; printf("FAIL gpu fixture missing\n"); }
  {
    struct monitor_gpu n;
    memset(&n, 0, sizeof n);
    parse_gpu_state("none (the fullopp guard has not reported yet)", &n);
    expect(!n.have, "gpu: the none line is have=0");
  }

  /* the battery subtree of s-1: u64-wrapped negatives, centi-C, dict keys */
  if ((txt = read_file(FIXTURE("ireg-s1.txt")))) {
    struct monitor_battery b;
    memset(&b, 0, sizeof b);
    parse_ioreg_battery(txt, &b);
    expect(b.have_voltage && EQ(b.voltage_mv, 3973), "ireg s1: voltage 3973 mV");
    expect(b.have_instant && EQ(b.instant_ma, -1090), "ireg s1: instant -1090 mA (u64 wrap)");
    expect(b.have_amperage && EQ(b.amperage_ma, -943), "ireg s1: amperage -943 mA");
    expect(b.have_input && EQ(b.input_mw, 7069) && EQ(b.ibus_ma, 1494) && EQ(b.vbus_mv, 4732),
           "ireg s1: PianoCharge input/IBUS/VBUS");
    expect(b.have_path && EQ(strcmp(b.path_name, "USB 5 V"), 0), "ireg s1: path USB 5 V");
    expect(b.have_temperature && EQ(b.temperature_cC, 4140), "ireg s1: temperature 41.40 C");
    expect(b.have_capacity && EQ(b.capacity_pct, 60) && !b.charging && b.external, "ireg s1: 60 %, AC, not charging");
    const double w = monitor_battery_watts(&b);
    expect(w < -4.32 && w > -4.34, "ireg s1: battery watts about -4.33 (3973 mV x -1090 mA)");
    const double sys1 = monitor_system_watts(&b);
    expect(sys1 > 11.38 && sys1 < 11.41, "ireg s1: system estimate 7.069 input + 4.33 discharge");
    free(txt);
  } else { g_fail++; printf("FAIL ireg-s1 fixture missing\n"); }

  /* s-4: PD attach in flight, InputMW 0, path from the dict */
  if ((txt = read_file(FIXTURE("ireg-s4.txt")))) {
    struct monitor_battery s4;
    memset(&s4, 0, sizeof s4);
    parse_ioreg_battery(txt, &s4);
    expect(s4.have_input && EQ(s4.input_mw, 0) && s4.have_path && EQ(strcmp(s4.path_name, "PD 5 V"), 0),
           "ireg s4: input 0, path PD 5 V");
    expect(s4.have_instant && EQ(s4.instant_ma, -2794), "ireg s4: instant -2794 mA");
    expect(s4.have_temperature && EQ(s4.temperature_cC, 4010), "ireg s4: temperature 40.10 C");
    free(txt);
  } else { g_fail++; printf("FAIL ireg-s4 fixture missing\n"); }

  /* s-5: charging on USB 5 V (pad1's reported line): the system estimate is the input minus the
   * battery charge power; PianoNetPowerMW (+ charging) is the pack side when published */
  if ((txt = read_file(FIXTURE("ireg-s5.txt")))) {
    struct monitor_battery s5;
    memset(&s5, 0, sizeof s5);
    parse_ioreg_battery(txt, &s5);
    expect(s5.have_input && EQ(s5.input_mw, 8400) && s5.have_net && EQ(s5.net_mw, 5200),
           "ireg s5: input 8400 mW, net 5200 mW (+ charging)");
    expect(s5.have_instant && EQ(s5.instant_ma, 1182) && s5.charging && EQ(s5.capacity_pct, 70),
           "ireg s5: instant +1182 mA, charging, 70 %");
    const double w5 = monitor_battery_watts(&s5);
    expect(w5 > 5.19 && w5 < 5.21, "ireg s5: battery watts about +5.2 (4400 mV x 1182 mA)");
    const double sys5 = monitor_system_watts(&s5);
    expect(sys5 > 3.19 && sys5 < 3.21, "ireg s5: system estimate 8.4 in - 5.2 chg = 3.2 W");
    free(txt);
  } else { g_fail++; printf("FAIL ireg-s5 fixture missing\n"); }

  const struct {
    const char *file;
    int external, charging;
    long input_mw;                  /* -1 means absent in the fixture */
    double pack_w, sys_w;
  } power[] = {
    {"power-charging.txt",      1, 1, 40500, 31.2, 9.3},
    {"power-weak-charger.txt",  1, 0,   400, -8.0, 8.4},
    {"power-on-battery.txt",    0, 0,    -1, -8.4, 8.4},
    {"power-missing-input.txt", 1, 0,    -1, -7.9, NAN},
  };
  for (size_t i = 0; i < sizeof power / sizeof power[0]; i++) {
    struct monitor_battery b = {0};
    txt = read_file(FIXTURE(power[i].file));
    expect(txt && parse_ioreg_battery(txt, &b), power[i].file);
    free(txt);
    expect(b.have_external && b.external == power[i].external &&
           b.have_charging && b.charging == power[i].charging, "power fixture: attachment and charge flags");
    expect(b.have_input ? b.input_mw == power[i].input_mw : power[i].input_mw == -1,
           "power fixture: measured input, or missing");
    expect(fabs(monitor_pack_watts(&b) - power[i].pack_w) < 0.001, "power fixture: signed net pack watts");
    double sys_w = monitor_system_watts(&b);
    expect(isnan(power[i].sys_w) ? isnan(sys_w) : fabs(sys_w - power[i].sys_w) < 0.001,
           "power fixture: system watts, or missing");
  }
  struct monitor_battery partial = {.have_voltage = 1, .voltage_mv = 4000, .have_input = 1, .input_mw = 400};
  expect(isnan(monitor_pack_watts(&partial)) && isnan(monitor_system_watts(&partial)),
         "power: unknown pack flow does not invent battery or system watts");
  struct monitor_battery zero = {.have_net = 1};
  expect(isnan(monitor_system_watts(&zero)), "power: unknown attachment cannot supply zero input");
  zero.have_input = 1;
  expect(monitor_pack_watts(&zero) == 0 && monitor_system_watts(&zero) == 0, "power: measured zero is valid");

  /* a battery subtree with none of our keys must not fabricate values */
  {
    struct monitor_battery e;
    memset(&e, 0, sizeof e);
    expect(!parse_ioreg_battery("\"Nothing\" = 1\n", &e) && !e.have_voltage && !e.have_path,
           "ireg: unrelated dump parses to nothing");
  }

  #undef FIXTURE
  printf("%s: %d failure%s\n", g_fail ? "SELFTEST FAIL" : "selftest pass", g_fail, g_fail == 1 ? "" : "s");
}

/* ---- main ------------------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
  setvbuf(stdout, NULL, _IOLBF, 0);            /* one sample per line, also when piped */
  int json = 0, once = 0, show_policy = 0, run_selftest = 0;
  long interval_ms = 1000;
  const char *ireg_path = NULL, *fixtures = "tests/fixtures";
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--json")) json = 1;
    else if (!strcmp(argv[i], "--once")) once = 1;
    else if (!strcmp(argv[i], "--policy")) show_policy = 1;
    else if (!strcmp(argv[i], "--selftest")) run_selftest = 1;
    else if (!strcmp(argv[i], "--ireg") && i + 1 < argc) ireg_path = argv[++i];
    else if (!strcmp(argv[i], "--fixtures") && i + 1 < argc) fixtures = argv[++i];
    else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval_ms = strtol(argv[++i], NULL, 10);
    else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
      printf("usage: piano-top [--json] [--once] [--interval MS] [--policy] [--ireg FILE] "
             "[--selftest [--fixtures DIR]]\n");
      return 0;
    } else { fprintf(stderr, "piano-top: unknown argument %s\n", argv[i]); return 2; }
  }
  if (run_selftest) { selftest(fixtures); return g_fail ? 1 : 0; }

  struct monitor_battery forced;
  struct monitor_battery *force = NULL;
  if (ireg_path) {
    char *text = read_file(ireg_path);
    if (!text) { fprintf(stderr, "piano-top: cannot read %s\n", ireg_path); return 2; }
    memset(&forced, 0, sizeof forced);
    parse_ioreg_battery(text, &forced);
    free(text);
    force = &forced;
  }

  do {
    sample(json, show_policy, force);
    if (!once) {
      const struct timespec ts = { interval_ms / 1000, (interval_ms % 1000) * 1000000L };
      nanosleep(&ts, NULL);
    }
  } while (!once);
  return 0;
}
