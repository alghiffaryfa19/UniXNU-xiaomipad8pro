// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianovideo {
// Internal setting for an absent boot argument. The live sysctl accepts only
// the explicit modes, including 0 as a global copy override.
constexpr uint32_t kDirectAuto = 3;
constexpr uint32_t directSettingValue(uint32_t setting)
{
  return setting == kDirectAuto ? 0 : setting;
}

struct alignas(4) DirectChoice {
  enum class Source : uint16_t { None, Default, Explicit };
  uint16_t mode = 0;
  Source source = Source::None;
  const char *sourceName() const
  {
    return source == Source::None ? "none" : source == Source::Default ? "default" : "explicit";
  }
};

constexpr DirectChoice chooseDirectMode(uint32_t setting, uint32_t width, uint32_t height, bool webKit)
{
  if (setting != kDirectAuto) return {uint16_t(setting), DirectChoice::Source::Explicit};
  const bool wide = width > 1920 || height > 1080;
  return {uint16_t(wide && !webKit ? 2 : 0), DirectChoice::Source::Default};
}
}
