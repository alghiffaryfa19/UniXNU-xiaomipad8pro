// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 7, the management frame protection's receive rule (wifi-sae, opt-in piano-wifi-sae): the MMIE of a
// group-addressed robust management frame (IEEE 802.11-2020 11.3.6 / the BIP cipher suite 00-0F-AC:6) read, and its
// BIP-CMAC-128 integrity check made — AES-CMAC-128 (RFC 4493) over the transmit address and the frame as far as the MMIE,
// its MIC field zeroed, keyed with the association's IGTK. A group-addressed deauthentication or disassociation of a PMF
// association that does not pass it must never end the link (WifiSta.h's receive branch): an unauthenticated teardown is
// exactly what management frame protection exists to refuse. Nothing here allocates, logs or sleeps; the keys are the
// caller's and are never copied out of this file's hands.
//
// The whole of AES-128 here is for that one check (the firmware holds the transmit side's keys): one block cipher
// encrypt, the RFC 4493 CMAC around it, the constant-time compares. The pinning vectors are RFC 4493's own (the host
// tests) — nothing here comes from another driver.
#pragma once
#include <stdint.h>
#include "WifiDot11.h"
#include "WifiHw.h"

namespace pianowifi {

constexpr uint32_t kBipMicBytes = 8, kBipIpnBytes = 6, kBipMmieBytes = 18, kBipMmieAt = kDot11HeaderBytes + 2;
constexpr uint32_t kBipFrameMin = kBipMmieAt + kBipMmieBytes;   // header, reason, the whole MMIE

// The MMIE of a group-addressed management frame's body: element id 76, length 18, then the control (its first byte's
// low three bits the key id: the IGTK's 4 and 5), the 8-byte MIC and the 6-byte IPN. True when one is here whole, its
// fields out.
inline bool bipParseMmie(const uint8_t *f, uint32_t length, uint8_t &keyId, const uint8_t *&mic, const uint8_t *&ipn)
{
  keyId = 0;
  mic = nullptr;
  ipn = nullptr;
  if (!f || length < kBipFrameMin) return false;
  if (f[kBipMmieAt] != 76 || f[kBipMmieAt + 1] != kBipMmieBytes) return false;
  keyId = uint8_t(f[kBipMmieAt + 2] & 0x7);   // the control's key id: the low three bits of its first byte
  mic = f + kBipMmieAt + 4;
  ipn = f + kBipMmieAt + 12;
  return true;
}

// The candidate IPN is strictly newer than the last accepted one (both the MMIE's little-endian 6 bytes): BIP's replay
// rule — a replayed or older group-addressed frame is refused whatever its MIC says.
inline bool bipIpnNewer(const uint8_t *candidate, const uint8_t *last)
{
  for (uint32_t i = kBipIpnBytes; i > 0; --i) {
    if (candidate[i - 1] != last[i - 1]) return candidate[i - 1] > last[i - 1];
  }
  return false;
}

namespace bipdetail {

constexpr uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9,
    0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f,
    0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07,
    0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3,
    0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58,
    0xcf, 0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3,
    0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec, 0x5f,
    0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
    0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac,
    0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a,
    0xae, 0x08, 0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a, 0x70,
    0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf, 0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42,
    0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};

inline uint8_t xtime(uint8_t x) { return uint8_t((x << 1) ^ ((x >> 7) * 0x1b)); }

// One AES-128 encryption of `block` in place with `rk` (44 words of the expansion below).
inline void aesBlock(const uint32_t *rk, uint8_t *block)
{
  for (uint32_t i = 0; i < 16; ++i) block[i] ^= uint8_t(rk[i >> 2] >> (8 * (i & 3)));
  for (uint32_t round = 1; round < 10; ++round) {
    uint8_t t[16];
    for (uint32_t i = 0; i < 16; ++i) t[i] = kSbox[block[i]];
    for (uint32_t r = 0; r < 4; ++r) {   // ShiftRows: row r of column c comes from column (c + r) % 4 (index 4*col + row)
      block[r] = t[4 * (r & 3) + r];
      block[4 + r] = t[4 * ((1 + r) & 3) + r];
      block[8 + r] = t[4 * ((2 + r) & 3) + r];
      block[12 + r] = t[4 * ((3 + r) & 3) + r];
    }
    for (uint32_t c = 0; c < 4; ++c) {   // MixColumns
      uint8_t *col = block + 4 * c, a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
      col[0] = uint8_t(xtime(a0) ^ xtime(a1) ^ a1 ^ a2 ^ a3);
      col[1] = uint8_t(a0 ^ xtime(a1) ^ xtime(a2) ^ a2 ^ a3);
      col[2] = uint8_t(a0 ^ a1 ^ xtime(a2) ^ xtime(a3) ^ a3);
      col[3] = uint8_t(xtime(a0) ^ a0 ^ a1 ^ a2 ^ xtime(a3));
    }
    const uint32_t *k = rk + 4 * round;
    for (uint32_t i = 0; i < 16; ++i) block[i] ^= uint8_t(k[i >> 2] >> (8 * (i & 3)));
  }
  uint8_t t[16];   // the last round: no MixColumns
  for (uint32_t i = 0; i < 16; ++i) t[i] = kSbox[block[i]];
  for (uint32_t r = 0; r < 4; ++r) {
    block[r] = t[4 * (r & 3) + r];
    block[4 + r] = t[4 * ((1 + r) & 3) + r];
    block[8 + r] = t[4 * ((2 + r) & 3) + r];
    block[12 + r] = t[4 * ((3 + r) & 3) + r];
  }
  const uint32_t *k = rk + 40;
  for (uint32_t i = 0; i < 16; ++i) block[i] ^= uint8_t(k[i >> 2] >> (8 * (i & 3)));
}

// The AES-128 key schedule (FIPS 197): 44 words into `rk`.
inline void aesKey(const uint8_t key[16], uint32_t rk[44])
{
  static const uint8_t rcon[10] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};
  for (uint32_t i = 0; i < 4; ++i)
    rk[i] = uint32_t(key[4 * i]) | uint32_t(key[4 * i + 1]) << 8 | uint32_t(key[4 * i + 2]) << 16 |
            uint32_t(key[4 * i + 3]) << 24;
  for (uint32_t i = 4; i < 44; ++i) {
    uint32_t t = rk[i - 1];
    if (i % 4 == 0) {
      t = uint32_t(kSbox[(t >> 8) & 0xff]) | uint32_t(kSbox[(t >> 16) & 0xff]) << 8 |
          uint32_t(kSbox[(t >> 24) & 0xff]) << 16 | uint32_t(kSbox[t & 0xff]) << 24;
      t ^= uint32_t(rcon[i / 4 - 1]);
    }
    rk[i] = rk[i - 4] ^ t;
  }
}

}  // namespace bipdetail

// AES-CMAC-128 (RFC 4493) of `data` with `key`: the 16-byte tag out.
inline void bipCmac(const uint8_t key[16], const uint8_t *data, uint32_t length, uint8_t tag[16])
{
  using namespace bipdetail;
  uint32_t rk[44];
  aesKey(key, rk);
  uint8_t l[16] = {};
  aesBlock(rk, l);
  uint8_t k1[16], k2[16];
  const uint8_t carry1 = l[0] >> 7;
  for (uint32_t i = 0; i < 15; ++i) k1[i] = uint8_t((l[i] << 1) | (l[i + 1] >> 7));
  k1[15] = uint8_t(l[15] << 1);        // the 128-bit shift's bit 0 is 0: the bit shifted out is the 0x87's to take
  k1[15] ^= carry1 * 0x87;
  const uint8_t carry2 = k1[0] >> 7;
  for (uint32_t i = 0; i < 15; ++i) k2[i] = uint8_t((k1[i] << 1) | (k1[i + 1] >> 7));
  k2[15] = uint8_t(k1[15] << 1);
  k2[15] ^= carry2 * 0x87;
  uint8_t t[16] = {};
  uint32_t blocks = (length + 15) / 16;
  if (!blocks) blocks = 1;   // the empty message is its own padded last block (RFC 4493's first example)
  for (uint32_t b = 0; b < blocks; ++b) {
    uint8_t m[16] = {};
    const uint32_t at = b * 16;
    const uint32_t left = length > at ? length - at : 0;
    const uint32_t take = left < 16 ? left : 16;
    for (uint32_t i = 0; i < take; ++i) m[i] = data[at + i];
    if (b == blocks - 1) {   // the last block carries the subkey: K1 when whole, the padding and K2 when not
      if (left == 16) {
        for (uint32_t i = 0; i < 16; ++i) m[i] ^= k1[i];
      } else {
        m[left] ^= 0x80;
        for (uint32_t i = 0; i < 16; ++i) m[i] ^= k2[i];
      }
    }
    for (uint32_t i = 0; i < 16; ++i) m[i] ^= t[i];
    aesBlock(rk, m);
    for (uint32_t i = 0; i < 16; ++i) t[i] = m[i];
  }
  for (uint32_t i = 0; i < 16; ++i) tag[i] = t[i];
}

// The BIP MIC of a group-addressed management frame (the deauthentication and disassociation ends of a PMF association):
// AES-CMAC with the IGTK over the transmit address and the frame from its first byte as far as the MMIE, the MMIE's MIC
// field zeroed; the tag's first 8 bytes are the MMIE's MIC (802.11-2020 12.5.6). True when the frame's own MIC is it.
inline bool bipMicOk(const uint8_t key[16], const uint8_t *f, uint32_t length, const uint8_t *mic)
{
  if (!f || length < kBipFrameMin || !mic) return false;
  uint8_t data[kBipIpnBytes + kBipFrameMin];
  for (uint32_t i = 0; i < 6; ++i) data[i] = f[10 + i];   // the transmit address (address 2)
  for (uint32_t i = 0; i < kBipFrameMin; ++i) data[6 + i] = f[i];
  for (uint32_t i = 0; i < kBipMicBytes; ++i) data[6 + kBipMmieAt + 4 + i] = 0;   // the MIC field, zeroed for the check
  uint8_t tag[16];
  bipCmac(key, data, sizeof data, tag);
  uint8_t diff = 0;
  for (uint32_t i = 0; i < kBipMicBytes; ++i) diff |= uint8_t(tag[i] ^ mic[i]);
  return diff == 0;
}

}  // namespace pianowifi
