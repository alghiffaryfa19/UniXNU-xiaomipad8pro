/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host test harness for the Piano Remote engine (tooling/ir/SPEC.md §6).
 * Modes: default = run all tests; --goldgen <fixtures> <golden-dir> = regenerate the
 * golden irext vectors from the fixtures DIRECTLY via ir_binary_open (raw decode is
 * checked against the SPEC's known values first), then write the engine-normalized
 * (odd, trailing space dropped) wire list to <golden-dir>/<case>.txt.
 *
 * The decoders/encoders here are implemented INDEPENDENTLY from the same SPEC §3 facts
 * (not calling the engine) so a round-trip is a real cross-check.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ir_decode.h"
#include "PrRemoteEngine.h"
#include "pr_internal.h"
#include "IrEncoders.h"

static int g_pass, g_fail;
#define CHECK(cond, name) do { \
  if (cond) { g_pass++; } \
  else { g_fail++; printf("FAIL: %s\n", (name)); } \
} while (0)

/* ---------------- file helpers ---------------- */

static unsigned char *read_file(const char *path, size_t *len)
{
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long n = ftell(f);
  rewind(f);
  if (n <= 0 || n > (1 << 22)) { fclose(f); return NULL; }
  unsigned char *buf = malloc((size_t)n);
  if (!buf || fread(buf, (size_t)n, 1, f) != 1) { free(buf); fclose(f); return NULL; }
  fclose(f);
  *len = (size_t)n;
  return buf;
}

/* golden files: '#'-comment lines allowed, durations are whitespace-separated u32s */
static int golden_load(const char *dir, const char *name, uint32_t *out, int cap)
{
  char path[512];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  size_t len;
  unsigned char *buf = read_file(path, &len);
  if (!buf) return -1;
  int n = 0;
  char *lsave = NULL, *tsave = NULL;
  for (char *line = strtok_r((char *)buf, "\n", &lsave); line; line = strtok_r(NULL, "\n", &lsave)) {
    if (line[0] == '#') continue;
    for (char *tok = strtok_r(line, " \t\r", &tsave); tok; tok = strtok_r(NULL, " \t\r", &tsave)) {
      if (n >= cap) { free(buf); return -1; }
      out[n++] = (uint32_t)strtoul(tok, NULL, 10);
    }
  }
  free(buf);
  return n;
}

static void golden_write(const char *dir, const char *name, const uint32_t *us, int n, int raw_n)
{
  char path[512];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  FILE *f = fopen(path, "w");
  fprintf(f, "# raw irext decode was %d entries; wire list (odd rule: trailing space dropped)\n", raw_n);
  for (int i = 0; i < n; i++) fprintf(f, "%u%c", us[i], i + 1 == n ? '\n' : ' ');
  fclose(f);
}

/* ---------------- flipper .ir parser (independent) ---------------- */

typedef struct {
  char     name[64];
  int      type;          /* 0 parsed, 1 raw */
  unsigned proto, bits;
  unsigned a, c;          /* multi-byte fields: byte0 = low byte (SPEC §3, .ir is LE) */
  unsigned freq, duty;
  unsigned raw[512];
  int      raw_n;
} IrCmd;

static int hexbyte(const char *tok)
{
  return (int)strtol(tok, NULL, 16);
}

static int proto_of(const char *p)
{
  if (!strcmp(p, "NEC"))    return 1;
  if (!strcmp(p, "NECext")) return 2;
  if (!strcmp(p, "Samsung32")) return 3;
  if (!strcmp(p, "SIRC") || !strcmp(p, "SIRC12")) return 4;
  if (!strcmp(p, "SIRC15") || !strcmp(p, "SIRC20")) return 5;
  if (!strcmp(p, "RC5"))    return 6;
  if (!strcmp(p, "RC6"))    return 7;
  return 0;
}

static int parse_ir_file(const char *path, IrCmd *cmds, int max_cmds)
{
  size_t len;
  unsigned char *buf = read_file(path, &len);
  if (!buf) return -1;
  int n = 0;
  IrCmd *cur = NULL;
  char *save = NULL;
  for (char *line = strtok_r((char *)buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    size_t llen = strlen(line);                       /* fixtures may be CRLF (Vizio) */
    while (llen && (line[llen - 1] == '\r' || line[llen - 1] == '\n')) line[--llen] = '\0';
    while (line[0] == ' ') line++;
    if (!strncmp(line, "name:", 5)) {
      if (n >= max_cmds) break;
      cur = &cmds[n++];
      memset(cur, 0, sizeof(*cur));
      const char *v = line + 5;
      while (*v == ' ') v++;
      snprintf(cur->name, sizeof(cur->name), "%s", v);
      cur->proto = 0;
    } else if (cur) {
      if (!strncmp(line, "type:", 5)) {
        cur->type = strstr(line, "raw") ? 1 : 0;
      } else if (!strncmp(line, "protocol:", 9)) {
        char p[32];
        const char *v = line + 9;
        while (*v == ' ') v++;
        snprintf(p, sizeof(p), "%s", v);
        cur->proto = (unsigned)proto_of(p);
        cur->bits = !strcmp(p, "SIRC12") ? 12u : !strcmp(p, "SIRC15") ? 15u : !strcmp(p, "SIRC20") ? 20u : 0u;
      } else if (!strncmp(line, "address:", 8)) {
        unsigned b0 = (unsigned)hexbyte(strtok(line + 8, " \t"));
        char *b1 = strtok(NULL, " \t");
        cur->a = b0 | ((b1 ? (unsigned)hexbyte(b1) : 0u) << 8);
      } else if (!strncmp(line, "command:", 8)) {
        unsigned b0 = (unsigned)hexbyte(strtok(line + 8, " \t"));
        char *b1 = strtok(NULL, " \t");
        cur->c = b0 | ((b1 ? (unsigned)hexbyte(b1) : 0u) << 8);
      } else if (!strncmp(line, "frequency:", 10)) {
        cur->freq = (unsigned)strtoul(line + 10, NULL, 10);
      } else if (!strncmp(line, "duty_cycle:", 11)) {
        cur->duty = (unsigned)(strtod(line + 11, NULL) * 100.0 + 0.5);
      } else if (!strncmp(line, "data:", 5)) {
        cur->raw_n = 0;
        for (char *tok = strtok(line + 5, " \t"); tok; tok = strtok(NULL, " \t")) {
          if (cur->raw_n >= 512) break;
          cur->raw[cur->raw_n++] = (unsigned)strtoul(tok, NULL, 10);
        }
      }
    }
  }
  free(buf);
  return n;
}

/* brand = first '_' separated token of the file stem; model = the whole stem
   (matches the converter: flipper brand = the ascii dir name, model = the file stem) */
static void stem_parts(const char *fname, char *brand, size_t bcap, char *model, size_t mcap)
{
  char stem[128];
  snprintf(stem, sizeof(stem), "%s", fname);
  char *dot = strstr(stem, ".ir");
  if (dot) *dot = '\0';
  snprintf(model, mcap, "%s", stem);
  char *us = strchr(stem, '_');
  if (us) *us = '\0';
  snprintf(brand, bcap, "%s", stem);
}

/* ---------------- independent reference decoders (Flipper semantics, SPEC §3) ---------------- */

/* LSB-first bit stream -> the 4 address/command bytes */
static void lsb_bytes(const unsigned *bits, unsigned nb, unsigned out[4])
{
  out[0] = out[1] = out[2] = out[3] = 0;
  for (unsigned b = 0; b < nb; b++)
    if (bits[b]) out[b / 8u] |= 1u << (b % 8u);
}

static int dec_nec(const uint32_t *d, int n, unsigned *addr, unsigned *cmd)
{
  if (n != 67 || d[0] != 9000u || d[1] != 4500u || d[66] != 560u) return -1;
  unsigned bits[32];
  for (unsigned b = 0; b < 32u; b++) {
    if (d[2 + 2 * b] != 560u) return -1;
    uint32_t sp = d[3 + 2 * b];
    if (sp != 560u && sp != 1690u) return -1;
    bits[b] = sp > 1000u;
  }
  unsigned by[4];
  lsb_bytes(bits, 32u, by);
  if (by[1] != ((~by[0]) & 0xffu) || by[3] != ((~by[2]) & 0xffu)) return -1;
  *addr = by[0];
  *cmd = by[2];
  return 0;
}

static int dec_necext(const uint32_t *d, int n, unsigned *a, unsigned *c)
{
  if (n != 67 || d[0] != 9000u || d[1] != 4500u || d[66] != 560u) return -1;
  unsigned bits[32];
  for (unsigned b = 0; b < 32u; b++) {
    if (d[2 + 2 * b] != 560u) return -1;
    uint32_t sp = d[3 + 2 * b];
    if (sp != 560u && sp != 1690u) return -1;
    bits[b] = sp > 1000u;
  }
  unsigned by[4];
  lsb_bytes(bits, 32u, by);
  *a = by[0] | (by[1] << 8);          /* addr_lo, addr_hi, LE (SPEC §3) */
  *c = by[2] | (by[3] << 8);          /* cmd, ~cmd, LE */
  return 0;
}

static int dec_samsung32(const uint32_t *d, int n, unsigned *addr, unsigned *cmd)
{
  if (n != 67 || d[0] != 4500u || d[1] != 4500u || d[66] != 550u) return -1;
  unsigned bits[32];
  for (unsigned b = 0; b < 32u; b++) {
    if (d[2 + 2 * b] != 550u) return -1;
    uint32_t sp = d[3 + 2 * b];
    if (sp != 550u && sp != 1650u) return -1;
    bits[b] = sp > 1000u;
  }
  unsigned by[4];
  lsb_bytes(bits, 32u, by);
  if (by[1] != by[0] || by[3] != ((~by[2]) & 0xffu)) return -1;   /* addr twice, cmd, ~cmd */
  *addr = by[0];
  *cmd = by[2];
  return 0;
}

static int dec_sirc(const uint32_t *d, int n, unsigned bits, unsigned *cmd, unsigned *addr)
{
  if (bits != 12u && bits != 15u && bits != 20u) return -1;
  if (n != (int)(2u + 2u * bits + 1u) || d[0] != 2400u || d[1] != 600u) return -1;
  if (d[2 + 2 * bits] != 600u) return -1;                       /* appended trailing mark */
  unsigned value = 0;
  for (unsigned b = 0; b < bits; b++) {
    uint32_t mark = d[2 + 2 * b];
    if (mark != 600u && mark != 1200u) return -1;               /* standard 600|1200 marks */
    if (d[3 + 2 * b] != 600u) return -1;                        /* space always 600 */
    if (mark == 1200u) value |= 1u << b;                        /* LSB-first VALUE order */
  }
  *cmd = value & 0x7fu;
  *addr = value >> 7;
  return 0;
}

/* RC5: the wire list is the run-length encoding of the manchester half-bit states with the
   leading space (first cell's space half) dropped and a trailing space dropped if present.
   Rebuild the 28-slot state stream by expanding each entry into round(us/889) slots,
   prepend the dropped leading space, pad the dropped trailing space, then pair the cells. */
static int dec_rc5(const uint32_t *d, int n, unsigned *addr, unsigned *cmd)
{
  int slots[30];
  int ns = 0;
  slots[ns++] = 0;                                     /* the dropped leading space */
  for (int i = 0; i < n; i++) {
    int cnt = (int)((d[i] + 444u) / 889u);             /* round to the nearest half-bit count */
    int st = (i % 2 == 0) ? 1 : 0;                     /* the list alternates, entry 0 is a pulse */
    for (int k = 0; k < cnt; k++) {
      if (ns >= 30) return -1;
      slots[ns++] = st;
    }
  }
  while (ns < 28 && ns < 30) slots[ns++] = 0;         /* dropped trailing space */
  if (ns != 28) return -1;
  unsigned bits[14];
  for (int b = 0; b < 14; b++) {
    int a = slots[2 * b], c = slots[2 * b + 1];
    if (a == 0 && c == 1) bits[b] = 1u;
    else if (a == 1 && c == 0) bits[b] = 0u;
    else return -1;
  }
  if (bits[0] != 1u || bits[1] != 1u) return -1;      /* the two start bits */
  unsigned ad = 0, cm = 0;
  for (int b = 0; b < 5; b++) ad = (ad << 1) | bits[3 + b];    /* address MSB first */
  for (int b = 0; b < 6; b++) cm = (cm << 1) | bits[8 + b];    /* command MSB first */
  *addr = ad;
  *cmd = cm;
  return 0;
}

/* RC6 mode 0: entries 0/1 are the 2666 header mark and the header space merged with the
   start bit's leading space (always 889+444 = 1333). Rebuild the 44-slot data stream:
   prepend the start-bit's space slot, expand entries 2.. into round(us/444) slots, pad
   the dropped trailing space, then decode start/mode/toggle/addr/cmd cells. */
static int dec_rc6(const uint32_t *d, int n, unsigned *addr, unsigned *cmd)
{
  if (n < 3 || d[0] != 2666u) return -1;
  int slots[52];
  int ns = 0;
  slots[ns++] = 0;                                    /* start bit's leading space (merged) */
  for (int i = 2; i < n; i++) {
    int cnt = (int)((d[i] + 222u) / 444u);
    int st = (i % 2 == 0) ? 1 : 0;                    /* entry 2 is a pulse, list alternates */
    for (int k = 0; k < cnt; k++) {
      if (ns >= 52) return -1;
      slots[ns++] = st;
    }
  }
  while (ns < 44 && ns < 52) slots[ns++] = 0;        /* dropped trailing space */
  if (ns != 44) return -1;
  /* start bit (1): (space, mark) */
  if (slots[0] != 0 || slots[1] != 1) return -1;
  /* mode bits 000: (mark, space) x3 */
  for (int b = 0; b < 3; b++)
    if (slots[2 + 2 * b] != 1 || slots[3 + 2 * b] != 0) return -1;
  /* toggle, double-width halves */
  int tog;
  if (slots[8] == 1 && slots[9] == 1 && slots[10] == 0 && slots[11] == 0) tog = 0;
  else if (slots[8] == 0 && slots[9] == 0 && slots[10] == 1 && slots[11] == 1) tog = 1;
  else return -1;
  (void)tog;
  unsigned ad = 0, cm = 0;
  for (int b = 0; b < 8; b++) {
    int a = slots[12 + 2 * b], c = slots[13 + 2 * b];
    if (a == 0 && c == 1) ad = (ad << 1) | 1u;
    else if (a == 1 && c == 0) ad = (ad << 1);
    else return -1;
    a = slots[28 + 2 * b]; c = slots[29 + 2 * b];
    if (a == 0 && c == 1) cm = (cm << 1) | 1u;
    else if (a == 1 && c == 0) cm = (cm << 1);
    else return -1;
  }
  *addr = ad;
  *cmd = cm;
  return 0;
}

/* ---------------- golden case table (SPEC §6 golden irext vectors) ---------------- */

static const struct {
  const char *fx;    /* fixture under <fxdir>/irext */
  int cat, sub;
  int key;           /* TV/STB key or AC function (0 power) */
  const char *golden;
} k_cases[] = {
  { "tv_nec_m50560.bin",  2, 1, 0, "tv_nec_m50560_cat2_sub1_key0.txt" },
  { "tv_nec_m50560.bin",  2, 1, 7, "tv_nec_m50560_cat2_sub1_key7.txt" },
  { "ac_gree_10727.bin",  1, 1, 0, "ac_gree_10727_cat1_sub1_func0_cool26_auto_swingon.txt" },
  { "ac_midea_1.bin",     1, 1, 0, "ac_midea_1_cat1_sub1_func0_cool26_auto_swingon.txt" },
  { "ac_haier_1.bin",     1, 1, 0, "ac_haier_1_cat1_sub1_func0_cool26_auto_swingon.txt" },
  { "stb_rc6_1.bin",      3, 1, 0, "stb_rc6_1_cat3_sub1_key0.txt" },
  { "tv_rc5_saa3010.bin", 2, 1, 0, "tv_rc5_saa3010_cat2_sub1_key0.txt" },
};

/* the standard AC state the goldens are recorded at (cool 26 auto fan, swing on, power on) */
static void golden_ac(t_remote_ac_status *ac)
{
  memset(ac, 0, sizeof(*ac));
  ac->ac_power = AC_POWER_ON;
  ac->ac_mode = AC_MODE_COOL;
  ac->ac_temp = AC_TEMP_26;
  ac->ac_wind_speed = AC_WS_AUTO;
  ac->ac_wind_dir = AC_SWING_ON;
}

/* raw decode of one golden case straight through the vendored decoder (no irlib).
   Returns the raw entry count, or -1. */
static int raw_decode_case(const char *fxdir, int idx, uint32_t *raw, int cap)
{
  char path[512];
  snprintf(path, sizeof(path), "%s/irext/%s", fxdir, k_cases[idx].fx);
  size_t len;
  unsigned char *buf = read_file(path, &len);
  if (!buf) return -1;
  if (len > 0xffffu) { free(buf); return -1; }
  t_remote_ac_status ac;
  golden_ac(&ac);
  UINT16 ud[1024];
  INT8 r = ir_binary_open((UINT8)k_cases[idx].cat, (UINT8)k_cases[idx].sub, buf, (UINT16)len);
  int n = -1;
  if (r == IR_DECODE_SUCCEEDED) {
    memset(ud, 0, sizeof(ud));
    UINT16 cnt = ir_decode((UINT8)k_cases[idx].key, ud, k_cases[idx].cat == 1 ? &ac : NULL);
    ir_close();
    if (cnt > 0 && cnt <= cap) {
      n = cnt;
      for (int i = 0; i < n; i++) raw[i] = ud[i];
    }
  }
  free(buf);
  return n;
}

/* engine rule: an even raw list ends on a trailing space → drop it (odd count for PianoIR) */
static int normalize_wire(int n)
{
  if ((n & 1) == 0) n--;
  return n;
}

static int known_raw_checks(int idx, const uint32_t *raw, int n)
{
  if (idx == 0 || idx == 1)   /* m50560 key 0 and 7 */
    return n == 114 && raw[0] == 8400 && raw[1] == 4200 && raw[2] == 520 &&
           raw[3] == 530 && raw[4] == 520 && raw[5] == 1580;
  if (idx == 2)               /* gree power cool 26 auto: 279 entries, known leading runs */
    return n == 279 && raw[0] == 9000 && raw[1] == 4500 && raw[2] == 610 && raw[3] == 1680 &&
           raw[4] == 610 && raw[5] == 580 && raw[6] == 610 && raw[7] == 580 &&
           raw[8] == 610 && raw[9] == 1680;
  if (idx == 3 || idx == 4)   /* SPEC §6: Midea/Haier must decode >50 entries */
    return n > 50;
  return n > 0;
}

static int stub_matches(const uint32_t *gold, int n)
{
  if ((int)pr_host_tx_last_count != n) return 0;
  for (int i = 0; i < n; i++)
    if (pr_host_tx_last[i] != gold[i]) return 0;
  return 1;
}

static int find_brand(int cat, const char *name)
{
  for (int i = 0; i < pr_brand_count(cat); i++)
    if (!strcmp(pr_brand_name(cat, i), name)) return i;
  return -1;
}

static int find_model(int cat, int b, const char *name)
{
  for (int m = 0; m < pr_model_count(cat, b); m++)
    if (!strcmp(pr_model_name(cat, b, m), name)) return m;
  return -1;
}

/* ---------------- hand-computed analytic expected arrays (SPEC §3) ---------------- */

static const uint32_t sirc_exp[] = {           /* SIRC 12-bit cmd 0x0E dev 0x01 → value 0x8E */
  2400u, 600u,
  600u, 600u,     /* bit0 = 0 */
  1200u, 600u,    /* bit1 = 1 */
  1200u, 600u,    /* bit2 = 1 */
  1200u, 600u,    /* bit3 = 1 */
  600u, 600u,     /* bit4 = 0 */
  600u, 600u,     /* bit5 = 0 */
  600u, 600u,     /* bit6 = 0 */
  1200u, 600u,    /* bit7 = 1 (dev bit 0) */
  600u, 600u, 600u, 600u, 600u, 600u, 600u, 600u,   /* bits 8..11 = 0 */
  600u            /* appended final mark: SIRC frames end on the last bit's space */
};

static const uint32_t rc6_exp[] = {            /* RC6 mode0 addr 0x00 cmd 0x00 toggle 0 */
  2666u, 1333u,                       /* header mark; header space merged with start-bit space */
  888u,                                /* start bit's mark merged with mode bit0's mark */
  444u, 444u, 444u, 444u, 444u,       /* mode 000 halves */
  888u, 888u,                          /* toggle: double-width halves (bit 0 → mark, space) */
  444u,444u, 444u,444u, 444u,444u, 444u,444u,
  444u,444u, 444u,444u, 444u,444u, 444u,444u,   /* addr 8 zeros: (mark, space) x8 */
  444u,444u, 444u,444u, 444u,444u, 444u,444u,
  444u,444u, 444u,444u, 444u,444u, 444u         /* cmd 8 zeros, trailing space dropped */
};

/* independent Samsung32 builder (SPEC §3 facts: addr twice, cmd, ~cmd; LSB-first per byte) */
static int ref_samsung32(unsigned addr, unsigned cmd, uint32_t *us)
{
  unsigned k = 0;
  us[k++] = 4500u;
  us[k++] = 4500u;
  const unsigned bytes[4] = { addr, addr, cmd, (~cmd) & 0xffu };
  for (int q = 0; q < 4; q++)
    for (unsigned b = 0; b < 8u; b++) {
      us[k++] = 550u;
      us[k++] = ((bytes[q] >> b) & 1u) ? 1650u : 550u;
    }
  us[k++] = 550u;
  return (int)k;   /* 67 */
}

/* ---------------- goldgen ---------------- */

static int run_goldgen(const char *fxdir, const char *golddir)
{
  uint32_t raw[1024], wire[1024];
  for (unsigned i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
    int n = raw_decode_case(fxdir, (int)i, raw, 1024);
    CHECK(n > 0 && known_raw_checks((int)i, raw, n), k_cases[i].fx);
    int w = normalize_wire(n);
    memcpy(wire, raw, (size_t)w * sizeof(uint32_t));
    CHECK(pr_shape_ok(wire, w) == 1, k_cases[i].golden);
    golden_write(golddir, k_cases[i].golden, wire, w, n);
    printf("goldgen %s: raw %d -> wire %d\n", k_cases[i].golden, n, w);
  }
  return g_fail == 0 ? 0 : 1;
}

/* ---------------- the test suite ---------------- */

/* the mini manifest's pinyin availability flag (any key whose name contains "pinyin") */
static int manifest_pinyin(void)
{
  size_t len;
  unsigned char *buf = read_file("out/ir/irlib-mini.json", &len);
  if (!buf) return 0;
  int ok = 0;
  char *p = strstr((char *)buf, "pinyin");
  if (p)
    for (char *q = p; q < p + 160 && *q; q++)
      if (!strncmp(q, "true", 4)) { ok = 1; break; }
  free(buf);
  return ok;
}

static int run_tests(const char *fxdir, const char *golddir)
{
  char err[256];
  uint32_t raw[1024], gold[1024], buf[1024];

  /* --- 1. golden provenance: fixtures decoded directly, matches the committed goldens --- */
  for (unsigned i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
    int n = raw_decode_case(fxdir, (int)i, raw, 1024);
    CHECK(n > 0 && known_raw_checks((int)i, raw, n), k_cases[i].fx);
    int w = normalize_wire(n);
    int g = golden_load(golddir, k_cases[i].golden, gold, 1024);
    CHECK(g == w && !memcmp(gold, raw, (size_t)w * sizeof(uint32_t)), k_cases[i].golden);
    CHECK(pr_shape_ok(gold, g) == 1, "shape golden");
  }

  /* --- 2. mini-irlib loads and the API shape is right --- */
  CHECK(pr_open("out/ir/irlib-mini.bin", err, sizeof(err)) == 0, "pr_open mini");
  CHECK(pr_category_count() == 3, "category count 3");
  CHECK(pr_category_id(0) == 1 && pr_category_id(1) == 2 && pr_category_id(2) == 3, "ids {1,2,3}");
  CHECK(strlen(pr_category_name(0)) > 0 && strlen(pr_category_name(1)) > 0 &&
        strlen(pr_category_name(2)) > 0, "category names");

  int gree = find_brand(1, "格力");
  int midea = find_brand(1, "美的");
  int haier = find_brand(1, "海尔");
  CHECK(gree >= 0 && midea >= 0 && haier >= 0, "ac zh brands");
  int pinyin_ok = manifest_pinyin();
  if (pinyin_ok)
    CHECK(!strcmp(pr_brand_py(1, gree), "geli"), "geli pinyin");
  else
    CHECK(pr_brand_py(1, gree)[0] == '\0', "py empty when no pinyin");
  CHECK(!strcmp(pr_brand_en(1, gree), "GREE"), "gree en");

  int mitsu = find_brand(1, "Mitsubishi");
  CHECK(mitsu >= 0 && pr_model_kind(1, mitsu, 0) == 2 && (pr_model_flags(1, mitsu, 0) & 1) == 1,
        "flipper Mitsubishi AC");
  CHECK(pr_cmd_count(1, mitsu, 0) > 0 && strlen(pr_cmd_name(1, mitsu, 0, 0)) > 0, "mitsubishi cmds");

  for (int b = 0; b < pr_brand_count(2); b++) {
    CHECK(pr_model_count(2, b) > 0, "cat2 model count");
    for (int m = 0; m < pr_model_count(2, b); m++)
      CHECK(strlen(pr_model_name(2, b, m)) > 0, "cat2 model name");
  }
  int irext_tv = 0, flipper_tv = 0;
  for (int b = 0; b < pr_brand_count(2); b++)
    for (int m = 0; m < pr_model_count(2, b); m++)
      if (pr_model_kind(2, b, m) == 1) irext_tv++; else flipper_tv++;
  CHECK(irext_tv == 2, "two irext TV models");
  CHECK(flipper_tv == 5, "five flipper TV models");
  CHECK(find_brand(2, "Philips") >= 0 && find_brand(2, "Samsung") >= 0 &&
        find_brand(2, "Sencor") >= 0 && find_brand(2, "Vizio") >= 0, "flipper TV brands");
  int samsung_b = find_brand(2, "Samsung");
  CHECK(pr_model_count(2, samsung_b) == 2, "Samsung two models");

  /* STB display flows purely through the stored strings: brand = city, model = operator */
  CHECK(pr_model_count(3, 0) == 1 && pr_model_kind(3, 0, 0) == 1 &&
        !strcmp(pr_brand_name(3, 0), "北京市") &&
        !strcmp(pr_model_name(3, 0, 0), "海淀有线"),
        "STB city/operator display");

  /* --- 3. key tables (built from the vendored KEY_* defines) --- */
  CHECK(pr_key_count(2) == 24 && !strcmp(pr_key_name(2, 0), "电源") &&
        !strcmp(pr_key_name(2, 7), "音量+") && !strcmp(pr_key_name(2, 10), "信号源"), "TV keys");
  CHECK(pr_key_count(1) == 6 && !strcmp(pr_key_name(1, 5), "摆风"), "AC keys");
  CHECK(pr_key_count(3) == 24 && pr_key_count(99) == 0, "STB keys + unknown cat");

  /* --- 4. AC capability probe (SPEC: cool indices 0..14 on the Gree fixture) --- */
  int tmin = -99, tmax = -99;
  unsigned mm = 0, fm = 0, sm = 0;
  CHECK(pr_ac_probe(1, gree, 0, 0, &tmin, &tmax, &mm, &fm, &sm) == 0, "gree probe ok");
  CHECK(tmin <= 10 && tmax >= 14, "gree temp index range");
  CHECK(mm != 0, "gree mode mask");

  /* --- 5. engine sends through mini-irlib == committed goldens --- */
  CHECK(pr_tx_open() == 0 && pr_driver_ready() == 1, "tx open / driver ready");
  PrAcState st = { 0, 0, 26, 0, 0 };          /* power on, cool, 26, swing on, fan auto */
  CHECK(pr_send_ac(1, gree, 0, &st, 0, err, sizeof err) == 0 &&
        stub_matches(gold + 0, golden_load(golddir, k_cases[2].golden, gold, 1024)),
        "gree send == golden");
  CHECK(pr_send_ac(1, midea, 0, &st, 0, err, sizeof err) == 0 &&
        stub_matches(gold, golden_load(golddir, k_cases[3].golden, gold, 1024)), "midea send");
  CHECK(pr_send_ac(1, haier, 0, &st, 0, err, sizeof err) == 0 &&
        stub_matches(gold, golden_load(golddir, k_cases[4].golden, gold, 1024)), "haier send");

  /* STB key 0 */
  CHECK(pr_send_irx_key(3, 0, 0, 0, err, sizeof err) == 0 &&
        stub_matches(gold, golden_load(golddir, k_cases[5].golden, gold, 1024)), "stb send");

  /* identify the two irext TV models by their key-0 output, then check both keys 0 and 7 */
  int g0 = golden_load(golddir, k_cases[0].golden, gold, 1024);
  uint32_t gold50560[1024], goldsaa[1024];
  int n50560 = golden_load(golddir, k_cases[0].golden, gold50560, 1024);
  int nsaa = golden_load(golddir, k_cases[6].golden, goldsaa, 1024);
  (void)g0;
  int seen50560 = 0, seensaa = 0, m50560_b = -1, m50560_m = -1;
  for (int b = 0; b < pr_brand_count(2); b++)
    for (int m = 0; m < pr_model_count(2, b); m++) {
      if (pr_model_kind(2, b, m) != 1) continue;
      CHECK(pr_send_irx_key(2, b, m, 0, err, sizeof err) == 0, "tv key0 send");
      if (stub_matches(gold50560, n50560)) { seen50560++; m50560_b = b; m50560_m = m; }
      if (stub_matches(goldsaa, nsaa)) seensaa++;
    }
  CHECK(seen50560 == 1 && seensaa == 1, "TV models matched both goldens");
  if (m50560_b >= 0) {
    uint32_t gold7[1024];
    int n7 = golden_load(golddir, k_cases[1].golden, gold7, 1024);
    CHECK(pr_send_irx_key(2, m50560_b, m50560_m, 7, err, sizeof err) == 0 &&
          stub_matches(gold7, n7), "m50560 key7 == golden");
  } else {
    CHECK(0, "m50560 identified");
  }
  CHECK(strlen(pr_tx_last_summary()) > 0 && strstr(pr_tx_last_summary(), " us at ") != NULL,
        "tx summary");

  /* --- 6. analytic vectors through the engine encoder (SPEC §3) --- */
  int n = pr_encode_proto(1, 0x04u, 0x0Eu, 0u, 0u, buf, 1024);
  uint32_t refnec[67];
  int rn = ir_nec_frame(0x04u, 0x0Eu, refnec);
  CHECK(n == rn && rn == 67 && !memcmp(buf, refnec, 67 * sizeof(uint32_t)), "engine NEC == ir_nec_frame");
  /* 0x04 LSB-first bits 0,0,1 → the 67-entry wire runs: 9000 4500 560 560 560 560 560 1690
     (the task's "9000 4500 560 560 560 1690" counted a bit's pulse+space as one entry) */
  CHECK(buf[0] == 9000 && buf[1] == 4500 && buf[2] == 560 && buf[3] == 560 &&
        buf[4] == 560 && buf[5] == 560 && buf[6] == 560 && buf[7] == 1690,
        "NEC leading runs (0x04 LSB first)");
  unsigned a, c;
  CHECK(dec_nec(buf, n, &a, &c) == 0 && a == 0x04 && c == 0x0E, "NEC round-trip");

  n = pr_encode_proto(3, 0x07u, 0x02u, 0u, 0u, buf, 1024);
  uint32_t refs[67];
  int rs = ref_samsung32(0x07u, 0x02u, refs);
  CHECK(n == rs && rs == 67 && !memcmp(buf, refs, 67 * sizeof(uint32_t)), "Samsung32 full array");
  CHECK(buf[0] == 4500 && buf[1] == 4500 && buf[66] == 550, "Samsung32 preamble/final");
  CHECK(dec_samsung32(buf, n, &a, &c) == 0 && a == 0x07 && c == 0x02, "Samsung32 round-trip");

  n = pr_encode_proto(4, 0x01u, 0x0Eu, 12u, 0u, buf, 1024);
  CHECK(n == (int)(sizeof(sirc_exp) / sizeof(sirc_exp[0])) &&
        !memcmp(buf, sirc_exp, sizeof(sirc_exp)), "SIRC hand-computed array");
  CHECK(dec_sirc(buf, n, 12u, &c, &a) == 0 && c == 0x0E && a == 0x01, "SIRC round-trip");

  n = pr_encode_proto(6, 0x00u, 0x0Bu, 0u, 0u, buf, 1024);
  uint32_t refr[27];
  int rr = ir_rc5_frame(0x00u, 0x0Bu, refr);
  CHECK(n == rr && !memcmp(buf, refr, (size_t)rr * sizeof(uint32_t)), "engine RC5 == ir_rc5_frame");
  CHECK(dec_rc5(buf, n, &a, &c) == 0 && a == 0x00 && c == 0x0B, "RC5 round-trip");

  n = pr_encode_proto(7, 0x00u, 0x00u, 0u, 0u, buf, 1024);
  CHECK(n == (int)(sizeof(rc6_exp) / sizeof(rc6_exp[0])) &&
        !memcmp(buf, rc6_exp, sizeof(rc6_exp)), "RC6 hand-computed array");
  CHECK(buf[0] == 2666 && buf[1] == 1333, "RC6 preamble runs");
  CHECK(dec_rc6(buf, n, &a, &c) == 0 && a == 0x00 && c == 0x00, "RC6 round-trip");

  /* every analytic output must satisfy the TxIn shape rules */
  CHECK(pr_shape_ok(buf, (uint32_t)n) == 1, "shape RC6");

  /* --- 7. round-trip of every fixture flipper record through the engine --- */
  static const char *flipper_fx[] = {
    "Mitsubishi_MSH-30RV.ir", "Philips_32PFL4208T.ir", "Samsung_BN59-01247A.ir",
    "Samsung_Royal_Caribbean.ir", "Sencor_25801.ir", "Vizio_VX32L.ir",
  };
  for (unsigned f = 0; f < sizeof(flipper_fx) / sizeof(flipper_fx[0]); f++) {
    char path[512];
    snprintf(path, sizeof(path), "%s/flipper/%s", fxdir, flipper_fx[f]);
    IrCmd cmds[64];
    int ncmd = parse_ir_file(path, cmds, 64);
    CHECK(ncmd > 0, "ir parse");
    char brand[64], model[128];
    stem_parts(flipper_fx[f], brand, sizeof(brand), model, sizeof(model));
    int cat = !strcmp(flipper_fx[f], "Mitsubishi_MSH-30RV.ir") ? 1 : 2;
    int b = find_brand(cat, brand);
    int m = b >= 0 ? find_model(cat, b, model) : -1;
    CHECK(b >= 0 && m >= 0, "find flipper record");
    CHECK(pr_cmd_count(cat, b, m) == ncmd, "cmd count matches .ir");
    for (int ci = 0; ci < ncmd; ci++) {
      CHECK(!strcmp(pr_cmd_name(cat, b, m, ci), cmds[ci].name), "cmd name");
      int e = pr_encode_cmd(cat, b, m, ci, buf, 1024);
      CHECK(e > 0, "encode cmd");
      CHECK(pr_shape_ok(buf, (uint32_t)e) == 1, "shape encoded");
      if (cmds[ci].type == 1) {
        CHECK(e == cmds[ci].raw_n && !memcmp(buf, cmds[ci].raw, (size_t)e * sizeof(uint32_t)),
              "raw passthrough verbatim");
      } else if (cmds[ci].proto == 6 || cmds[ci].proto == 7) {
        unsigned da = 0, dc = 0;
        int ok = (cmds[ci].proto == 6 ? dec_rc5(buf, e, &da, &dc) : dec_rc6(buf, e, &da, &dc)) == 0;
        CHECK(ok && da == cmds[ci].a && dc == cmds[ci].c, "RC5/RC6 round-trip record");
      } else {
        unsigned da = 0, dc = 0;
        int ok = -1;
        if (cmds[ci].proto == 1) ok = dec_nec(buf, e, &da, &dc);
        else if (cmds[ci].proto == 2) ok = dec_necext(buf, e, &da, &dc);
        else if (cmds[ci].proto == 3) ok = dec_samsung32(buf, e, &da, &dc);
        else if (cmds[ci].proto == 4 || cmds[ci].proto == 5)
          ok = dec_sirc(buf, e, cmds[ci].bits, &dc, &da);
        CHECK(ok == 0 && da == cmds[ci].a && dc == cmds[ci].c, "parsed round-trip record");
      }
    }
  }

  /* Vizio Sleep is NEC(0x04,0x0E) — cross-check the engine record against IrEncoders.h */
  int vb = find_brand(2, "Vizio");
  int vm = find_model(2, vb, "Vizio_VX32L");
  n = pr_encode_cmd(2, vb, vm, 1, buf, 1024);   /* the second command (Power is raw) = Sleep */
  rn = ir_nec_frame(0x04u, 0x0Eu, refnec);
  CHECK(n == rn && !memcmp(buf, refnec, (size_t)rn * sizeof(uint32_t)), "Vizio Sleep == ir_nec_frame");

  /* --- 8. host TX stub: pr_send_raw good list recorded; bad lists rejected --- */
  const unsigned good[] = { 8400u, 4200u, 560u };
  CHECK(pr_send_raw(good, 3, 38000u, 40u) == 0 && pr_host_tx_last_count == 3 &&
        pr_host_tx_last_carrier == 38000u && pr_host_tx_last_duty == 40u, "send_raw good recorded");
  CHECK(pr_send_raw(good, 0, 0u, 0u) < 0, "send_raw count 0 rejected");
  const unsigned even[] = { 1000u, 1000u };
  CHECK(pr_send_raw(even, 2, 0u, 0u) < 0, "send_raw even count rejected");
  const unsigned zero[] = { 1000u, 500u, 0u };
  CHECK(pr_send_raw(zero, 3, 0u, 0u) < 0, "send_raw zero duration rejected");
  const unsigned big[] = { 1000u, 500u, 600000u };
  CHECK(pr_send_raw(big, 3, 0u, 0u) < 0, "send_raw >500000 rejected");

  /* raw flipper command send carries its .ir frequency and duty (33 %) */
  CHECK(pr_send_cmd(2, vb, vm, 0, err, sizeof err) == 0 && pr_host_tx_last_carrier == 38000u &&
        pr_host_tx_last_duty == 33u, "raw send freq/duty from .ir");

  pr_close();
  return g_fail == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
  const char *fxdir = NULL, *golddir = NULL;
  int goldgen = 0;
  int i = 1;
  if (i < argc && !strcmp(argv[i], "--goldgen")) { goldgen = 1; i++; }
  if (i < argc) fxdir = argv[i++];
  if (i < argc) golddir = argv[i++];
  if (!fxdir || !golddir) {
    fprintf(stderr, "usage: engine_host [--goldgen] <fixtures-dir> <golden-dir>\n");
    return 2;
  }
  int rc = goldgen ? run_goldgen(fxdir, golddir) : run_tests(fxdir, golddir);
  printf("engine-host: %d/%d passed\n", g_pass, g_pass + g_fail);
  return rc;
}
