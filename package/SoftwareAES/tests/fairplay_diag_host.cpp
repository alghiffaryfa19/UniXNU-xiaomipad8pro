// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for SoftwareAES selector classification and FairPlay telemetry formatting.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. fairplay_diag_host.cpp -o /tmp/fairplay_diag_host && /tmp/fairplay_diag_host
#include "FairPlayDiag.h"
#include <cassert>
#include <cstring>

int main()
{
  using namespace softwareaes;

  // Key selector classification: raw keys require 128/192/256; UID-derived 0x8a4/0x899 require 128-bit and chip ID.
  assert(classifySelector(0u, 128u, false) == KeyKind::Raw);
  assert(classifySelector(0u, 192u, false) == KeyKind::Raw);
  assert(classifySelector(0u, 256u, true) == KeyKind::Raw);
  assert(classifySelector(0u, 512u, true) == KeyKind::Unsupported);

  assert(classifySelector(kNonceEntangleSelector, 128u, true) == KeyKind::Nonce0x8a4);
  assert(classifySelector(kNonceEntangleSelector, 256u, true) == KeyKind::Unsupported);
  assert(classifySelector(kNonceEntangleSelector, 128u, false) == KeyKind::Unsupported);

  assert(classifySelector(kFairPlayLocalKeySelector, 128u, true) == KeyKind::FairPlay0x899);
  assert(classifySelector(kFairPlayLocalKeySelector, 256u, true) == KeyKind::Unsupported);
  assert(classifySelector(kFairPlayLocalKeySelector, 128u, false) == KeyKind::Unsupported);

  // Shared GID or unknown selectors stay unsupported.
  assert(classifySelector(0x89cu, 128u, true) == KeyKind::Unsupported);
  assert(classifySelector(0x8a1u, 128u, true) == KeyKind::Unsupported);
  assert(classifySelector(2001u, 128u, true) == KeyKind::Unsupported);

  // isSelectorSupported contract.
  assert(isSelectorSupported(0u, false));
  assert(isSelectorSupported(0u, true));
  assert(!isSelectorSupported(0x899u, false));
  assert(isSelectorSupported(0x899u, true));
  assert(!isSelectorSupported(0x8a4u, false));
  assert(isSelectorSupported(0x8a4u, true));
  assert(!isSelectorSupported(0x89cu, true));
  assert(!isSelectorSupported(0x8a1u, true));
  assert(!isSelectorSupported(2001u, true));

  // Diagnostic line formatter: baseline, active FairPlay + unsupported 0x89c, and edge truncation cases.
  char buf[kFairPlayDiagCapacity];
  size_t len = formatFairPlayDiag(1u, 0u, 0u, 0u, 0u, 7u, buf, sizeof(buf));
  const char *expectedZero =
      "aes_registered=1 fairplay_0x899_uses=0 nonce_0x8a4_uses=0 "
      "unsupported_uses=0 last_unsupported_selector=0x0 completed=7\n";
  assert(len == std::strlen(expectedZero));
  assert(std::strcmp(buf, expectedZero) == 0);

  len = formatFairPlayDiag(1u, 1u, 2u, 3u, 0x89cu, 19u, buf, sizeof(buf));
  const char *expectedActive =
      "aes_registered=1 fairplay_0x899_uses=1 nonce_0x8a4_uses=2 "
      "unsupported_uses=3 last_unsupported_selector=0x89c completed=19\n";
  assert(len == std::strlen(expectedActive));
  assert(std::strcmp(buf, expectedActive) == 0);

  assert(formatFairPlayDiag(1u, 1u, 1u, 1u, 1u, 1u, nullptr, sizeof(buf)) == 0u);
  assert(formatFairPlayDiag(1u, 1u, 1u, 1u, 1u, 1u, buf, 0u) == 0u);

  char one[1] = {'x'};
  assert(formatFairPlayDiag(1u, 1u, 1u, 1u, 1u, 1u, one, sizeof(one)) == 0u);
  assert(one[0] == '\0');

  char small[16];
  len = formatFairPlayDiag(1u, 1u, 1u, 1u, 0x89cu, 1u, small, sizeof(small));
  assert(len == 15u);
  assert(small[14] == '\n' && small[15] == '\0');
  assert(std::memcmp(small, "aes_registered", 14) == 0);
  return 0;
}
