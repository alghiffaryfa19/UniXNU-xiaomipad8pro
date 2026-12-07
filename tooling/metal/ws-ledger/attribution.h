// SPDX-License-Identifier: MIT
#pragma once

#include "schema.h"

namespace ws_ledger {

// Map driver effects to these diagnostic bits. The caller supplies the masks
// from the baseline decision at each hook. This state never drives emission.
enum class Effect : unsigned {
    ccu_color_clean, ccu_color_invalidate, ccu_depth_clean, ccu_depth_invalidate,
    uche_clean, uche_invalidate, blit_clean, descriptor_invalidate, cche_invalidate,
    wfi, wait_for_mem_writes, wait_for_me, wait_for_br, gmem_invalidate, subpass_wait,
    count,
};
using Effects = std::uint64_t;
using Causes = std::uint32_t;
constexpr Effects effect(Effect value) { return Effects{1} << static_cast<unsigned>(value); }
inline constexpr Effects all_effects = effect(Effect::count) - 1;

class Attribution {
    static constexpr auto size = static_cast<unsigned>(Effect::count);
    using State = std::array<Causes, size>;
    State pending_{}, ready_{};

    static constexpr Causes known_or_unknown(Causes causes) {
        if (!causes || (causes & ~all_causes))
            causes = (causes & all_causes) | cause(Cause::unknown);
        return causes;
    }

    static constexpr void add(State &state, Effects mask, Causes causes) {
        for (unsigned i = 0; i < size; ++i)
            if (mask & (Effects{1} << i))
                state[i] |= causes;
    }

    static constexpr void merge_state(State &dst, const State &src, Effects mask) {
        for (unsigned i = 0; i < size; ++i)
            if (mask & (Effects{1} << i))
                dst[i] |= known_or_unknown(src[i]);
    }

public:
    constexpr void reset() { *this = {}; }
    constexpr void pending(Effects mask, Causes causes) { add(pending_, mask, known_or_unknown(causes)); }
    constexpr void ready(Effects mask, Causes causes) { add(ready_, mask, known_or_unknown(causes)); }

    // Retention and promotion are independent. Some baseline transitions keep a
    // pending bit after promoting it, and some retire already-ready bits.
    constexpr void transition(Effects keep_pending, Effects promote, Effects keep_ready) {
        for (unsigned i = 0; i < size; ++i) {
            const auto bit = Effects{1} << i;
            ready_[i] = (keep_ready & bit ? ready_[i] : 0) |
                        (promote & bit ? known_or_unknown(pending_[i]) : 0);
            if (!(keep_pending & bit))
                pending_[i] = 0;
        }
    }

    // Use for renderpass/global handoffs, secondary execution and S/R. Apply
    // destination retention first. Transfer only bits contributed by the source
    // that the baseline actually carries across. The source can be reused.
    constexpr void merge(const Attribution &source, Effects pending_bits, Effects ready_bits) {
        merge_state(pending_, source.pending_, pending_bits);
        merge_state(ready_, source.ready_, ready_bits);
    }

    // Use when the baseline subsumes/translates a weak effect into a stronger
    // branch. Retire the source with transition() when its baseline bit clears.
    constexpr void remap_ready(Effect from, Effect to) {
        ready(effect(to), ready_[static_cast<unsigned>(from)]);
    }

    // Call once at an actual operation. For an implicit CCU clean include the
    // selected invalidate and any independent clean contributors. The caller
    // supplies only the baseline effects that participate in this branch.
    constexpr Causes contributors(Effects selected) const {
        Causes result = 0;
        for (unsigned i = 0; i < size; ++i)
            if (selected & (Effects{1} << i))
                result |= known_or_unknown(ready_[i]);
        return known_or_unknown(result);
    }
};

constexpr Emission emission(std::uint64_t submit, std::uint64_t pass_use, std::uint32_t ib,
                            Operation operation, Branch branch, Condition condition,
                            Causes contributors, std::uint32_t encoded, std::uint32_t effective) {
    return {submit, pass_use, ib, contributors, static_cast<std::uint16_t>(operation),
            static_cast<std::uint16_t>(branch), static_cast<std::uint32_t>(condition), encoded, effective};
}

} // namespace ws_ledger
