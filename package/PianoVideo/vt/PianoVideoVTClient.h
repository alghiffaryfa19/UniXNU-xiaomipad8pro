// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <string.h>

namespace pianovideo { namespace vtclient {
enum class Kind { WebKitGpu, ChromeGpu, VtXpc, Other };
constexpr char GrantName[] = "com.apple.WebKit";
constexpr char GpuEntitlement[] = "com.apple.rootless.storage.WebKitGPUSandbox";

// 0090 compares whole list members to a 16-character kernel name. Only WebKit
// supplies a GPU-specific credential for the second check in initWithTask.
inline bool grantName(const char *name) {
  return name && !strncmp(name, GrantName, sizeof GrantName - 1);
}
inline bool equals(const char *value, const char *expected) {
  return value && !strcmp(value, expected);
}
struct Identity {
  Kind kind = Kind::Other;
  bool webKitFamily = false;
  bool qualifiesForGrant() const {
    return webKitFamily && kind == Kind::WebKitGpu;
  }
  bool offersHevc(bool wide) const {
    return !webKitFamily || (kind == Kind::WebKitGpu && wide);
  }
};
inline Identity identify(bool webKitFamily, bool gpuEntitled, bool platform,
                         const char *signingId, const char *team, const char *executable) {
  if (webKitFamily) {
    const bool gpu = platform && gpuEntitled && equals(signingId, "com.apple.WebKit.GPU");
    return {gpu ? Kind::WebKitGpu : Kind::Other, true};
  }
  if (platform && equals(signingId, "com.apple.coremedia.videodecoder"))
    return {Kind::VtXpc, false};
  // Attribution only. The executable basename is not a sandbox credential.
  if (equals(team, "EQHXZ8M8AV") && equals(signingId, "com.google.Chrome.helper") &&
      (equals(executable, "Google Chrome Helper (GPU)") ||
       equals(executable, "Google Chrome Helper (Aperitif GPU)")))
    return {Kind::ChromeGpu, false};
  return {};
}
}} // namespace pianovideo::vtclient
