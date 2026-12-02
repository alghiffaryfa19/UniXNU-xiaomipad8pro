// SPDX-License-Identifier: GPL-2.0-or-later
// SaeP256.h: a self-contained, constant-time NIST P-256 (SECP256R1, the group 19 curve) for the SAE (WPA3-Personal,
// IEEE 802.11-2020 section 12.4) exchange of piano-wifi-supplicant. No external dependency: every operation needed by
// the dragonfly commit/confirm exchange is here -- field arithmetic modulo p, scalar arithmetic modulo the group order r,
// Jacobian point operations and a fixed-ladder scalar multiplication. Everything the scalar or the password touches is
// branch-free: comparisons accumulate over all limbs, selections go through mask selects, the scalar multiplication runs
// a fixed 256-iteration ladder over both coordinates regardless of the scalar's bits.
//
// Representation: a field element is 8 little-endian 32-bit limbs held in Montgomery form (a*R mod p, R = 2^256), the
// usual representation for the CIOS Montgomery multiplication below. A scalar is 8 little-endian 32-bit limbs, plain.
// Wire bytes are always big-endian. The Montgomery constants below were computed from the curve parameters with a
// one-off bignum; each carries its derivation in the comment.
//
//   p   = 2^256 - 2^224 + 2^192 + 2^96 - 1
//   r   = the group order
//   b   = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b  (a = -3)
//   R2  = 2^512 mod p
//   ONE = R mod p (the Montgomery form of 1)
#ifndef SAE_P256_H
#define SAE_P256_H

#include <stdint.h>
#include <string.h>

typedef uint32_t fe[8];          // a field element, Montgomery form
typedef uint32_t sc256[8];       // a scalar modulo r (or an unvalidated 256-bit value)
typedef struct sae_pt { fe x, y, z; } sae_pt;   // a Jacobian point; z all zero is the point at infinity

static const uint32_t sae_p[8] = { 0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u,
                                   0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu };
static const uint32_t sae_r[8] = { 0xfc632551u, 0xf3b9cac2u, 0xa7179e84u, 0xbce6faadu,
                                   0xffffffffu, 0xffffffffu, 0x00000000u, 0xffffffffu };
static const fe sae_r2 = { 0x00000003u, 0x00000000u, 0xffffffffu, 0xfffffffbu,
                           0xfffffffeu, 0xffffffffu, 0xfffffffdu, 0x00000004u };
static const fe sae_one = { 0x00000001u, 0x00000000u, 0x00000000u, 0xffffffffu,
                            0xffffffffu, 0xffffffffu, 0xfffffffeu, 0x00000000u };
static const fe sae_b_mont = { 0x29c4bddfu, 0xd89cdf62u, 0x78843090u, 0xacf005cdu,
                               0xf7212ed6u, 0xe5a220abu, 0x04874834u, 0xdc30061du };
#define SAE_N0_PRIME 1u          // -p^-1 mod 2^32 (a well-known property of this p)

// The fixed exponents, big-endian: p-2 (inversion), (p+1)/4 (a square root; p = 3 mod 4), (p-1)/2 (the Legendre test).
static const uint8_t sae_exp_pm2[32] = {
  0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfd };
static const uint8_t sae_exp_sqrt[32] = {
  0x3f, 0xff, 0xff, 0xff, 0xc0, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t sae_exp_half[32] = {
  0x7f, 0xff, 0xff, 0xff, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

// ------------------------------------------------------------------ constant-time primitives
static inline uint32_t sae_mask(uint32_t bit) { return 0u - (bit & 1u); }   // bit -> 0 / 0xffffffff
static inline uint32_t sae_sel(uint32_t bit, uint32_t a, uint32_t b)        // bit ? a : b, no branch
{
  uint32_t m = sae_mask(bit);
  return (a & m) | (b & ~m);
}
static inline void sae_sel_fe(fe d, uint32_t bit, const fe a, const fe b)
{
  for (int i = 0; i < 8; i++) d[i] = sae_sel(bit, a[i], b[i]);
}
static inline uint32_t sae_eq(const uint32_t *a, const uint32_t *b, int n)   // 1 when equal (all limbs)
{
  uint32_t d = 0;
  for (int i = 0; i < n; i++) d |= a[i] ^ b[i];
  return (uint32_t)(((int64_t)d - 1) >> 63) & 1u;   // 1 iff d == 0
}

// ------------------------------------------------------------------ plain 256-bit helpers (scalars, counters)
static uint32_t sae_add8(uint32_t *r, const uint32_t *a, const uint32_t *b)   // returns the carry
{
  uint64_t c = 0;
  for (int i = 0; i < 8; i++) { uint64_t v = (uint64_t)a[i] + b[i] + c; r[i] = (uint32_t)v; c = v >> 32; }
  return (uint32_t)c;
}
static uint32_t sae_sub8(uint32_t *r, const uint32_t *a, const uint32_t *b)   // returns the borrow
{
  uint64_t c = 0;
  for (int i = 0; i < 8; i++) { uint64_t v = (uint64_t)a[i] - b[i] - c; r[i] = (uint32_t)v; c = (v >> 63) & 1u; }
  return (uint32_t)c;
}
// a < b (constant time: the loop always runs)
static inline int sae_lt8(const uint32_t *a, const uint32_t *b) { uint32_t d[8]; return (int)sae_sub8(d, a, b); }
static inline int sae_is_zero8(const uint32_t *a) { uint32_t d = 0; for (int i = 0; i < 8; i++) d |= a[i]; return d == 0; }

// (a + b) mod r for values already below r: one conditional subtract (the sum is below 2r).
static void sae_sc_add(uint32_t *o, const uint32_t *a, const uint32_t *b)
{
  uint32_t s[8];
  uint32_t carry = sae_add8(s, a, b);
  uint32_t over = (uint32_t)sae_lt8(s, sae_r);      // 1 when s >= r
  uint32_t d[8];
  sae_sub8(d, s, sae_r);
  int take = (int)(carry | (over ^ 1u));
  for (int i = 0; i < 8; i++) o[i] = sae_sel((uint32_t)take, d[i], s[i]);
}

// ------------------------------------------------------------------ Montgomery field arithmetic
// CIOS (the coherent integrated operations form): r = a*b*R^-1 mod p, branch-free; the result is below 2p,
// so one conditional subtract normalizes it.
static void fe_mul(fe r, const fe a, const fe b)
{
  uint32_t t[10] = { 0 };
  for (int i = 0; i < 8; i++) {
    uint64_t c = 0;
    for (int j = 0; j < 8; j++) { uint64_t v = (uint64_t)t[j] + (uint64_t)a[j] * b[i] + c; t[j] = (uint32_t)v; c = v >> 32; }
    uint64_t v = (uint64_t)t[8] + c; t[8] = (uint32_t)v; t[9] = (uint32_t)(v >> 32);
    uint32_t m = (uint32_t)((uint64_t)t[0] * SAE_N0_PRIME);
    uint64_t w = (uint64_t)t[0] + (uint64_t)m * sae_p[0]; c = w >> 32;
    for (int j = 1; j < 8; j++) {
      uint64_t v2 = (uint64_t)t[j] + (uint64_t)m * sae_p[j] + c;
      t[j - 1] = (uint32_t)v2; c = v2 >> 32;
    }
    uint64_t v3 = (uint64_t)t[8] + c;
    t[7] = (uint32_t)v3;
    t[8] = t[9] + (uint32_t)(v3 >> 32);
  }
  uint32_t over = (uint32_t)sae_lt8(t, sae_p) ^ 1u;         // 1 when t >= p
  uint32_t d[8];
  sae_sub8(d, t, sae_p);
  uint32_t take = (uint32_t)(over | (t[8] != 0u));
  for (int i = 0; i < 8; i++) r[i] = sae_sel(take, d[i], t[i]);
}

static inline void fe_sqr(fe r, const fe a) { fe_mul(r, a, a); }
static inline void fe_add(fe r, const fe a, const fe b)     // both below p: one conditional subtract
{
  uint32_t s[8], d[8];
  uint32_t carry = sae_add8(s, a, b);
  uint32_t lt = (uint32_t)sae_lt8(s, sae_p);
  uint32_t take = carry | (lt ^ 1u);                  // wrapped past 2^256, or landed at or above p
  sae_sub8(d, s, sae_p);
  for (int i = 0; i < 8; i++) r[i] = sae_sel(take, d[i], s[i]);
}
static inline void fe_sub(fe r, const fe a, const fe b)     // both below p: one conditional add
{
  uint32_t d[8], s[8];
  uint32_t borrow = sae_sub8(d, a, b);
  sae_add8(s, d, sae_p);
  for (int i = 0; i < 8; i++) r[i] = sae_sel(borrow, s[i], d[i]);
}
static inline void fe_neg(fe r, const fe a)
{
  uint32_t zero[8] = { 0 };
  fe_sub(r, zero, a);
}
static inline void fe_cmov(fe r, const fe a, uint32_t bit) { sae_sel_fe(r, bit, a, r); }
static inline uint32_t fe_is_zero(const fe a)
{
  const uint32_t zero[8] = { 0 };
  return sae_eq(a, zero, 8);
}
static inline uint32_t fe_eq(const fe a, const fe b) { return sae_eq(a, b, 8); }
static inline uint32_t fe_parity(const fe a) { return a[0] & 1u; }

// r = a^e mod p for a fixed big-endian exponent e (256 bits): always 256 double-and-multiply rounds.
static void fe_pow(fe r, const fe a, const uint8_t e[32])
{
  fe result, base, tmp;
  memcpy(result, sae_one, sizeof result);
  memcpy(base, a, sizeof base);
  for (int i = 255; i >= 0; i--) {
    fe_sqr(result, result);
    uint32_t bit = (e[31 - (i >> 3)] >> (i & 7)) & 1u;   // e is big-endian: byte 31 carries the value's low bits
    fe_mul(tmp, result, base);
    sae_sel_fe(result, bit, tmp, result);
  }
  memcpy(r, result, sizeof(fe));
}
static inline void fe_inv(fe r, const fe a) { fe_pow(r, a, sae_exp_pm2); }

// ------------------------------------------------------------------ wire encoding
// 32 big-endian wire bytes <-> a Montgomery field element.
static void fe_from_bytes(fe r, const uint8_t in[32])
{
  uint32_t v[8];
  for (int i = 0; i < 8; i++) {
    const uint8_t *s = in + 28 - 4 * i;               // limb 7 is the first wire word
    v[i] = (uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8 | (uint32_t)s[3];
  }
  fe_mul(r, v, sae_r2);                               // to Montgomery form
}
static void fe_to_bytes(uint8_t out[32], const fe a)
{
  static const uint32_t one_raw[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };
  fe t;
  fe_mul(t, a, one_raw);                            // out of Montgomery form
  for (int i = 0; i < 8; i++) {
    uint8_t *d = out + 28 - 4 * i;
    d[0] = (uint8_t)(t[i] >> 24); d[1] = (uint8_t)(t[i] >> 16); d[2] = (uint8_t)(t[i] >> 8); d[3] = (uint8_t)t[i];
  }
}
static inline void fe_raw_from_bytes(uint32_t v[8], const uint8_t in[32])   // plain (no Montgomery) form
{
  for (int i = 0; i < 8; i++) {
    const uint8_t *s = in + 28 - 4 * i;
    v[i] = (uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8 | (uint32_t)s[3];
  }
}
static inline void fe_raw_to_bytes(uint8_t out[32], const uint32_t v[8])
{
  for (int i = 0; i < 8; i++) {
    uint8_t *d = out + 28 - 4 * i;
    d[0] = (uint8_t)(v[i] >> 24); d[1] = (uint8_t)(v[i] >> 16); d[2] = (uint8_t)(v[i] >> 8); d[3] = (uint8_t)v[i];
  }
}

// ------------------------------------------------------------------ points (Jacobian, a = -3)
static void pt_inf(sae_pt *p) { memset(p->x, 0, sizeof p->x); memset(p->y, 0, sizeof p->y); memset(p->z, 0, sizeof p->z); }
static inline uint32_t pt_is_inf(const sae_pt *p) { return fe_is_zero(p->z); }

static void pt_cswap(sae_pt *a, sae_pt *b, uint32_t bit)
{
  for (int i = 0; i < 8; i++) {
    uint32_t t;
    t = sae_sel(bit, b->x[i], a->x[i]); b->x[i] = sae_sel(bit, a->x[i], b->x[i]); a->x[i] = t;
    t = sae_sel(bit, b->y[i], a->y[i]); b->y[i] = sae_sel(bit, a->y[i], b->y[i]); a->y[i] = t;
    t = sae_sel(bit, b->z[i], a->z[i]); b->z[i] = sae_sel(bit, a->z[i], b->z[i]); a->z[i] = t;
  }
}
static void pt_copy(sae_pt *d, const sae_pt *s) { memcpy(d, s, sizeof *d); }

// r = 2*p (dbl-2001-b, a = -3); infinity gives infinity (z squared and doubled stays zero).
static void pt_dbl(sae_pt *r, const sae_pt *p)
{
  fe delta, gamma, beta, alpha, t, u;
  fe_sqr(delta, p->z);                    // delta = Z1^2
  fe_sqr(gamma, p->y);                    // gamma = Y1^2
  fe_mul(beta, p->x, gamma);              // beta = X1*gamma
  fe_sub(t, p->x, delta);                 // t = X1 - delta
  fe_add(u, p->x, delta);                 // u = X1 + delta
  fe_mul(alpha, t, u);                    // alpha = (X1-delta)*(X1+delta)
  fe_add(t, alpha, alpha);
  fe_add(alpha, t, alpha);                // alpha = 3*(...)
  fe_sqr(u, alpha);                       // u = alpha^2
  fe_add(t, beta, beta);
  fe_add(t, t, t);
  fe_add(t, t, t);                        // t = 8*beta
  fe_sub(r->x, u, t);                     // X3 = alpha^2 - 8*beta
  fe_add(t, p->y, p->z);
  fe_sqr(t, t);
  fe_sub(t, t, gamma);
  fe_sub(r->z, t, delta);                 // Z3 = (Y1+Z1)^2 - gamma - delta
  fe_add(t, beta, beta);
  fe_add(t, t, t);                        // t = 4*beta
  fe_sub(u, t, r->x);                     // u = 4*beta - X3
  fe_mul(r->y, alpha, u);                 // alpha*(4*beta - X3)
  fe_sqr(u, gamma);
  fe_add(t, u, u);
  fe_add(t, t, t);
  fe_add(t, t, t);                        // t = 8*gamma^2
  fe_sub(r->y, r->y, t);                  // Y3 = alpha*(4*beta - X3) - 8*gamma^2
}

// r = p + q (add-2007-bl, a = -3). Degenerate inputs are handled by mask selects: when one side is the point at
// infinity the other side is the sum; when H = 0 both x coordinates meet, and the y coordinates decide which
// degeneracy it is -- S1 == S2 means p == q and the sum is the doubling 2*p (a peer commit of scalar r-2 and element
// -2*PWE lands here: scalar*PWE and the commit element are the same point), S1 != S2 means p == -q and the sum is
// the point at infinity (the case the ladder can also produce besides honest use).
static void pt_add(sae_pt *r, const sae_pt *p, const sae_pt *q)
{
  fe z1z1, z2z2, u1, u2, s1, s2, h, i, j, rr, v, t, u, zero = { 0 };
  fe_sqr(z1z1, p->z);
  fe_sqr(z2z2, q->z);
  fe_mul(u1, p->x, z2z2);
  fe_mul(u2, q->x, z1z1);
  fe_mul(t, q->z, z2z2);
  fe_mul(s1, p->y, t);
  fe_mul(t, p->z, z1z1);
  fe_mul(s2, q->y, t);
  fe_sub(h, u2, u1);
  fe_add(t, h, h);
  fe_sqr(i, t);                           // I = (2*H)^2
  fe_mul(j, h, i);                        // J = H*I
  fe_sub(t, s2, s1);
  fe_add(rr, t, t);                       // r = 2*(S2-S1)
  fe_mul(v, u1, i);                       // V = U1*I
  fe_sqr(u, rr);                          // u = r^2
  fe_sub(u, u, j);                        // u = r^2 - J
  fe_add(t, v, v);                        // t = 2V
  fe_sub(r->x, u, t);                     // X3 = r^2 - J - 2V
  fe_sub(t, v, r->x);                     // t = V - X3
  fe_mul(r->y, rr, t);                    // r*(V - X3)
  fe_mul(t, s1, j);
  fe_add(t, t, t);                        // 2*S1*J
  fe_sub(r->y, r->y, t);                  // Y3
  fe_add(t, p->z, q->z);
  fe_sqr(t, t);
  fe_sub(t, t, z1z1);
  fe_sub(t, t, z2z2);
  fe_mul(r->z, t, h);                     // Z3 = ((Z1+Z2)^2 - Z1Z1 - Z2Z2)*H
  // fixups, each chosen by mask (the loop always runs through all of them): p == q (H == 0, S1 == S2) takes the
  // doubling 2*p computed first so the doubling's cost does not depend on the inputs; p == -q (H == 0, S1 != S2)
  // takes the point at infinity; q at infinity takes p; p at infinity takes q; both at infinity take infinity.
  sae_pt d;
  pt_dbl(&d, p);
  uint32_t h_zero = fe_eq(h, zero);
  uint32_t s_eq = fe_eq(rr, zero);
  uint32_t q_inf = pt_is_inf(q);
  uint32_t p_inf = pt_is_inf(p);
  uint32_t both = p_inf & q_inf;
  uint32_t dbl = h_zero & s_eq & ~p_inf & ~q_inf;
  uint32_t negs = h_zero & ~s_eq;
  sae_sel_fe(r->x, dbl, d.x, r->x); sae_sel_fe(r->y, dbl, d.y, r->y); sae_sel_fe(r->z, dbl, d.z, r->z);
  fe_cmov(r->x, zero, negs); fe_cmov(r->y, zero, negs); fe_cmov(r->z, zero, negs);
  sae_sel_fe(r->x, q_inf, p->x, r->x); sae_sel_fe(r->y, q_inf, p->y, r->y); sae_sel_fe(r->z, q_inf, p->z, r->z);
  sae_sel_fe(r->x, p_inf, q->x, r->x); sae_sel_fe(r->y, p_inf, q->y, r->y); sae_sel_fe(r->z, p_inf, q->z, r->z);
  fe_cmov(r->z, zero, both);
}

// r = k*p, k a 256-bit scalar (little-endian limbs): the fixed 256-iteration ladder (the same work whatever the bits).
static void pt_scalar_mult(sae_pt *r, const uint32_t k[8], const sae_pt *p)
{
  sae_pt r0, r1, t;
  pt_inf(&r0);
  pt_copy(&r1, p);
  for (int i = 255; i >= 0; i--) {
    uint32_t bit = (k[i >> 5] >> (i & 31)) & 1u;    // k is 8 little-endian 32-bit limbs
    pt_cswap(&r0, &r1, bit);
    pt_add(&t, &r0, &r1);
    pt_copy(&r1, &t);
    pt_dbl(&t, &r0);
    pt_copy(&r0, &t);
    pt_cswap(&r0, &r1, bit);
  }
  pt_copy(r, &r0);
}

// The affine coordinates (Montgomery form) of a point that is not the point at infinity.
static void pt_affine(fe x, fe y, const sae_pt *p)
{
  fe zinv, zinv2, zinv3;
  fe_inv(zinv, p->z);
  fe_sqr(zinv2, zinv);
  fe_mul(zinv3, zinv2, zinv);
  fe_mul(x, p->x, zinv2);
  fe_mul(y, p->y, zinv3);
}

// 1 when the affine point (x, y) satisfies y^2 = x^3 - 3x + b (x, y in Montgomery form).
static uint32_t pt_on_curve(const fe x, const fe y)
{
  fe yy, xx, t, rhs;
  fe_sqr(yy, y);                          // y^2
  fe_sqr(xx, x);
  fe_mul(rhs, xx, x);                     // x^3
  fe_add(t, x, x);
  fe_add(t, t, x);                        // 3x
  fe_sub(rhs, rhs, t);                    // x^3 - 3x
  fe_add(rhs, rhs, sae_b_mont);           // + b
  return fe_eq(yy, rhs);
}
#endif /* SAE_P256_H */
