// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiAssoc.h"

namespace pianowifi {

constexpr uint32_t kCountrySetTimeoutMs = 2000;
constexpr bool countrySetEnabled(bool regSnap, uint32_t regSet) { return regSnap && regSet == 1; }

// ISO 3166-1 officially assigned alpha-2 codes, indexed by the first letter.
inline bool isoCountryAlpha2(uint8_t a, uint8_t b)
{
  constexpr const char *second[] = {
    /* A */ "DEFGILMOQRSTUWXZ",
    /* B */ "ABDEFGHIJLMNOQRSTVWYZ",
    /* C */ "ACDFGHIKLMNORUVWXYZ",
    /* D */ "EJKMOZ",
    /* E */ "CEGHRST",
    /* F */ "IJKMOR",
    /* G */ "ABDEFGHILMNPQRSTUWY",
    /* H */ "KMNRTU",
    /* I */ "DELMNOQRST",
    /* J */ "EMOP",
    /* K */ "EGHIMNPRWYZ",
    /* L */ "ABCIKRSTUVY",
    /* M */ "ACDEFGHKLMNOPQRSTUVWXYZ",
    /* N */ "ACEFGILOPRUZ",
    /* O */ "M",
    /* P */ "AEFGHKLMNRSTWY",
    /* Q */ "A",
    /* R */ "EOSUW",
    /* S */ "ABCDEGHIJKLMNORSTVXYZ",
    /* T */ "CDFGHJKLMNORTVWZ",
    /* U */ "AGMSYZ",
    /* V */ "ACEGINU",
    /* W */ "FS",
    /* X */ "",
    /* Y */ "ET",
    /* Z */ "AMW",
  };
  if (!regCountryAlpha2(a, b)) return false;
  for (const char *p = second[a - 'A']; *p; ++p)
    if (*p == b) return true;
  return false;
}

constexpr uint16_t countryAlpha2Word(uint8_t a, uint8_t b)
{
  return uint16_t(uint16_t(a) | (uint16_t(b) << 8));
}

inline uint32_t wmiBuildSetCurrentCountry(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint16_t country)
{
  wmiBegin(w, buffer, capacity, kWmiCmdSetCurrentCountry);
  uint8_t *fixed = wmiStruct(w, kWmiTagSetCurrentCountry, 2);
  wmiPut(fixed, 0, kWmiPdevIdSoc);   // the single-pdev WCN7850 uses pdev 0
  wmiPut(fixed, 1, country);
  return wmiEnd(w);
}

enum class CountrySetResult { Pending, Applied, Invalid, Unavailable, Busy, Rejected, Timeout, Cancelled, Transport };

struct RegulatorySnapshot {
  struct Channel {
    uint16_t frequency = 0;
    bool passive = false, radar = false, indoor = false;
    uint32_t maxBwMhz = 0;   // wifi-gap: the domain's bandwidth at this channel (WifiAssoc.h regMaxBwMerged, the AUTO-BW reading)
  };
  uint64_t revision = 0;
  char country[3] = {'X', 'X', 0};
  bool valid = false;
  uint32_t count = 0;
  Channel channels[kWmiChanListMax];

  bool changedSince(uint64_t notified) const { return revision != notified; }
};

// The worker's generation token is attached to its WMI transport. The owner
// serializes publications, invalidation and readers with one lock.
class RegulatoryPublication {
  uint64_t lastGeneration = 0, activeGeneration = 0;
  RegulatorySnapshot current;
  uint16_t desired = 0, replay = 0, pending = 0;
  uint64_t deadline = 0;
  // The ioctl owns the receipt until completion and always waits without the publication lock.
  CountrySetResult *receipt = nullptr;
  bool sent = false, hostControlled = false, uncertain = false;
  uint32_t ambiguous[26] = {};

  void finish(CountrySetResult result)
  {
    if (sent && (result == CountrySetResult::Timeout || result == CountrySetResult::Cancelled)) {
      ambiguous[uint8_t(pending) - 'A'] |= 1u << (uint8_t(pending >> 8) - 'A');
      uncertain = true;
    }
    if (pending == replay && result != CountrySetResult::Cancelled) replay = 0;
    if (receipt) *receipt = result;
    receipt = nullptr;
    pending = 0;
    deadline = 0;
    sent = false;
  }

  void queue(uint16_t country, uint64_t now, CountrySetResult *result)
  {
    if (hostControlled && !uncertain && current.valid &&
        country == countryAlpha2Word(uint8_t(current.country[0]), uint8_t(current.country[1]))) {
      desired = country;
      if (country == replay) replay = 0;
      if (result) *result = CountrySetResult::Applied;
      return;
    }
    pending = country;
    deadline = now + kCountrySetTimeoutMs;
    receipt = result;
    if (result) *result = CountrySetResult::Pending;
  }

public:
  uint64_t begin()
  {
    invalidate();
    return activeGeneration = ++lastGeneration;
  }

  void invalidate()
  {
    interruptCountry();
    activeGeneration = 0;
    hostControlled = uncertain = false;
    for (auto &row : ambiguous) row = 0;
    if (current.valid) {
      const uint64_t revision = current.revision + 1;
      renew(current);
      current.revision = revision;
    }
  }

  void interruptCountry()
  {
    if (!pending) return;
    replay = pending;
    finish(CountrySetResult::Cancelled);
  }

  void expireCountry(uint64_t now)
  {
    if (pending && now >= deadline) finish(CountrySetResult::Timeout);
  }

  void requestCountry(uint16_t country, uint64_t now, CountrySetResult &result)
  {
    const uint8_t a = uint8_t(country), b = uint8_t(country >> 8);
    if (!isoCountryAlpha2(a, b)) {
      result = CountrySetResult::Invalid;
      return;
    }
    if (!activeGeneration) {
      result = CountrySetResult::Unavailable;
      return;
    }
    expireCountry(now);
    // With no command cookie a late response to an ambiguous send could satisfy
    // a same-country retry. Only a fresh firmware instance clears this fence.
    if (pending || (ambiguous[a - 'A'] & (1u << (b - 'A')))) {
      result = CountrySetResult::Busy;
      return;
    }
    replay = 0;
    queue(country, now, &result);
  }

  void replayCountry(uint64_t generation, uint64_t now)
  {
    if (!generation || generation != activeGeneration || pending) return;
    const uint16_t country = replay ? replay : desired;
    if (country) queue(country, now, nullptr);
  }

  template <class Send>
  bool countryTurn(uint64_t generation, uint64_t now, Send send)
  {
    if (!generation || generation != activeGeneration) return false;
    expireCountry(now);
    if (pending && !sent) {
      const int rc = send(pending);
      if (rc > 0) sent = hostControlled = true;
      if (rc < 0) finish(CountrySetResult::Transport);
    }
    return pending != 0;
  }

  // A validated event can change the link and Apple snapshots together. After
  // a host send, only an in-time response to the outstanding country can do so.
  bool acceptCountryEvent(uint64_t generation, const RegDomain &domain, uint64_t now)
  {
    if (!generation || generation != activeGeneration) return false;
    expireCountry(now);
    const uint16_t country = countryAlpha2Word(uint8_t(domain.alpha2[0]), uint8_t(domain.alpha2[1]));
    if (!sent || country != pending) return !domain.status && !hostControlled && country != pending;
    if (domain.status) {
      finish(CountrySetResult::Rejected);
      return false;
    }
    desired = country;
    uncertain = false;
    finish(CountrySetResult::Applied);
    return true;
  }

  bool update(uint64_t generation, const RegDomain &domain, const ChanList &list)
  {
    if (!generation || generation != activeGeneration) return false;
    const uint64_t revision = current.revision + 1;
    renew(current);
    current.revision = revision;
    current.valid = true;
    current.country[0] = domain.alpha2[0];
    current.country[1] = domain.alpha2[1];
    current.count = list.count;
    for (uint32_t i = 0; i < list.count; ++i) {
      const uint32_t frequency = list.entry[i].freq;
      RegChannel channel;
      regChannel(domain, frequency, channel, true);
      const uint32_t bw = regMaxBwMerged(domain, frequency);
      current.channels[i] = {uint16_t(frequency), channel.passive, channel.radar, channel.indoor, bw};
    }
    return true;
  }

  const RegulatorySnapshot &snapshot() const { return current; }
};

}  // namespace pianowifi

// A nonzero return holds the publication lock so a country notification can
// be posted in order with reset and WMI updates. Regular getters copy and release.
extern "C" int piano_wifi_assoc_regulatory_begin(pianowifi::RegulatorySnapshot *out);
extern "C" void piano_wifi_assoc_regulatory_end();
extern "C" bool piano_wifi_assoc_country_set_enabled();
extern "C" int piano_wifi_assoc_set_country(uint16_t country);
