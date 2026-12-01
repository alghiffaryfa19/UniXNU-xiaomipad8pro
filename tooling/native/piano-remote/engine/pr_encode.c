/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Flipper protocol encoders (tooling/ir/SPEC.md §3) — Flipper-firmware wire semantics,
 * clean-room from public protocol docs + the Flipper firmware sources (facts, no code).
 * Output: durations list in microseconds, pulse first, alternating, odd count (trailing
 * space dropped — the driver's zero-padded idle tail covers it; a final mark is appended
 * where the protocol's frames conventionally end: the NEC family already ends on its own
 * 560/550 mark, SIRC ends on the last bit's space so we append a 600 mark, RC5/RC6 end on
 * a mark cell half).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "pr_internal.h"

#define PR_MAX_ENTRIES 1024u

/* ---- generic pieces ---- */

/* LSB-first bit stream: mark fixed, space 560-style two-width (NEC family / Samsung32). */
static void emit_bits_lsb(uint32_t *us, unsigned *k, uint32_t word, unsigned nbits,
                          uint32_t mark, uint32_t sp0, uint32_t sp1)
{
  for (unsigned b = 0; b < nbits; b++) {
    us[(*k)++] = mark;
    us[(*k)++] = ((word >> b) & 1u) ? sp1 : sp0;
  }
}

/* Run-length encode a manchester slot stream: drop the leading space (the wire must start
   with a pulse) and drop the trailing space (idle line, the transfer tail covers it).
   Returns the entry count or -E2BIG when the output would not fit in cap. */
typedef struct { int st; uint32_t us; } Slot; /* st: 1 pulse, 0 space */

static int emit_runs(uint32_t *us, int cap, const Slot *slots, int n)
{
  int i = 0, k = 0;
  while (i < n && slots[i].st == 0) i++;               /* leading space: not emitted */
  while (i < n) {
    const int s = slots[i].st;
    uint32_t acc = 0;
    while (i < n && slots[i].st == s) { acc += slots[i].us; i++; }
    if (i == n && s == 0) break;                       /* trailing space: not emitted */
    if (k >= cap) return -E2BIG;
    us[k++] = acc;
  }
  return k;
}

static void manchester_cell(Slot *out, unsigned bit, uint32_t half)
{
  /* Flipper semantics: logical 1 is space-then-mark, logical 0 is mark-then-space */
  out[0].st = bit ? 0 : 1; out[0].us = half;
  out[1].st = bit ? 1 : 0; out[1].us = half;
}

/* ---- encoders ---- */

static int enc_nec(unsigned addr, unsigned cmd, uint32_t *us, int cap)
{
  if (addr > 0xffu || cmd > 0xffu) return -EINVAL;
  if (cap < 67) return -E2BIG;                             /* NEC is always 67 entries */
  unsigned k = 0;
  us[k++] = 9000u;
  us[k++] = 4500u;
  const uint32_t word = addr | ((~addr & 0xffu) << 8) | (cmd << 16) | ((~cmd & 0xffu) << 24);
  emit_bits_lsb(us, &k, word, 32u, 560u, 560u, 1690u);
  us[k++] = 560u;
  return (int)k;
}

static int enc_necext(unsigned a, unsigned c, uint32_t *us, int cap)
{
  if (a > 0xffffu || c > 0xffffu) return -EINVAL;
  if (cap < 67) return -E2BIG;                             /* NECext is always 67 entries */
  unsigned k = 0;
  us[k++] = 9000u;
  us[k++] = 4500u;
  /* 16-bit address LE (bytes addr_lo, addr_hi, no inversion), then the stored command
     bytes (cmd, ~cmd — taken verbatim from the .ir, which is 16-bit LE low byte first) */
  const uint32_t word = (a & 0xffu) | ((a >> 8) << 8) | ((c & 0xffu) << 16) | ((c >> 8) << 24);
  emit_bits_lsb(us, &k, word, 32u, 560u, 560u, 1690u);
  us[k++] = 560u;
  return (int)k;
}

static int enc_samsung32(unsigned addr, unsigned c, uint32_t *us, int cap)
{
  if (addr > 0xffu) return -EINVAL;
  if (cap < 67) return -E2BIG;                             /* Samsung32 is always 67 entries */
  unsigned k = 0;
  us[k++] = 4500u;
  us[k++] = 4500u;
  /* address TWICE (not inverted); command byte then its complement (~cmd) */
  const uint32_t word = addr | (addr << 8) | ((c & 0xffu) << 16) | ((~c & 0xffu) << 24);
  emit_bits_lsb(us, &k, word, 32u, 550u, 550u, 1650u);
  us[k++] = 550u;
  return (int)k;
}

static int enc_sirc(unsigned cmd, unsigned addr, unsigned bits, uint32_t *us, int cap)
{
  if (bits != 12u && bits != 15u && bits != 20u) return -EINVAL;
  if (cmd > 0x7fu) return -EINVAL;
  if (bits == 12u && addr > 0x1fu) return -EINVAL;
  if (bits == 15u && addr > 0xffu) return -EINVAL;
  if (bits == 20u && addr > 0x1fffu) return -EINVAL;
  if (2 + 2 * (int)bits + 1 > cap) return -E2BIG;
  unsigned k = 0;
  us[k++] = 2400u;
  us[k++] = 600u;
  const uint32_t word = cmd | (addr << 7);   /* LSB-first VALUE order: cmd bits then addr */
  for (unsigned b = 0; b < bits; b++) {
    us[k++] = ((word >> b) & 1u) ? 1200u : 600u;   /* standard SIRC mark widths 600|1200 */
    us[k++] = 600u;
  }
  us[k++] = 600u;                                  /* visible carrier stop, odd-count rule */
  return (int)k;
}

static int enc_rc5(unsigned addr, unsigned cmd, unsigned toggle, uint32_t *us, int cap)
{
  if (addr > 0x1fu || cmd > 0x3fu || toggle > 1u) return -EINVAL;
  Slot slots[28];
  int n = 0;
  const unsigned bits[14] = {
    1u, 1u, toggle,
    (addr >> 4) & 1u, (addr >> 3) & 1u, (addr >> 2) & 1u, (addr >> 1) & 1u, addr & 1u,
    (cmd >> 5) & 1u, (cmd >> 4) & 1u, (cmd >> 3) & 1u, (cmd >> 2) & 1u, (cmd >> 1) & 1u, cmd & 1u,
  };
  for (unsigned b = 0; b < 14u; b++) {
    manchester_cell(&slots[n], bits[b], 889u);
    n += 2;
  }
  return emit_runs(us, cap, slots, n);
}

static int enc_rc6(unsigned addr, unsigned cmd, unsigned toggle, uint32_t *us, int cap)
{
  if (addr > 0xffu || cmd > 0xffu || toggle > 1u) return -EINVAL;
  Slot slots[52];
  int n = 0;
  slots[n].st = 1; slots[n].us = 2666u; n++;   /* mode-0 header mark */
  slots[n].st = 0; slots[n].us = 889u;  n++;   /* header space (merges with the start bit's space) */
  manchester_cell(&slots[n], 1u, 444u); n += 2;             /* start bit */
  for (int b = 0; b < 3; b++) {                              /* mode bits 000 */
    manchester_cell(&slots[n], 0u, 444u); n += 2;
  }
  manchester_cell(&slots[n], toggle, 888u); n += 2;         /* toggle: double-width halves */
  for (int b = 0; b < 8; b++) {                             /* address 8 bits MSB first */
    manchester_cell(&slots[n], (addr >> (7 - b)) & 1u, 444u); n += 2;
  }
  for (int b = 0; b < 8; b++) {                             /* command 8 bits MSB first */
    manchester_cell(&slots[n], (cmd >> (7 - b)) & 1u, 444u); n += 2;
  }
  return emit_runs(us, cap, slots, n);
}

/* ---- flipper record → durations ---- */

int pr_encode_proto(unsigned proto, unsigned a, unsigned c, unsigned bits, unsigned toggle,
                    uint32_t *us, int cap)
{
  switch (proto) {
    case 1: return enc_nec(a, c, us, cap);
    case 2: return enc_necext(a, c, us, cap);
    case 3: return enc_samsung32(a, c, us, cap);
    case 4: return enc_sirc(c, a, bits ? bits : 12u, us, cap);
    case 5: return enc_sirc(c, a, bits ? bits : 15u, us, cap);
    case 6: return enc_rc5(a, c, toggle, us, cap);
    case 7: return enc_rc6(a, c, toggle, us, cap);
    default: return -ENOTSUP;
  }
}

static int encode_parsed(const PrCmd *cmd, uint32_t *us, int cap)
{
  switch (cmd->proto) {
    case 1: return enc_nec(cmd->a, cmd->c, us, cap);
    case 2: return enc_necext(cmd->a, cmd->c, us, cap);
    case 3: return enc_samsung32(cmd->a, cmd->c, us, cap);
    case 4: return enc_sirc(cmd->c, cmd->a, cmd->bits ? cmd->bits : 12u, us, cap);
    case 5: return enc_sirc(cmd->c, cmd->a, cmd->bits ? cmd->bits : 15u, us, cap);
    case 6: return enc_rc5(cmd->a, cmd->c, 0u, us, cap);
    case 7: return enc_rc6(cmd->a, cmd->c, 0u, us, cap);
    default: return -ENOTSUP;                               /* unknown protocol: app shows 未知协议 */
  }
}

int pr_encode_cmd(int cat, int b, int m, int c, unsigned *us, int cap)
{
  PrCmd cmd;
  int r = pr_cmd_at(cat, b, m, c, &cmd);
  if (r != 0) return r;
  uint32_t tmp[PR_MAX_ENTRIES];
  if (cmd.type == 1u) {
    if ((int)cmd.raw_count > cap) return -E2BIG;
    for (uint32_t i = 0; i < cmd.raw_count; i++) tmp[i] = PR_RAW_US(&cmd, i);
    r = (int)cmd.raw_count;
  } else if (cmd.type == 0u) {
    r = encode_parsed(&cmd, tmp, (int)PR_MAX_ENTRIES);
    if (r < 0) return r;
    if (r > cap) return -E2BIG;
  } else {
    return -EINVAL;
  }
  for (int i = 0; i < r; i++) us[i] = tmp[i];
  return r;
}

/* ---- send entry points (they use the tx function installed by pr_tx_open) ---- */

int pr_tx_send(const uint32_t *us, uint32_t count, uint32_t carrier, uint32_t duty,
               char *err, size_t cap)
{
  if (!pr_tx_fn_ptr) {
    if (err && cap) snprintf(err, cap, "PianoIR 驱动未就绪（需以 piano-ir=1 启动后重试）");
    return -ENODEV;
  }
  if (!pr_shape_ok(us, count)) {
    if (err && cap) snprintf(err, cap, "时长列表不合法（奇数、1..1024、1..500000 us、脉冲开头）");
    return -EINVAL;
  }
  int r = pr_tx_fn_ptr(us, count, carrier, duty);
  if (r != 0 && err && cap) snprintf(err, cap, "%s", pr_tx_errstr(r));
  return r;
}

int pr_send_raw(const unsigned *us, int count, unsigned carrier, unsigned duty)
{
  if (!us) return -EINVAL;
  uint32_t tmp[PR_MAX_ENTRIES];
  if (count < 1 || count > (int)PR_MAX_ENTRIES) return -EINVAL;
  for (int i = 0; i < count; i++) tmp[i] = (uint32_t)us[i];
  if (!pr_tx_fn_ptr) return -ENODEV;
  if (!pr_shape_ok(tmp, (uint32_t)count)) return -EINVAL;
  return pr_tx_fn_ptr(tmp, (uint32_t)count, carrier, duty);
}

int pr_send_cmd(int cat, int b, int m, int c, char *err, size_t cap)
{
  PrCmd cmd;
  int r = pr_cmd_at(cat, b, m, c, &cmd);
  if (r != 0) {
    if (err && cap) snprintf(err, cap, "找不到该按键");
    return r;
  }
  uint32_t us[PR_MAX_ENTRIES];
  if (cmd.type == 0u) {
    r = encode_parsed(&cmd, us, (int)PR_MAX_ENTRIES);
    if (r == -ENOTSUP) {
      if (err && cap) snprintf(err, cap, "未知协议");
      return r;
    }
    if (r < 0) {
      if (err && cap) snprintf(err, cap, "参数超出协议范围");
      return r;
    }
    return pr_tx_send(us, (uint32_t)r, 0u, 0u, err, cap);      /* parsed: driver defaults 38 kHz / 40 % */
  }
  if (cmd.type == 1u) {
    if (cmd.raw_count > PR_MAX_ENTRIES) {
      if (err && cap) snprintf(err, cap, "raw 列表过长");
      return -EINVAL;
    }
    for (uint32_t i = 0; i < cmd.raw_count; i++) us[i] = PR_RAW_US(&cmd, i);
    return pr_tx_send(us, cmd.raw_count, cmd.freq, cmd.duty, err, cap);
  }
  if (err && cap) snprintf(err, cap, "记录类型不合法");
  return -EINVAL;
}

/* Shared shape check (also used by pr_irx.c): PianoIrTxIn rules. */
int pr_shape_ok(const uint32_t *us, uint32_t count)
{
  if (!us || count < 1u || count > PR_MAX_ENTRIES) return 0;
  if ((count & 1u) == 0u) return 0;                        /* odd: pulse first AND last */
  for (uint32_t i = 0; i < count; i++)
    if (us[i] < 1u || us[i] > 500000u) return 0;
  return 1;                                                 /* the list is pulse-first by construction */
}
