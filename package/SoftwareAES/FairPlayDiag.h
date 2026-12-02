// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_SOFTWARE_AES_FAIRPLAY_DIAG_H
#define PIANO_SOFTWARE_AES_FAIRPLAY_DIAG_H

#include <stddef.h>
#include <stdint.h>

namespace softwareaes {

enum : uint32_t {
  kFairPlayLocalKeySelector = 0x899u,
  kNonceEntangleSelector = 0x8a4u,   // 2212
};

inline constexpr char kFairPlayKeyLabel[] = "UniXNU software AES key 0x899";
inline constexpr char kNonceKeyLabel[] = "UniXNU software AES key 0x8a4";
constexpr size_t kFairPlayDiagCapacity = 256;

enum class KeyKind : uint8_t {
  Raw = 0,
  Nonce0x8a4 = 1,
  FairPlay0x899 = 2,
  Unsupported = 3,
};

constexpr KeyKind classifySelector(uint32_t selector, uint32_t bits, bool hasChipId)
{
  if (selector == 0u) {
    return (bits == 128u || bits == 192u || bits == 256u) ? KeyKind::Raw : KeyKind::Unsupported;
  }
  if (selector == kNonceEntangleSelector) {
    return (bits == 128u && hasChipId) ? KeyKind::Nonce0x8a4 : KeyKind::Unsupported;
  }
  if (selector == kFairPlayLocalKeySelector) {
    return (bits == 128u && hasChipId) ? KeyKind::FairPlay0x899 : KeyKind::Unsupported;
  }
  return KeyKind::Unsupported;
}

constexpr bool isSelectorSupported(uint32_t selector, bool hasChipId)
{
  if (selector == 0u) return true;
  if (selector == kFairPlayLocalKeySelector || selector == kNonceEntangleSelector) return hasChipId;
  return false;
}

namespace detail {

inline void appendStr(char *out, size_t limit, size_t *at, const char *s)
{
  while (*s && *at < limit) {
    out[(*at)++] = *s++;
  }
}

inline void appendDec(char *out, size_t limit, size_t *at, uint32_t value)
{
  char digits[16];
  unsigned count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10u));
    value /= 10u;
  } while (value != 0u);
  while (count > 0u && *at < limit) {
    out[(*at)++] = digits[--count];
  }
}

inline void appendHex(char *out, size_t limit, size_t *at, uint32_t value)
{
  static constexpr char kHex[] = "0123456789abcdef";
  char digits[16];
  unsigned count = 0;
  appendStr(out, limit, at, "0x");
  do {
    digits[count++] = kHex[value & 0xfu];
    value >>= 4;
  } while (value != 0u);
  while (count > 0u && *at < limit) {
    out[(*at)++] = digits[--count];
  }
}

}  // namespace detail

inline size_t formatFairPlayDiag(uint32_t registered,
                                 uint32_t fairplay0x899Uses,
                                 uint32_t nonce0x8a4Uses,
                                 uint32_t unsupportedUses,
                                 uint32_t lastUnsupportedSelector,
                                 uint32_t completed,
                                 char *out,
                                 size_t capacity)
{
  if (!out || capacity == 0u) return 0u;
  if (capacity == 1u) {
    out[0] = '\0';
    return 0u;
  }
  const size_t limit = capacity - 2u;
  size_t at = 0u;
  detail::appendStr(out, limit, &at, "aes_registered=");
  detail::appendDec(out, limit, &at, registered);
  detail::appendStr(out, limit, &at, " fairplay_0x899_uses=");
  detail::appendDec(out, limit, &at, fairplay0x899Uses);
  detail::appendStr(out, limit, &at, " nonce_0x8a4_uses=");
  detail::appendDec(out, limit, &at, nonce0x8a4Uses);
  detail::appendStr(out, limit, &at, " unsupported_uses=");
  detail::appendDec(out, limit, &at, unsupportedUses);
  detail::appendStr(out, limit, &at, " last_unsupported_selector=");
  detail::appendHex(out, limit, &at, lastUnsupportedSelector);
  detail::appendStr(out, limit, &at, " completed=");
  detail::appendDec(out, limit, &at, completed);
  out[at++] = '\n';
  out[at] = '\0';
  return at;
}

}  // namespace softwareaes

#endif
