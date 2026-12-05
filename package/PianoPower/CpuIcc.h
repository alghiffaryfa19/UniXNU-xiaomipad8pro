// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h"

namespace cpuicc {

// SM8750 sm8750.dtsi, both qcom,sm8750-cpu-bwmon nodes: active-only
// MASTER_APPSS_PROC -> SLAVE_EBI1. Use opp-6 and opp-10 from their shared
// cpu_bwmon_opp_table. Zero withdraws this client from the shared voter.
constexpr uint32_t kPeakKBps[] = {0, 10944000, 19046400};
constexpr uint64_t kDownHoldNs = 960000000ull;

class Demand {
 public:
  uint32_t peak() const { return kPeakKBps[tier_]; }

  uint32_t update(uint64_t now, bool allowed, bool sampled, int32_t busiest, uint32_t total, bool boost)
  {
    if (!allowed || (sampled && busiest < 0)) {
      reset();
      return 0;
    }
    if (sampled)
      measured_ = busiest >= 500 || total >= 3000 ? 2 : busiest >= 200 || total >= 1500 ? 1 : 0;
    const unsigned next = boost ? 2 : measured_;
    if (next >= tier_) {
      tier_ = next;
      lowering_ = false;
    } else if (!lowering_ || now < downSince_) {
      lowering_ = true;
      downSince_ = now;
    } else if (now - downSince_ >= kDownHoldNs) {
      tier_ = next;
      lowering_ = false;
    }
    return peak();
  }

  void reset() { *this = {}; }

 private:
  unsigned tier_ = 0, measured_ = 0;
  uint64_t downSince_ = 0;
  bool lowering_ = false;
};

// Linux sm8750.c: chm_apps belongs to SH1, qns_llcc to SH0, and ebi to
// MC0 + ACV. Node bus widths are 16 and 4 for LLCC and EBI respectively.
// The bwmon OPPs are peak-only. Linux's SH1 and ACV are BIT(0) enables
// for any nonzero demand. Keepalive comes from the underlying voter.
struct Resource {
  const char *name;
  uint8_t busWidth;
  uint32_t addr = 0, unit = 0;
  uint16_t width = 0;
  uint8_t vcd = 0;
};

struct Path {
  static constexpr unsigned kCount = 4;
  Resource resources[kCount] = {};

  int discover(const Sm8750CmdDb &db)
  {
    constexpr Resource nodes[kCount] = {{"SH1", 0}, {"SH0", 16}, {"MC0", 4}, {"ACV", 0}};
    Path found;
    for (unsigned i = 0; i < kCount; ++i) {
      Resource entry = nodes[i];
      const int rc = Sm8750CmdDbBcm(&db, entry.name, &entry.addr, &entry.unit, &entry.width, &entry.vcd);
      if (rc) return rc;
      if (entry.busWidth && (!entry.unit || !entry.width)) return Sm8750RpmhCorrupt;
      for (unsigned j = 0; j < i; ++j)
        if (found.resources[j].addr == entry.addr) return Sm8750RpmhCorrupt;
      unsigned at = i;
      while (at && found.resources[at - 1].vcd > entry.vcd) {
        found.resources[at] = found.resources[at - 1];
        --at;
      }
      found.resources[at] = entry;
    }
    *this = found;
    return 0;
  }

  Sm8750RpmhRequest request(uint32_t peak, uint32_t &maskVotes) const
  {
    Sm8750RpmhRequest out{};
    maskVotes = 0;
    if (!peak) return out;
    out.count = kCount;
    for (unsigned i = 0; i < out.count; ++i) {
      const Resource &bcm = resources[i];
      const bool commit = i + 1 == out.count || bcm.vcd != resources[i + 1].vcd;
      const uint32_t field = bcm.busWidth ? Sm8750BcmPeakField(peak, bcm.width, bcm.busWidth, bcm.unit) : 1u;
      out.cmd[i] = {bcm.addr, Sm8750BcmCommand(commit, 1, 0, field)};
      if (!bcm.busWidth) maskVotes |= 1u << i;
      if (commit) out.wait_mask |= 1u << i;
    }
    return out;
  }
};

}  // namespace cpuicc
