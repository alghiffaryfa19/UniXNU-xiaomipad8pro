// SPDX-License-Identifier: GPL-2.0-or-later
// SaeCrypto.h: the SAE (WPA3-Personal, AKM 00-0F-AC:8) dragonfly exchange of piano-wifi-supplicant, group 19 (NIST
// P-256), as IEEE 802.11-2020 section 12.4 defines it (with RFC 7664 as the protocol's origin):
//
//   commit   status(2) || commit-scalar(32) || COMMIT-ELEMENT(64, x||y), both peers, over the auth frames (alg 3)
//   confirm  status(2) || send-confirm(2, little endian) || confirm(32)
//
//   PWE      hunting and pecking (12.4.4.2.2): pwd-seed = HMAC-SHA256(max||min of the two addresses,
//            password || counter); pwd-value = KDF-256(pwd-seed, "SAE Hunting and Pecking", p); the first
//            counter whose pwd-value is below p and whose y^2 = x^3 - 3x + b is a quadratic residue gives the
//            element; the y with LSB(y) == LSB(pwd-seed) is taken. At least 40 counters are run (a random stub
//            password fills the loop once the element is found, so the iteration count carries no password bit).
//   commit   commit-scalar = (rand + mask) mod r with 1 < rand, mask < r; COMMIT-ELEMENT = -(mask * PWE).
//   K        K = rand * (peer-commit-scalar * PWE + PEER-COMMIT-ELEMENT); the point at infinity is refused;
//            k = x(K).
//   keys     keyseed = HMAC-SHA256(0x00*32, k); (commit-scalar + peer-commit-scalar) mod r is the PMKID's and
//            KCK's context: KCK(32) || PMK(32) = KDF-256(keyseed, "SAE KCK and PMK", scalar-sum) (IEEE 802.11-2020
//            12.7.1.7.4); PMKID = L((commit-scalar + peer-commit-scalar) mod r, 0, 128) -- the first 16 bytes of the
//            big-endian scalar-sum itself, as 802.11-2020 (and iwd) take it; the 802.11-2016 HMAC form was an
//            erratum the 2020 revision corrected.
//   confirm  confirm = HMAC-SHA256(KCK, send-confirm || commit-scalar || COMMIT-ELEMENT || peer-commit-scalar ||
//            PEER-COMMIT-ELEMENT) of the confirm's sender; the peer's is checked with a constant-time compare.
//            A peer commit that repeats our own scalar and element is a reflection and is silently discarded.
//
// The 4-way handshake that follows (AKM 8, SHA-256: PRF-384 PTK, HMAC-SHA256-128 MIC, key descriptor version 0)
// lives in piano-wifi-supplicant.c; this header carries only the SAE exchange itself. Hash-to-Element (H2E) and
// anti-clogging tokens are not implemented (hunting and pecking is the mandatory-to-implement derivation).
#ifndef SAE_CRYPTO_H
#define SAE_CRYPTO_H

#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <stdlib.h>
#include <string.h>

#include "SaeP256.h"

enum { SAE_COMMIT_LEN = 98, SAE_CONFIRM_LEN = 36, SAE_SCALAR_LEN = 32, SAE_ELEMENT_LEN = 64 };
#define SAE_MIN_HUNT_CYCLES 40
#define SAE_MAX_HUNT_CYCLES 200

struct sae {
  int state;                                   // 0 idle, 1 commit ready, 2 keys ready (KCK/PMK set)
  uint8_t own[6], peer[6];                     // the two addresses (the PWE's seed uses them sorted)
  uint8_t own_scalar[SAE_SCALAR_LEN], own_element[SAE_ELEMENT_LEN];
  uint32_t own_rand[8];                        // raw limbs; the mask is destroyed at the commit
  uint8_t peer_scalar[SAE_SCALAR_LEN], peer_element[SAE_ELEMENT_LEN];
  sae_pt pwe;                                  // the password element (Montgomery Jacobian)
  uint8_t k[32], keyseed[32], kck[32], pmk[32], pmkid[16];
  uint16_t send_confirm;
};

static void sae_wipe(void *p, size_t n)
{
  volatile uint8_t *v = p;
  while (n--) *v++ = 0;
}

// HMAC-SHA256 and the IEEE 802.11-2020 KDF-SHA256 (12.7.1.2: block i = HMAC(key, LE16(i) || label || context ||
// LE16(length in bits)), i = 1, 2, ... -- no separator byte; the SHA-1 PRF's "label || 0 || data || counter" framing
// is not what this KDF uses).
static void sae_hmac256(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len, uint8_t out[32])
{
  CCHmac(kCCHmacAlgSHA256, key, key_len, data, data_len, out);
}
static void sae_kdf256(const uint8_t *key, size_t key_len, const char *label, const uint8_t *data, size_t data_len,
                       uint8_t *out, size_t len)
{
  size_t label_len = strlen(label), done = 0;
  uint16_t bits = (uint16_t)(len * 8);
  uint8_t buf[128];
  if (2 + label_len + data_len + 2 > sizeof buf) return;      // the labels and data used here fit with room
  for (uint16_t counter = 1; done < len; counter++) {
    size_t n = 0;
    buf[n++] = (uint8_t)counter;
    buf[n++] = (uint8_t)(counter >> 8);
    memcpy(buf + n, label, label_len); n += label_len;
    memcpy(buf + n, data, data_len); n += data_len;
    buf[n++] = (uint8_t)bits;
    buf[n++] = (uint8_t)(bits >> 8);
    uint8_t digest[32];
    sae_hmac256(key, key_len, buf, n, digest);
    size_t take = len - done < 32 ? len - done : 32;
    memcpy(out + done, digest, take);
    done += take;
    sae_wipe(digest, sizeof digest);
  }
  sae_wipe(buf, sizeof buf);
}

// A random value with 1 < v < limit (little-endian limbs); refuses up to 100 draws like the dragonfly reference.
static int sae_rand_range(uint32_t out[8], const uint32_t limit[8])
{
  for (int t = 0; t < 100; t++) {
    uint8_t raw[32];
    arc4random_buf(raw, sizeof raw);
    fe_raw_from_bytes(out, raw);
    sae_wipe(raw, sizeof raw);
    uint32_t one[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };
    if (!sae_is_zero8(out) && !sae_eq(out, one, 8) && sae_lt8(out, limit)) return 0;
  }
  return -1;
}

// y^2 = x^3 - 3x + b, constant time; returns it in Montgomery form.
static void sae_y_sqr(fe out, const fe x)
{
  fe xx, t;
  fe_sqr(xx, x);
  fe_mul(out, xx, x);                     // x^3
  fe_add(t, x, x);
  fe_add(t, t, x);                        // 3x
  fe_sub(out, out, t);                    // x^3 - 3x
  fe_add(out, out, sae_b_mont);           // + b
}

// Is y^2 a quadratic residue? (Legendre via (p-1)/2; the fixed-iteration exponentiation is constant time.) A random
// blinding factor hides the residue's value from any trace power analysis, as the dragonfly reference does.
static uint32_t sae_is_qr(const fe ysqr)
{
  uint8_t raw[32];
  uint32_t blind_raw[8];
  arc4random_buf(raw, sizeof raw);
  fe_raw_from_bytes(blind_raw, raw);
  sae_wipe(raw, sizeof raw);
  fe blind, num, l;
  fe_mul(blind, blind_raw, sae_r2);                 // blind in Montgomery form
  fe_mul(num, ysqr, blind);
  fe_mul(num, num, blind);                          // num = ysqr * blind^2
  fe_pow(l, num, sae_exp_half);                     // legendre symbol (0, 1 or p-1)
  fe one_sq;
  fe_mul(one_sq, blind, blind);
  fe_pow(one_sq, one_sq, sae_exp_half);             // (blind^2)^((p-1)/2) = 1
  uint32_t res = fe_eq(l, sae_one);
  sae_wipe(blind_raw, sizeof blind_raw);
  return res;
}

// SAE group 19 uses HKDF-SHA256 with two independent labels and 48 bytes of output per field element.
static void sae_h2e_field(fe value, const uint8_t seed[32], const char *label)
{
  enum { LABEL_BYTES = sizeof "SAE Hash to Element u1 P1" - 1 };
  uint8_t message[32 + LABEL_BYTES + 1], first[32], second[32], upper[32] = {0}, lower[32];
  memcpy(message + 32, label, LABEL_BYTES);
  message[sizeof message - 1] = 1;
  sae_hmac256(seed, 32, message + 32, LABEL_BYTES + 1, first);
  memcpy(message, first, 32);
  message[sizeof message - 1] = 2;
  sae_hmac256(seed, 32, message, sizeof message, second);

  // Reduce the 384-bit big-endian value in two pieces. sae_r2 represents 2^256 in Montgomery form.
  memcpy(upper + 16, first, 16);
  memcpy(lower, first + 16, 16);
  memcpy(lower + 16, second, 16);
  fe high, low;
  fe_from_bytes(high, upper);
  fe_from_bytes(low, lower);
  fe_mul(high, high, sae_r2);
  fe_add(value, high, low);
  sae_wipe(message, sizeof message);
  sae_wipe(first, sizeof first);
  sae_wipe(second, sizeof second);
  sae_wipe(upper, sizeof upper);
  sae_wipe(lower, sizeof lower);
  sae_wipe(high, sizeof high);
  sae_wipe(low, sizeof low);
}

// Simplified SWU on P-256 (A = -3, Z = -10). All secret-dependent selections use field masks.
static void sae_h2e_map(sae_pt *point, const fe u)
{
  // Montgomery representations of Z, B/(Z*A), and -B/A, calculated modulo the P-256 prime.
  static const fe z = {0xfffffff5u,0xffffffffu,0xffffffffu,0x0000000au,0x00000000u,0x00000000u,0x0000000bu,0xfffffff5u};
  static const fe fallback = {0xf0535ba9u,0x5c8dc32du,0x8c8cf08du,0xc17f77a9u,0x43f892a0u,0x7696788eu,0x99c03e24u,0x98680033u};
  static const fe minus_b_over_a = {0x6341949fu,0x9d899fcbu,0x7d816585u,0x8efaac9au,0xa7b5ba47u,0xa1e0b58eu,0x01826d67u,0xf4100209u};
  fe zu2, denominator, x1, x2, gx1, gx2, y1, y2, squared, neg_y;
  fe_sqr(zu2, u);
  fe_mul(zu2, zu2, z);
  fe_sqr(denominator, zu2);
  fe_add(denominator, denominator, zu2);
  fe_inv(x1, denominator);   // inv0 by exponentiation also maps zero to zero.
  fe_add(x1, x1, sae_one);
  fe_mul(x1, x1, minus_b_over_a);
  fe_cmov(x1, fallback, fe_is_zero(denominator));
  fe_mul(x2, zu2, x1);
  sae_y_sqr(gx1, x1);
  sae_y_sqr(gx2, x2);
  fe_pow(y1, gx1, sae_exp_sqrt);
  fe_pow(y2, gx2, sae_exp_sqrt);
  fe_sqr(squared, y1);

  const uint32_t first = fe_eq(squared, gx1);
  sae_sel_fe(point->x, first, x1, x2);
  sae_sel_fe(point->y, first, y1, y2);
  uint8_t u_bytes[32], y_bytes[32];
  fe_to_bytes(u_bytes, u);
  fe_to_bytes(y_bytes, point->y);
  fe_neg(neg_y, point->y);
  fe_cmov(point->y, neg_y, (u_bytes[31] ^ y_bytes[31]) & 1u);
  memcpy(point->z, sae_one, sizeof point->z);

  sae_wipe(zu2, sizeof zu2);
  sae_wipe(denominator, sizeof denominator);
  sae_wipe(x1, sizeof x1);
  sae_wipe(x2, sizeof x2);
  sae_wipe(gx1, sizeof gx1);
  sae_wipe(gx2, sizeof gx2);
  sae_wipe(y1, sizeof y1);
  sae_wipe(y2, sizeof y2);
  sae_wipe(squared, sizeof squared);
  sae_wipe(neg_y, sizeof neg_y);
  sae_wipe(u_bytes, sizeof u_bytes);
  sae_wipe(y_bytes, sizeof y_bytes);
}

static int sae_derive_pwe_h2e(struct sae *s, const uint8_t *ssid, size_t ssid_len,
                              const uint8_t *password, size_t password_len)
{
  uint8_t seed[32], addresses[12];
  const uint8_t zero[32] = {0};
  sae_pt first, second, pt;
  fe u;
  sae_hmac256(ssid, ssid_len, password, password_len, seed);
  sae_h2e_field(u, seed, "SAE Hash to Element u1 P1");
  sae_h2e_map(&first, u);
  sae_h2e_field(u, seed, "SAE Hash to Element u2 P2");
  sae_h2e_map(&second, u);
  pt_add(&pt, &first, &second);

  // Bind PT to the station pair by multiplying by 1 + HMAC(0, max MAC || min MAC) mod (q - 1).
  const bool own_first = memcmp(s->own, s->peer, 6) > 0;
  memcpy(addresses, own_first ? s->own : s->peer, 6);
  memcpy(addresses + 6, own_first ? s->peer : s->own, 6);
  sae_hmac256(zero, sizeof zero, addresses, sizeof addresses, seed);
  const uint32_t one[8] = {1};
  uint32_t scalar[8], limit[8], reduced[8];
  fe_raw_from_bytes(scalar, seed);
  sae_sub8(limit, sae_r, one);
  const uint32_t borrow = sae_sub8(reduced, scalar, limit);
  sae_sel_fe(scalar, borrow, scalar, reduced);
  sae_add8(scalar, scalar, one);
  pt_scalar_mult(&s->pwe, scalar, &pt);

  sae_wipe(seed, sizeof seed);
  sae_wipe(&first, sizeof first);
  sae_wipe(&second, sizeof second);
  sae_wipe(&pt, sizeof pt);
  sae_wipe(u, sizeof u);
  sae_wipe(scalar, sizeof scalar);
  sae_wipe(reduced, sizeof reduced);
  return pt_is_inf(&s->pwe) ? -1 : 0;
}

// The password element by hunting and pecking (the loop runs a fixed minimum count; a random stub password fills the
// iterations after the element is found so their count is independent of the password). 0 on success.
static int sae_derive_pwe(struct sae *s, const uint8_t password[], size_t password_len)
{
  uint8_t addrs[12];
  if (memcmp(s->own, s->peer, 6) > 0) { memcpy(addrs, s->own, 6); memcpy(addrs + 6, s->peer, 6); }
  else { memcpy(addrs, s->peer, 6); memcpy(addrs + 6, s->own, 6); }
  uint8_t stub[64];
  if (password_len < 1 || password_len > sizeof stub) return -1;
  arc4random_buf(stub, password_len);               // fills the loop once the element is found
  uint8_t prime_bytes[32];
  fe_raw_to_bytes(prime_bytes, sae_p);              // sae_p is plain (it is the modulus itself)
  fe x_kept, ysqr, ysqr_kept;
  memset(x_kept, 0, sizeof x_kept);                 // the mask selects read them on every iteration
  memset(ysqr_kept, 0, sizeof ysqr_kept);
  uint32_t x_raw[8];
  uint8_t x_ok_total = 0;
  uint8_t seed_odd = 0;
  for (uint8_t counter = 1; counter <= SAE_MAX_HUNT_CYCLES && (counter <= SAE_MIN_HUNT_CYCLES || !x_ok_total); counter++) {
    uint8_t seed[32];
    uint8_t data[65];
    if (password_len + 1 > sizeof data) break;
    uint32_t m = sae_mask(x_ok_total);              // once the element is found the stub password fills the loop:
    for (size_t j = 0; j < password_len; j++)       // every byte mask-selected, no password-dependent pointer
      data[j] = (uint8_t)((stub[j] & m) | (password[j] & ~m));
    data[password_len] = counter;
    sae_hmac256(addrs, sizeof addrs, data, password_len + 1, seed);
    sae_wipe(data, sizeof data);
    uint8_t x_bytes[32];
    sae_kdf256(seed, 32, "SAE Hunting and Pecking", prime_bytes, 32, x_bytes, 32);
    fe_raw_from_bytes(x_raw, x_bytes);
    sae_wipe(x_bytes, sizeof x_bytes);
    uint32_t x_in_range = (uint32_t)sae_lt8(x_raw, sae_p);
    fe x;
    fe_mul(x, x_raw, sae_r2);                       // to Montgomery
    sae_y_sqr(ysqr, x);
    uint32_t qr = sae_is_qr(ysqr);
    uint8_t found = (uint8_t)(x_in_range & qr & ~x_ok_total);
    sae_sel_fe(x_kept, found, x, x_kept);
    sae_sel_fe(ysqr_kept, found, ysqr, ysqr_kept);
    seed_odd = sae_sel(found, seed[31] & 1u, seed_odd);
    x_ok_total |= found;
    sae_wipe(seed, sizeof seed);
  }
  sae_wipe(stub, sizeof stub);
  if (!x_ok_total) return -1;
  fe y1, y2;
  uint8_t y1_bytes[32], y2_bytes[32];
  fe_pow(y1, ysqr_kept, sae_exp_sqrt);              // a square root (p = 3 mod 4), Montgomery form
  fe_neg(y2, y1);                                   // the other root: p - y1 (parity flipped, y1 is not 0)
  fe_to_bytes(y1_bytes, y1);                        // the seed's LSB selects on the DECODED y's parity: the low
  fe_to_bytes(y2_bytes, y2);                        // limb of the Montgomery form carries a different parity
  uint32_t flip = (uint32_t)(y1_bytes[31] & 1u) ^ seed_odd;
  sae_sel_fe(s->pwe.y, flip, y2, y1);               // take the root whose parity matches, by mask (no branch)
  memcpy(s->pwe.x, x_kept, sizeof x_kept);
  memcpy(s->pwe.z, sae_one, sizeof s->pwe.z);
  sae_wipe(y1_bytes, sizeof y1_bytes);
  sae_wipe(y2_bytes, sizeof y2_bytes);
  sae_wipe(y1, sizeof y1);
  sae_wipe(y2, sizeof y2);
  sae_wipe(x_raw, sizeof x_raw);
  return 0;
}

// Wipes everything the exchange held.
static void sae_clear(struct sae *s)
{
  sae_wipe(s, sizeof *s);
}

// Derives the password element and builds the commit (scalar and element): the caller sends the commit status, the 32-byte
// scalar and the 64-byte element (x||y) over the auth frame. `rand32` and `mask32` may be NULL (random values are
// drawn); the seeded form exists for the self-test's golden vectors.
static int sae_prepare_commit_for_network(struct sae *s, const uint8_t own[6], const uint8_t peer[6],
                                          const uint8_t *password, size_t password_len, const uint8_t *h2e_ssid,
                                          size_t ssid_len, const uint8_t rand32[32], const uint8_t mask32[32])
{
  memset(s, 0, sizeof *s);
  memcpy(s->own, own, 6);
  memcpy(s->peer, peer, 6);
  const int pwe = h2e_ssid ? sae_derive_pwe_h2e(s, h2e_ssid, ssid_len, password, password_len) :
                            sae_derive_pwe(s, password, password_len);
  if (pwe != 0) return -1;
  if (rand32) {
    fe_raw_from_bytes(s->own_rand, rand32);
    if (!sae_lt8(s->own_rand, sae_r)) return -1;    // the seeded form (self-test) needs 0 < rand < r
  } else if (sae_rand_range(s->own_rand, sae_r) != 0) return -1;
  uint32_t mask[8];
  if (mask32) {
    fe_raw_from_bytes(mask, mask32);
    if (!sae_lt8(mask, sae_r)) { sae_wipe(mask, sizeof mask); return -1; }
  } else if (sae_rand_range(mask, sae_r) != 0) { sae_wipe(mask, sizeof mask); return -1; }
  uint32_t scalar[8];
  sae_sc_add(scalar, s->own_rand, mask);            // commit-scalar = (rand + mask) mod r; 1 < scalar < r
  uint32_t one[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };
  if (sae_is_zero8(scalar) || sae_eq(scalar, one, 8)) { sae_wipe(mask, sizeof mask); return -1; }
  fe_raw_to_bytes(s->own_scalar, scalar);
  sae_pt me;
  pt_scalar_mult(&me, mask, &s->pwe);               // mask * PWE
  fe x, y;
  if (pt_is_inf(&me)) { sae_wipe(mask, sizeof mask); return -1; }
  pt_affine(x, y, &me);
  fe_neg(y, y);                                     // COMMIT-ELEMENT = -(mask * PWE)
  fe_to_bytes(s->own_element, x);
  fe_to_bytes(s->own_element + 32, y);
  sae_wipe(mask, sizeof mask);                      // the mask is destroyed at the commit (RFC 7664)
  s->state = 1;
  return 0;
}
static int sae_prepare_commit_seeded(struct sae *s, const uint8_t own[6], const uint8_t peer[6],
                                     const uint8_t *password, size_t password_len, const uint8_t rand32[32],
                                     const uint8_t mask32[32])
{
  return sae_prepare_commit_for_network(s, own, peer, password, password_len, NULL, 0, rand32, mask32);
}

// A peer commit's scalar must satisfy 1 < s < r; its element's coordinates must be below p and on the curve. 0 ok,
// -1 invalid, -2 a reflection of our own commit (silently discard).
static int sae_commit_check(struct sae *s, const uint8_t scalar[32], const uint8_t element[64])
{
  uint32_t sc[8], one[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };
  fe_raw_from_bytes(sc, scalar);
  if (sae_is_zero8(sc) || sae_eq(sc, one, 8) || !sae_lt8(sc, sae_r)) return -1;
  uint32_t xr[8], yr[8];
  fe_raw_from_bytes(xr, element);
  fe_raw_from_bytes(yr, element + 32);
  if (!sae_lt8(xr, sae_p) || !sae_lt8(yr, sae_p)) return -1;
  fe x, y;
  fe_mul(x, xr, sae_r2);
  fe_mul(y, yr, sae_r2);
  if (!pt_on_curve(x, y)) return -1;
  // reflection: the peer's commit repeats our own scalar and element
  uint8_t diff = 0;
  for (int i = 0; i < SAE_SCALAR_LEN; i++) diff |= (uint8_t)(s->own_scalar[i] ^ scalar[i]);
  for (int i = 0; i < SAE_ELEMENT_LEN; i++) diff |= (uint8_t)(s->own_element[i] ^ element[i]);
  if (diff == 0) return -2;
  memcpy(s->peer_scalar, scalar, SAE_SCALAR_LEN);
  memcpy(s->peer_element, element, SAE_ELEMENT_LEN);
  return 0;
}

// Processes the accepted peer commit: K, keyseed, KCK, PMK, PMKID. 0 on success.
static int sae_process_commit(struct sae *s)
{
  if (s->state != 1) return -1;
  uint32_t psc[8];
  fe_raw_from_bytes(psc, s->peer_scalar);
  sae_pt t, a, kpt;
  pt_scalar_mult(&t, psc, &s->pwe);                 // peer-commit-scalar * PWE
  fe px, py;
  fe_from_bytes(px, s->peer_element);
  fe_from_bytes(py, s->peer_element + 32);
  sae_pt pe;
  memcpy(pe.x, px, sizeof px); memcpy(pe.y, py, sizeof py); memcpy(pe.z, sae_one, sizeof pe.z);
  pt_add(&a, &t, &pe);                              // + PEER-COMMIT-ELEMENT
  if (pt_is_inf(&a)) return -1;                     // the identity element is refused
  pt_scalar_mult(&kpt, s->own_rand, &a);            // K = rand * (...)
  if (pt_is_inf(&kpt)) return -1;
  fe kx, ky;
  pt_affine(kx, ky, &kpt);
  fe_to_bytes(s->k, kx);                            // k = x(K)
  sae_wipe(s->own_rand, sizeof s->own_rand);
  // keyseed = HMAC-SHA256(0^32, k)
  uint8_t zero[32] = { 0 };
  sae_hmac256(zero, sizeof zero, s->k, sizeof s->k, s->keyseed);
  // scalar-sum = (own + peer) mod r, kept big-endian; KCK || PMK = KDF-256(keyseed, "SAE KCK and PMK", scalar-sum),
  // derived into a temporary that is wiped after the split
  uint32_t own_sc[8], peer_sc[8], sum[8];
  fe_raw_from_bytes(own_sc, s->own_scalar);
  fe_raw_from_bytes(peer_sc, s->peer_scalar);
  sae_sc_add(sum, own_sc, peer_sc);
  uint8_t sum_bytes[32];
  fe_raw_to_bytes(sum_bytes, sum);
  uint8_t kck_pmk[64];
  sae_kdf256(s->keyseed, 32, "SAE KCK and PMK", sum_bytes, 32, kck_pmk, 64);
  memcpy(s->kck, kck_pmk, 32);
  memcpy(s->pmk, kck_pmk + 32, 32);
  sae_wipe(kck_pmk, sizeof kck_pmk);
  // PMKID = L((commit-scalar + peer-commit-scalar) mod r, 0, 128): the big-endian scalar-sum's first 16 bytes
  // (IEEE 802.11-2020 12.7.1.7.4, as iwd takes it)
  memcpy(s->pmkid, sum_bytes, 16);
  s->send_confirm = 0;
  s->state = 2;
  return 0;
}

// Builds our confirm (status 2 body): the send-confirm counter (little endian) then the 32-byte MAC. 34 bytes.
static int sae_write_confirm(struct sae *s, uint8_t out[34])
{
  if (s->state != 2) return -1;
  if (s->send_confirm < 0xffff) s->send_confirm++;
  out[0] = (uint8_t)s->send_confirm;
  out[1] = (uint8_t)(s->send_confirm >> 8);
  uint8_t data[2 + SAE_SCALAR_LEN + SAE_ELEMENT_LEN + SAE_SCALAR_LEN + SAE_ELEMENT_LEN];
  memcpy(data, out, 2);
  memcpy(data + 2, s->own_scalar, SAE_SCALAR_LEN);
  memcpy(data + 2 + SAE_SCALAR_LEN, s->own_element, SAE_ELEMENT_LEN);
  memcpy(data + 2 + SAE_SCALAR_LEN + SAE_ELEMENT_LEN, s->peer_scalar, SAE_SCALAR_LEN);
  memcpy(data + 2 + SAE_SCALAR_LEN + SAE_ELEMENT_LEN + SAE_SCALAR_LEN, s->peer_element, SAE_ELEMENT_LEN);
  sae_hmac256(s->kck, 32, data, sizeof data, out + 2);
  sae_wipe(data, sizeof data);
  return 0;
}

// Checks the peer's confirm: HMAC-SHA256(KCK, its send-confirm || its scalar || its element || ours || ours),
// constant time. 0 on success.
static int sae_check_confirm(const struct sae *s, const uint8_t in[34])
{
  if (s->state != 2) return -1;
  uint8_t data[2 + SAE_SCALAR_LEN + SAE_ELEMENT_LEN + SAE_SCALAR_LEN + SAE_ELEMENT_LEN], mac[32];
  memcpy(data, in, 2);
  memcpy(data + 2, s->peer_scalar, SAE_SCALAR_LEN);
  memcpy(data + 2 + SAE_SCALAR_LEN, s->peer_element, SAE_ELEMENT_LEN);
  memcpy(data + 2 + SAE_SCALAR_LEN + SAE_ELEMENT_LEN, s->own_scalar, SAE_SCALAR_LEN);
  memcpy(data + 2 + SAE_SCALAR_LEN + SAE_ELEMENT_LEN + SAE_SCALAR_LEN, s->own_element, SAE_ELEMENT_LEN);
  sae_hmac256(s->kck, 32, data, sizeof data, mac);
  sae_wipe(data, sizeof data);
  uint8_t diff = 0;
  for (int i = 0; i < 32; i++) diff |= (uint8_t)(mac[i] ^ in[2 + i]);
  sae_wipe(mac, sizeof mac);
  return diff ? -1 : 0;
}
#endif /* SAE_CRYPTO_H */
