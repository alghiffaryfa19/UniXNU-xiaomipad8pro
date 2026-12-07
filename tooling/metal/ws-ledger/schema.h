// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace ws_ledger {

// Byte-aligned little-endian fields give the file a fixed layout even on a big-endian host.
template<class T> struct Little {
    static_assert(std::is_integral_v<T>);
    std::array<std::uint8_t, sizeof(T)> bytes{};

    constexpr Little() = default;
    constexpr Little(T value) {
        auto bits = std::bit_cast<std::make_unsigned_t<T>>(value);
        for (auto &byte : bytes) {
            byte = static_cast<std::uint8_t>(bits);
            bits >>= 8;
        }
    }
    constexpr T get() const {
        std::make_unsigned_t<T> bits = 0;
        for (std::size_t i = bytes.size(); i > 0; --i)
            bits = static_cast<std::make_unsigned_t<T>>((bits << 8) | bytes[i - 1]);
        return std::bit_cast<T>(bits);
    }
};

using U16 = Little<std::uint16_t>;
using U32 = Little<std::uint32_t>;
using I32 = Little<std::int32_t>;
using U64 = Little<std::uint64_t>;
inline constexpr std::array<char, 8> magic{'W', 'S', 'L', 'E', 'D', 'G', 'E', 'R'};
inline constexpr std::uint16_t version = 1;
inline constexpr std::size_t slot_bytes = 128;
inline constexpr std::size_t max_slots = 16384;
inline constexpr std::size_t phase_bytes = 8 * 1024 * 1024;
inline constexpr std::uint32_t native_max_ibs = 128;
inline constexpr std::uint32_t unknown_count = UINT32_MAX;

enum HeaderFlag : std::uint16_t { finalized = 1, capped = 2 };
enum Feature : std::uint64_t {
    frames = 1, metal = 2, vulkan = 4, bridge = 8, submit = 16, native = 32,
    barriers = 64, emissions = 128, feedback = 256, backing = 512,
    slice_fence = 1024, map_copy = 2048,
};
enum RecordFlag : std::uint16_t { crossing = 1, unknown = 2, truncated = 4 };
enum class Role : std::uint32_t { unknown, window_server, external, mixed };
enum class Commit : std::uint32_t { unknown, ordinary, wait_until_submitted };
enum class Callsite : std::uint32_t { unknown, ca_flush, ca_flush_sync, ca_intermediate_flush, other };
enum class Work : std::uint32_t { unknown, primary, secondary, suspended, resumed, barrier, finale };
enum class CbLevel : std::uint32_t { unknown, primary, secondary };
enum class SubmitBoundary : std::uint32_t { unknown, ordinary, signal, host_step, other };
enum class NativeResult : std::uint32_t { success, empty, retry, failure };
enum class RetireResult : std::uint32_t { unknown, completed, reset, failure };
enum class Condition : std::uint32_t { always, sysmem, gmem, binning, concurrent_binning, unknown };
enum class Branch : std::uint16_t {
    coalesced, ccu_prerequisite, cche_wait, br_patch, patch_0007, standalone, native_prologue, native_epilogue,
};
enum class Operation : std::uint16_t {
    ccu_color_clean, ccu_color_invalidate, ccu_depth_clean, ccu_depth_invalidate,
    uche_clean, uche_invalidate, blit_clean, descriptor_invalidate, cche_invalidate,
    wfi, wait_for_mem_writes, wait_for_me, wait_for_br, wait_reg_mem, subpass_fence,
    subpass_slice_fence, label, count,
};
enum class Cause : std::uint32_t {
    unknown, feedback_begin, feedback_next, feedback_dynamic, explicit_local, external_dependency,
    implicit_dependency, resource_hazard, runtime_inline_split, runtime_other_split, copy_boundary,
    cb_init, mode_change, epilogue, patch_0007, broad_unclassified, debug, native_prologue, native_epilogue,
    count,
};
constexpr std::uint32_t cause(Cause value) {
    return std::uint32_t{1} << static_cast<unsigned>(value);
}
inline constexpr std::uint32_t all_causes = cause(Cause::count) - 1;
inline constexpr std::uint32_t pass_feedback_causes =
    cause(Cause::feedback_begin) | cause(Cause::feedback_next) | cause(Cause::feedback_dynamic);
enum class FeedbackReason : std::uint32_t {
    unknown, classic_input, dynamic_input, forced_subpass, forced_raster_order, forced_pipeline,
};
enum class Storage : std::uint16_t { unknown, shared, managed, private_, memoryless };
enum class Backing : std::uint16_t { unknown, host, iosurface, private_, transient_stand_in, shadow };
enum class Tiling : std::uint16_t { unknown, linear, tiled };
enum class Ubwc : std::uint16_t { unknown, off, on };
enum class BoTier : std::uint16_t { unknown, legacy_small, legacy_large, contiguous, gpu_private, host_import, scanout_import };
enum class ViewFormats : std::uint16_t { unknown, absent, empty, explicit_list, truncated };
enum class RenderMode : std::uint32_t { unknown, sysmem, gmem };
enum class MapCopyKind : std::uint32_t { map, unmap, tlbi, sync, alias_refusal, shadow_copy, stand_in_copy };

struct Header {
    std::array<char, 8> signature = magic;
    U16 schema = version, header_size = slot_bytes, record_size = slot_bytes, flags;
    std::array<std::uint8_t, 16> build_uuid{};
    U64 epoch, process_generation, begin_ns, end_ns, features;
    U64 records, attempted, dropped, omitted, saturated;
    U32 process_role, arm;
    U64 reserved;
};
static_assert(sizeof(Header) == slot_bytes);

enum class Type : std::uint16_t {
    window = 1, frame, metal_cb, metal_pass, metal_attachment, vk_cb, vk_edge, vk_pass,
    vk_attachment, attachment_backing, barrier, emission, patch_feedback, submit,
    submit_info, ib_range, pass_use, native_chunk, map_copy, native_retire,
};

struct Window {
    static constexpr Type type = Type::window;
    U64 end_ns;
    U32 scene, width, height, expected_frames, expected_ws_jobs, expected_external_jobs;
    U32 app_completions, flips, vsyncs;
};
struct Frame {
    static constexpr Type type = Type::frame;
    U64 window, end_ns;
    U32 expected_ws_jobs, expected_external_jobs, app_completions, flips;
};
struct MetalCb {
    static constexpr Type type = Type::metal_cb;
    U64 id, runtime_id, created_ns, committed_ns, scheduled_ns, completed_ns, present_call_ns;
    U32 role, commit, callsite, pass_count, draws, outcome;
};
struct MetalPass {
    static constexpr Type type = Type::metal_pass;
    U64 id, cb;
    U32 ordinal, width, height, samples, layers, attachments, draws;
};
struct MetalAttachment {
    static constexpr Type type = Type::metal_attachment;
    U64 pass, texture, resolve_texture;
    U32 slot, mip, layer, resolve_mip, resolve_layer;
    U16 load, store, final_store, resolve, storage, aspects;
};
struct VkCb {
    static constexpr Type type = Type::vk_cb;
    U64 id, metal_cb, runtime_id;
    U32 role, pass_count, level;
};
struct VkEdge {
    static constexpr Type type = Type::vk_edge;
    U64 id, parent, child;
    U32 ordinal, role;
};
struct VkPass {
    static constexpr Type type = Type::vk_pass;
    U64 id, cb, metal_pass, framebuffer;
    U32 ordinal, subpass, instance;
    I32 x, y;
    U32 width, height, layers, view_mask, attachments;
    U32 declared_mode, mode, mode_reason, role, draws, fetches;
};
struct VkAttachment {
    static constexpr Type type = Type::vk_attachment;
    U64 pass, attachment, view, image, resolve_view;
    U32 slot, format, aspect, mip, layer, layers, samples, resolve_mode;
    U16 declared_load, declared_store, effective_load, effective_store;
    U32 clears, stores, resolves, copies;
};
struct AttachmentBacking {
    static constexpr Type type = Type::attachment_backing;
    U64 image, view, texture, parent;
    U32 create_flags, format_count;
    U16 plane, storage, kind, tiling, ubwc, bo_tier, view_formats, formats_stored;
    std::array<U32, 8> formats{};
};
struct Barrier {
    static constexpr Type type = Type::barrier;
    U64 cb, pass, src_stages, dst_stages, src_access, dst_access, requested_effects;
    U32 subpass, cause_mask, dependency_flags, count, runtime_reason;
};
struct Emission {
    static constexpr Type type = Type::emission;
    U64 submit, pass_use;
    U32 ib, cause_mask;
    U16 operation, branch;
    U32 condition, encoded, effective;
};
struct PatchFeedback {
    static constexpr Type type = Type::patch_feedback;
    U64 pass, pass_use, submit;
    U32 reason, qualifying_draws, suppressed_draws, encoded_blocks, effective_blocks;
};
struct Submit {
    static constexpr Type type = Type::submit;
    U64 id, queue, client_epoch;
    U32 role, ib_count, info_count, boundary;
};
struct SubmitInfo {
    static constexpr Type type = Type::submit_info;
    U64 id, submit, call, runtime_batch;
    U32 index, waits, signals, flags;
};
struct IbRange {
    static constexpr Type type = Type::ib_range;
    U64 submit, cb, info;
    U32 begin, end, role;
};
struct PassUse {
    static constexpr Type type = Type::pass_use;
    U64 id, submit, pass, edge;
    U32 ib, execution, multiplicity;
};
struct NativeChunk {
    static constexpr Type type = Type::native_chunk;
    U64 submit, client_epoch, queue, submit_ns;
    U32 index, total, ib_begin, ib_end, fence, fence_wrap, result, attempt, context_reset, role;
};
struct MapCopy {
    static constexpr Type type = Type::map_copy;
    U64 image, src_image, bytes;
    U32 kind, count, policy, backing, x, y, width, height, scope;
};
struct NativeRetire {
    static constexpr Type type = Type::native_retire;
    U64 client_epoch, queue;
    U32 fence, fence_wrap, result;
};

struct Record {
    U16 type, flags;
    U32 reserved;
    U64 scope, uptime_ns;
    std::array<std::uint8_t, 96> payload{};
};
static_assert(sizeof(Record) == 120);
struct FileSlot {
    U64 sequence;
    Record record;
};
static_assert(sizeof(FileSlot) == slot_bytes);

template<class P>
constexpr Record make_record(std::uint64_t scope, std::uint64_t uptime_ns, const P &payload,
                             std::uint16_t flags = 0) {
    static_assert(sizeof(P) <= sizeof(Record::payload) && alignof(P) == 1);
    Record result{static_cast<std::uint16_t>(P::type), flags, 0, scope, uptime_ns, {}};
    const auto bytes = std::bit_cast<std::array<std::uint8_t, sizeof(P)>>(payload);
    for (std::size_t i = 0; i < bytes.size(); ++i)
        result.payload[i] = bytes[i];
    return result;
}

template<class P>
constexpr P payload_as(const Record &record) {
    std::array<std::uint8_t, sizeof(P)> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = record.payload[i];
    return std::bit_cast<P>(bytes);
}

} // namespace ws_ledger
