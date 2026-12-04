// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h"

namespace adspicc {

// MiCode piano-w-oss, qcom_q6v5{,_pas}.c and sun.c. The live DTS gives
// rproc_ddr = MASTER_LPASS_PROC -> SLAVE_EBI1 and crypto_ddr = MASTER_CRYPTO -> SLAVE_EBI1.
// Both paths ask for UINT_MAX kB/s average and peak. No Low SVS override or PERF_MODE tag is set.
// ACV has no enable mask in sun.c and needs PERF_MODE, so these requests contribute zero to ACV.
constexpr uint32_t kBootBandwidth = UINT32_MAX;
struct PathBcm {
    const char *name;
    uint8_t busWidth, channels, paths;
};
constexpr PathBcm kPathBcms[] = {
    {"LP0", 16, 1, 1}, // rproc_ddr: LPASS LPIAON
    {"CE0",  8, 1, 1}, // crypto_ddr: crypto master
    {"SN3", 16, 1, 1}, // crypto_ddr: Aggre2 -> system NoC
    {"SN0", 16, 1, 1}, // crypto_ddr: system NoC -> GEM NoC
    {"SH1",  0, 0, 1}, // crypto_ddr: GEM NoC master, enable_mask = BIT(0)
    {"SH0", 16, 4, 2}, // both: LLCC
    {"MC0",  4, 4, 2}, // both: EBI
};
constexpr unsigned kCount = sizeof kPathBcms / sizeof kPathBcms[0];

inline uint64_t bcmDivide(uint64_t value, uint32_t divisor)
{
    return value && value < divisor ? 1 : value / divisor;
}

inline uint32_t field(uint64_t kbps, uint16_t width, uint32_t unit, uint32_t divisor)
{
    const uint64_t vote = bcmDivide(bcmDivide(kbps * width, divisor) * 1000, unit);
    return vote > Sm8750RpmhBcmVoteMask ? uint32_t(Sm8750RpmhBcmVoteMask) : uint32_t(vote);
}

struct Vote {
    Sm8750RpmhRequest request{};
    const char *names[kCount]{};
    uint32_t maskVotes = 0;
};

inline int build(const Sm8750CmdDb &db, Vote &vote)
{
    struct Entry { const char *name; Sm8750RpmhCmd cmd; uint8_t vcd; bool mask; };
    Entry entries[kCount]{};
    for (unsigned i = 0; i < kCount; ++i) {
        const auto &bcm = kPathBcms[i];
        Entry entry{bcm.name, {}, 0, bcm.busWidth == 0};
        uint32_t unit = 0;
        uint16_t width = 0;
        const int rc = Sm8750CmdDbBcm(&db, bcm.name, &entry.cmd.addr, &unit, &width, &entry.vcd);
        if (rc) return rc;
        if (!entry.mask && (!unit || !width)) return Sm8750RpmhCorrupt;
        for (unsigned j = 0; j < i; ++j)
            if (entries[j].cmd.addr == entry.cmd.addr) return Sm8750RpmhCorrupt;

        const uint32_t x = entry.mask ? 0 : field(uint64_t(kBootBandwidth) * bcm.paths, width, unit, bcm.busWidth * bcm.channels);
        const uint32_t y = entry.mask ? 1 : field(kBootBandwidth, width, unit, bcm.busWidth);
        entry.cmd.data = Sm8750BcmCommand(0, 1, x, y);

        // Each VCD is committed on its final command. Keep equal VCDs in path order.
        unsigned at = i;
        while (at && entries[at - 1].vcd > entry.vcd) {
            entries[at] = entries[at - 1];
            --at;
        }
        entries[at] = entry;
    }

    vote = {};
    vote.request.count = kCount;
    for (unsigned i = 0; i < kCount; ++i) {
        const bool commit = i + 1 == kCount || entries[i].vcd != entries[i + 1].vcd;
        vote.request.cmd[i] = entries[i].cmd;
        if (commit) {
            vote.request.cmd[i].data |= 1u << 30;
            vote.request.wait_mask |= 1u << i;
        }
        if (entries[i].mask) vote.maskVotes |= 1u << i;
        vote.names[i] = entries[i].name;
    }
    return Sm8750RpmhOk;
}
} // namespace adspicc
