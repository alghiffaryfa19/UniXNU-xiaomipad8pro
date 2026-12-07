// SPDX-License-Identifier: MIT
#include "attribution.h"
#include "ledger.h"
#include "../../../package/PianoA830/adreno830/NativeAdrenoABI.h"

#include <algorithm>
#include <cassert>
#include <fstream>
#include <limits>
#include <sstream>
#include <thread>
#include <vector>

using namespace ws_ledger;
static_assert(native_max_ibs == NativeAdrenoAbiMaxBuffers);
static_assert(chunk_count(0) == 0 && chunk_count(128) == 1 && chunk_count(129) == 2);
static_assert(chunk_count(UINT32_MAX) == 33554432);
static_assert(max_slots * slot_bytes == 2 * 1024 * 1024);

void test_ring() {
    Ring<4> ring;
    FileSlot slot;
    assert(!ring.pop(slot));
    for (unsigned cycle = 0; cycle < 40; ++cycle) {
        for (unsigned i = 0; i < 4; ++i) {
            assert(ring.push(make_record(cycle * 4 + i + 1, 1, Frame{})));
            if (i == 0) {
                assert(ring.pop(slot) && slot.sequence.get() == cycle * 5);
                assert(slot.record.scope.get() == cycle * 4 + 1);
                // The next slot still holds an earlier generation after wrap.
                assert(!ring.pop(slot));
            }
        }
        assert(ring.push(make_record(99, 1, Frame{})));
        assert(!ring.push(make_record(9999, 1, Frame{})));
        for (unsigned i = 1; i <= 4; ++i) {
            assert(ring.pop(slot) && slot.sequence.get() == cycle * 5 + i);
            assert(slot.record.scope.get() == (i == 4 ? 99 : cycle * 4 + i + 1));
        }
        assert(!ring.pop(slot));
    }
    assert(ring.dropped() == 40 && ring.accepted() == 200);
}

void test_concurrent_ring() {
    constexpr unsigned producers = 4, attempts = 10000;
    Ring<64> ring;
    std::atomic<unsigned> producers_done{0};
    std::array<std::thread, producers> writers;
    std::array<unsigned, producers> accepted{};
    for (unsigned i = 0; i < producers; ++i) {
        writers[i] = std::thread([&, i] {
            for (unsigned j = 0; j < attempts; ++j) {
                const auto id = i * attempts + j + 1;
                Frame frame{};
                frame.window = id;
                frame.end_ns = id * 2;
                accepted[i] += ring.push(make_record(id, id * 3, frame));
            }
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }

    std::array<bool, producers * attempts> seen{};
    FileSlot slot;
    std::uint64_t sequence = 0;
    const auto verify = [&] {
        assert(slot.sequence.get() == sequence++);
        const auto id = slot.record.scope.get();
        assert(id && id <= seen.size() && !seen[id - 1]);
        seen[id - 1] = true;
        assert(slot.record.uptime_ns.get() == id * 3);
        const auto frame = payload_as<Frame>(slot.record);
        assert(frame.window.get() == id && frame.end_ns.get() == id * 2);
    };
    while (producers_done.load(std::memory_order_acquire) != producers) {
        if (ring.pop(slot))
            verify();
        else
            std::this_thread::yield();
    }
    for (auto &writer : writers)
        writer.join();
    while (ring.pop(slot))
        verify();
    unsigned total = 0;
    for (auto count : accepted)
        total += count;
    assert(total == sequence && total == ring.accepted() && total + ring.dropped() == producers * attempts);
}

void test_attribution() {
    const auto wfi = effect(Effect::wfi);
    const auto clean = effect(Effect::ccu_color_clean);
    const auto invalidate = effect(Effect::ccu_color_invalidate);
    const auto blit = effect(Effect::blit_clean);
    const auto weak = effect(Effect::subpass_wait);
    const auto local = cause(Cause::explicit_local);
    const auto hazard = cause(Cause::resource_hazard);
    const auto split = cause(Cause::runtime_inline_split);
    const auto feedback = cause(Cause::feedback_begin);
    const auto unknown_cause = cause(Cause::unknown);

    Attribution global, renderpass, secondary, resumed;
    global.pending(clean | blit, hazard);
    global.ready(wfi, local);
    global.transition(blit, clean, wfi);
    renderpass.merge(global, 0, clean | wfi); // The baseline leaves pending BLIT behind.
    renderpass.merge(global, 0, wfi);         // Repeated handoffs do not multiply a cause.
    assert(renderpass.contributors(wfi) == local);
    assert(renderpass.contributors(blit) == unknown_cause);

    secondary.pending(wfi | blit, feedback);
    secondary.ready(invalidate | weak, split);
    secondary.transition(blit, wfi, invalidate | weak);
    renderpass.merge(secondary, 0, wfi | invalidate);
    const auto first = emission(1, 1, 0, Operation::wfi, Branch::coalesced, Condition::always,
                                renderpass.contributors(wfi), 1, 1);
    assert(first.encoded.get() == 1 && first.cause_mask.get() == (local | feedback));
    assert(renderpass.contributors(clean | invalidate) == (hazard | split));
    assert(renderpass.contributors(invalidate) == split);
    renderpass.transition(0, 0, clean);
    renderpass.merge(secondary, blit, wfi | invalidate); // Execute the secondary again.
    renderpass.transition(0, blit, all_effects);
    assert(renderpass.contributors(wfi) == feedback && renderpass.contributors(blit) == feedback);
    global.transition(0, 0, 0);
    global.merge(renderpass, 0, blit); // Only BLIT survives the return to the global cache.
    assert(global.contributors(blit) == feedback && global.contributors(wfi) == unknown_cause);

    resumed.pending(clean, split);
    resumed.merge(renderpass, 0, wfi | clean);
    resumed.transition(0, clean, wfi | clean);
    assert(resumed.contributors(clean) == (split | hazard));
    resumed.merge(secondary, 0, weak);
    resumed.remap_ready(Effect::subpass_wait, Effect::wfi);
    resumed.transition(0, 0, wfi);
    assert(resumed.contributors(wfi) == (feedback | split));
    const auto separate = emission(1, 1, 0, Operation::wfi, Branch::patch_0007, Condition::sysmem,
                                   cause(Cause::patch_0007), 1, 0);
    assert(separate.cause_mask.get() == cause(Cause::patch_0007) && separate.effective.get() == 0);

    resumed.reset(); // Begin a new recording on the same CB.
    resumed.ready(wfi, local);
    assert(resumed.contributors(wfi) == local);
    assert(resumed.contributors(clean) == unknown_cause);
    resumed.merge(Attribution{}, 0, wfi);
    assert(resumed.contributors(wfi) == (unknown_cause | local));
}

void test_fences() {
    FenceSequence fences(1);
    assert(fences.last() == (FenceKey{1, 0, 0}));
    assert(!fences.advance(0) && fences.advance(UINT32_MAX - 1));
    const auto before_wrap = fences.last();
    assert(fences.advance(UINT32_MAX) && fences.advance(1));
    const auto empty_reuses = fences.last();
    assert(empty_reuses == (FenceKey{1, 1, 1}));
    assert(!fences.advance(UINT32_MAX) && !fences.advance(1) && !fences.advance(0x80000001));
    assert(fences.last() == empty_reuses && before_wrap == (FenceKey{1, UINT32_MAX - 1, 0}));
    FenceSequence reopened(2);
    assert(reopened.advance(1) && reopened.last() != empty_reuses);
}

struct SimulatedSubmission {
    std::array<std::uint32_t, 6> pm4;
    std::array<unsigned, 130> ibs;
    std::array<unsigned, 3> boundaries;
    std::array<unsigned, 2> waits_and_signals;
    Storage storage;
    Tiling tiling;
    Ubwc ubwc;
    bool operator==(const SimulatedSubmission &) const = default;
};

template<bool Instrumented>
SimulatedSubmission simulate(Ring<4> *sink, unsigned &payloads) {
    // The simulated driver makes all rendering and submit decisions before the
    // diagnostic hook reads them.
    SimulatedSubmission result{{0x01, 0x02, 0x03, 0x44, 0x55, 0x66}, {}, {0, 128, 130}, {3, 4},
                               Storage::memoryless, Tiling::tiled, Ubwc::on};
    for (unsigned i = 0; i < result.ibs.size(); ++i)
        result.ibs[i] = 5 + i;
    record<Instrumented>(sink, [&] {
        ++payloads;
        AttachmentBacking backing_record{};
        backing_record.storage = static_cast<std::uint16_t>(result.storage);
        backing_record.tiling = static_cast<std::uint16_t>(result.tiling);
        backing_record.ubwc = static_cast<std::uint16_t>(result.ubwc);
        return make_record(1, 0, backing_record);
    });
    return result;
}

void test_dormant_and_cap() {
    Ring<4> ring;
    unsigned payloads = 0;
    const auto baseline = simulate<false>(&ring, payloads);
    assert(simulate<true>(nullptr, payloads) == baseline);
    assert(!payloads && !ring.accepted() && !ring.dropped());
    assert(simulate<true>(&ring, payloads) == baseline);
    assert(payloads == 1 && ring.accepted() == 1);

    std::ostringstream stream(std::ios::binary);
    Header header{};
    header.epoch = 1;
    header.process_generation = 1;
    CaptureWriter writer(stream, header, 1);
    assert(writer.drain(ring));
    for (unsigned i = 0; i < 4; ++i)
        assert(ring.push(make_record(i + 1, 2, Frame{})));
    assert(!ring.push(make_record(99, 2, Frame{})));
    assert(writer.finish(ring, 10, 2));
    assert(!writer.drain(ring) && !writer.finish(ring, 11));
    const auto bytes = stream.str();
    assert(bytes.size() == 2 * slot_bytes);
    std::array<char, sizeof(Header)> raw{};
    std::copy_n(bytes.data(), raw.size(), raw.data());
    const auto final_header = std::bit_cast<Header>(raw);
    assert(final_header.records.get() == 1 && final_header.attempted.get() == 6 && final_header.dropped.get() == 1);
    assert(final_header.omitted.get() == 4 && final_header.saturated.get() == 2);
    assert(final_header.flags.get() == (finalized | capped));
}

template<class E> constexpr auto number(E value) { return static_cast<std::underlying_type_t<E>>(value); }

class Fixture {
    Ring<256> ring_;
    CaptureWriter writer_;
    std::uint64_t frame_ = 0;
    std::uint64_t time_ = 0;

    static Header header() {
        Header result{};
        result.epoch = 17;
        result.process_generation = 4;
        result.begin_ns = 100;
        result.build_uuid[15] = 42;
        result.process_role = number(Role::mixed);
        result.features = frames | metal | vulkan | bridge | submit | native | barriers | emissions | feedback | backing | map_copy;
        return result;
    }

    template<class P> void put(const P &payload) {
        assert(record(&ring_, [&] { return make_record(frame_, time_, payload); }));
    }

    void begin(std::uint64_t window, std::uint64_t frame, unsigned jobs, unsigned width) {
        frame_ = window;
        time_ = 100 * window;
        put(Window{time_ + 90, window == 1 ? 1u : 2u, width, 720, 1, jobs, 1, 1, 1, 2});
        frame_ = frame;
        ++time_;
        put(Frame{window, time_ + 70, jobs, 1, 1, 1});
        ++time_;
    }

    void metal_recording(std::uint64_t id, Role role, Callsite site, unsigned attachments = 0) {
        put(MetalCb{id, id + 1000, time_, time_ + 1, time_ + 2, time_ + 10, 0,
                    number(role), number(Commit::ordinary), number(site), 1, 5, 1});
        put(MetalPass{id, id, 0, 1280, 720, 1, 1, attachments, 5});
    }

    void vk_recording(std::uint64_t id, std::uint64_t owner, Work role, unsigned attachments = 0) {
        const auto level = role == Work::secondary ? CbLevel::secondary : CbLevel::primary;
        put(VkCb{id, owner, owner + 1000, number(role), 1, number(level)});
        VkPass pass{};
        pass.id = pass.cb = id;
        pass.metal_pass = owner;
        pass.x = -2;
        pass.width = 1280;
        pass.height = 720;
        pass.layers = 1;
        pass.attachments = attachments;
        pass.mode = number(RenderMode::sysmem);
        pass.role = number(role);
        put(pass);
    }

    void attachments() {
        put(MetalAttachment{1, 10, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, number(Storage::memoryless), 1});
        put(MetalAttachment{1, 11, 0, 1, 0, 0, 0, 0, 0, 1, 1, 0, number(Storage::shared), 1});
        put(VkAttachment{1, 1, 10, 10, 0, 0, 44, 1, 0, 0, 1, 1, 0, 2, 0, 2, 0, 1, 0, 0, 0});
        put(VkAttachment{1, 2, 11, 11, 0, 1, 44, 1, 0, 0, 1, 1, 0, 0, 1, 0, 1, 0, 1, 0, 0});
        AttachmentBacking image{};
        image.image = image.view = image.texture = 10;
        image.storage = number(Storage::memoryless);
        image.kind = number(Backing::transient_stand_in);
        image.tiling = number(Tiling::tiled);
        image.ubwc = number(Ubwc::on);
        image.bo_tier = number(BoTier::legacy_large);
        image.create_flags = 8;
        image.view_formats = number(ViewFormats::explicit_list);
        image.formats_stored = 2;
        image.format_count = 2;
        image.formats[0] = 44;
        image.formats[1] = 50;
        put(image);
        image = {};
        image.image = image.view = image.texture = 11;
        image.storage = number(Storage::shared);
        image.kind = number(Backing::iosurface);
        image.tiling = number(Tiling::linear);
        image.ubwc = number(Ubwc::off);
        image.bo_tier = number(BoTier::host_import);
        image.view_formats = number(ViewFormats::absent);
        put(image);
    }

    void merged(std::uint64_t id, Role role, unsigned ibs, std::uint64_t queue, std::uint64_t epoch,
                unsigned infos = 1, SubmitBoundary boundary = SubmitBoundary::ordinary) {
        put(Submit{id, queue, epoch, number(role), ibs, infos, number(boundary)});
        for (unsigned i = 0; i < infos; ++i)
            put(SubmitInfo{id * 10 + i, id, id, id + 100, i, i, i + 1, 0});
    }

    void native_chunk(std::uint64_t id, unsigned index, unsigned ibs, Role role, NativeResult result,
                      FenceSequence &fences, std::uint32_t raw_fence = 0) {
        if (result == NativeResult::success)
            assert(fences.advance(raw_fence));
        const auto previous = fences.last();
        const auto key = result == NativeResult::success || result == NativeResult::empty ? previous : FenceKey{};
        ++time_;
        put(NativeChunk{id, previous.epoch, role == Role::window_server ? 1u : 2u, time_,
                        index, chunk_count(ibs), index * native_max_ibs,
                        std::min((index + 1) * native_max_ibs, ibs), key.value, key.wrap, number(result),
                        result == NativeResult::retry ? 1u : 2u, 0, number(role)});
    }

    void flushes() {
        const auto feedback_cause = cause(Cause::feedback_begin);
        const auto split = cause(Cause::runtime_inline_split);
        const auto patch = cause(Cause::patch_0007);
        const auto explicit_local = cause(Cause::explicit_local);
        Attribution state;
        const auto wfi = effect(Effect::wfi);
        const auto clean = effect(Effect::ccu_color_clean);
        const auto invalidate = effect(Effect::ccu_color_invalidate);
        state.pending(clean, feedback_cause);
        state.ready(wfi, split);
        state.ready(wfi | invalidate, explicit_local);
        state.transition(0, clean, all_effects);
        put(Barrier{1, 1, 1ull << 40, 1ull << 41, 3, 4, wfi, 0, split, 0, 1, 1});
        put(Barrier{1, 1, 1, 2, 3, 4, wfi | effect(Effect::wait_for_br), 0, feedback_cause, 1, 1, 0});
        put(emission(1, 1, 7, Operation::wfi, Branch::coalesced, Condition::always, state.contributors(wfi), 1, 1));
        put(emission(1, 1, 7, Operation::ccu_color_clean, Branch::ccu_prerequisite, Condition::always,
                     state.contributors(clean | invalidate), 1, 1));
        put(emission(1, 1, 7, Operation::uche_invalidate, Branch::coalesced, Condition::always, feedback_cause, 1, 1));
        put(emission(1, 1, 7, Operation::blit_clean, Branch::coalesced, Condition::always, feedback_cause, 1, 1));
        put(emission(1, 1, 7, Operation::wfi, Branch::coalesced, Condition::always, feedback_cause, 1, 1));
        put(emission(1, 1, 7, Operation::wfi, Branch::coalesced, Condition::always, split, 1, 1));
        put(emission(1, 1, 7, Operation::wait_for_br, Branch::br_patch, Condition::concurrent_binning, feedback_cause, 1, 0));
        put(emission(1, 1, 7, Operation::wait_reg_mem, Branch::br_patch, Condition::concurrent_binning, feedback_cause, 2, 0));
        for (auto op : {Operation::ccu_color_clean, Operation::ccu_depth_clean, Operation::uche_invalidate,
                        Operation::blit_clean, Operation::wait_for_mem_writes, Operation::wfi, Operation::wait_for_me})
            put(emission(1, 1, 7, op, Branch::patch_0007, Condition::sysmem, patch, 1, 1));
        put(PatchFeedback{1, 1, 1, number(FeedbackReason::dynamic_input), 2, 1, 1, 1});
    }

public:
    explicit Fixture(std::ostream &stream) : writer_(stream, header()) {}

    void write() {
        FenceSequence ws(1), ext(2);
        begin(1, 11, 2, 1280);
        metal_recording(1, Role::window_server, Callsite::ca_flush, 2);
        vk_recording(1, 1, Work::primary, 2);
        vk_recording(2, 1, Work::secondary);
        vk_recording(3, 1, Work::resumed);
        attachments();
        put(VkEdge{1, 1, 2, 0, number(Work::secondary)});
        put(VkEdge{2, 1, 2, 1, number(Work::secondary)});
        put(VkEdge{3, 1, 3, 2, number(Work::resumed)});
        merged(1, Role::window_server, 130, 1, 1, 2);
        put(IbRange{1, 1, 10, 0, 129, number(Work::primary)});
        put(IbRange{1, 3, 11, 129, 130, number(Work::resumed)});
        put(PassUse{1, 1, 1, 0, 7, 0, 1});
        put(PassUse{2, 1, 2, 1, 127, 0, 1});
        put(PassUse{3, 1, 2, 2, 128, 1, 1});
        put(PassUse{4, 1, 3, 0, 129, 0, 1});
        native_chunk(1, 0, 130, Role::window_server, NativeResult::success, ws, UINT32_MAX);
        native_chunk(1, 1, 130, Role::window_server, NativeResult::retry, ws);
        native_chunk(1, 1, 130, Role::window_server, NativeResult::success, ws, 1);
        merged(2, Role::window_server, 0, 1, 1);
        native_chunk(2, 0, 0, Role::window_server, NativeResult::empty, ws);
        single(3, 4, Role::external, ext, 7);
        ++time_;
        put(NativeRetire{1, 1, 1, 1, number(RetireResult::completed)});
        put(MapCopy{10, 11, 4096, number(MapCopyKind::shadow_copy), 1, 0, number(Backing::shadow), 0, 0, 32, 32, 0});
        flushes();

        begin(2, 22, 1, 3200);
        single(4, 5, Role::window_server, ws, 2);
        single(5, 6, Role::external, ext, 8);
        put(emission(4, 105, 0, Operation::cche_invalidate, Branch::coalesced, Condition::always,
                     cause(Cause::resource_hazard), 1, 1));
        put(emission(4, 105, 0, Operation::wfi, Branch::cche_wait, Condition::always,
                     cause(Cause::resource_hazard), 1, 1));
        assert(writer_.finish(ring_, 300));
    }

    void single(std::uint64_t submit_id, std::uint64_t id, Role role, FenceSequence &fences, std::uint32_t value) {
        const auto queue = role == Role::window_server ? 1u : 2u;
        metal_recording(id, role, role == Role::window_server ? Callsite::ca_flush_sync : Callsite::other);
        vk_recording(id, id, Work::primary);
        merged(submit_id, role, 1, queue, fences.last().epoch);
        put(IbRange{submit_id, id, submit_id * 10, 0, 1, number(Work::primary)});
        put(PassUse{id + 100, submit_id, id, 0, 0, 0, 1});
        native_chunk(submit_id, 0, 1, role, NativeResult::success, fences, value);
    }
};

int main(int argc, char **argv) {
    assert(argc == 2);
    test_ring();
    test_concurrent_ring();
    test_attribution();
    test_fences();
    test_dormant_and_cap();
    std::ofstream stream(argv[1], std::ios::binary);
    Fixture(stream).write();
}
