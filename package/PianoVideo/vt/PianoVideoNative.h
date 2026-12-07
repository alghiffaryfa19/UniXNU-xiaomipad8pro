// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Private kernel boundary, not a user ABI. The descriptor and CPU view name the
// same V4 arena ledger entry; neither the CPU pointer nor the IOVA is a PA.
#pragma once
#include <stdint.h>
#include "../VideoTiming.h"
class IOMemoryDescriptor;
namespace pianovideo { namespace codec { struct Config; } namespace enc { struct Settings; } namespace native {
struct Layout {
  uint32_t width = 320, height = 240, stride = 384, scanlines = 256;
  uint32_t codedWidth = 320, codedHeight = 240, cropLeft = 0, cropTop = 0;
  uint32_t yOffset = 0, uvOffset = 98304, bytes = 147456;
  uint32_t codec = 0x61766331; // avc1 or hvc1
  uint32_t format = 0x34323076, bitdepth = 8; // 420v, linear NV12
};
struct Frame {
  IOMemoryDescriptor *memory = nullptr; // retained until frameRelease
  const volatile uint8_t *cpu = nullptr; // borrowed CPU mapping, valid until release
  uint32_t length = 0, iova = 0;
  uint64_t token = 0, fbdUs = 0;
  uint32_t index = ~0u;
  bool noOutput = false; // firmware NOSHOW with its RAW loan, or an attributed corrupt drop (memory=nullptr: no loan)
  bool deviceMemory = false; // the CPU view may require naturally aligned loads
  bool direct = false; // the picture is already in the destination armed for it: nothing to copy
  Layout layout;
};
} }
extern "C" {
bool piano_video_native_ready(void);
bool piano_video_native_wide_hevc(void);
// The wide reservation and machdep.piano_video_avc_wide: AVC to 4096x2160 level 5.2 (AVC-4K.md).
bool piano_video_native_wide_avc(void);
// Row 66 v4: how many decoder sessions the native layer hosts at once (2 with the wide reservation: two leases, two 454 MiB
// arenas and HFI response dispatch by session id; 1 with the narrow 256 MiB fallback). The VT host's +dec gate asks before it
// admits a client's second decoder; a third, or a second without the wide reservation, keeps the loud refusal.
unsigned piano_video_native_session_limit(void);
// Reserve one decoder lease without powering it. Native session IDs are fresh and distinct across both slots.
int piano_video_native_open(uint32_t *session);
// Metadata-only control path, before a successful VT StartSession reply. Opens
// HFI and starts input, with no AU or output. Close also handles zero input.
int piano_video_native_prepare(uint32_t session, const pianovideo::codec::Config *format, bool webKit);
// Worker-only. First submit requires an IDR and completes PSC/output setup;
// subsequent submissions return 1 for input back-pressure, without mutation.
int piano_video_native_submit(uint32_t session, const uint8_t *bytes, uint32_t size, uint64_t token,
                              const pianovideo::codec::Config *format, pianovideo::timing::Submission timing);
// A null frame pumps without taking another completion. Always pump HFI, including while the guest owes Dbuf/Demt. 0=picture or no-output completion
// (noOutput with memory=nullptr is an attributed corrupt drop: emit, never frame_release), 1=none.
int piano_video_native_poll(uint32_t session, pianovideo::native::Frame *frame);
int piano_video_native_frame_release(uint32_t session, pianovideo::native::Frame *frame);
// Direct output (piano-video-direct, VideoDirect.h). The mode is latched per session at prepare.
// direct_plan: 0 when a destination with this layout can take the picture in place (*offset = plane 0, *bytes = the whole
// 4 KiB frames under the RAW slot), 1 when it must be copied. Sizes are the surface's allocation and its two planes.
// output_arm: worker-only, once after each successful submit. memory (its first byte = plane 0, length = *bytes) is
// retained, wired and installed under a RAW slot; nullptr or a refused memory arms the arena slot. 0 = the picture will be
// written in place (Frame::direct), 1 = arena slot (copy or no output), negative = session error.
bool piano_video_native_direct(uint32_t session);
int piano_video_native_direct_plan(uint32_t session, uint64_t size, const uint64_t offset[2], const uint64_t stride[2],
                                   uint64_t *planeOffset, uint64_t *bytes);
int piano_video_native_output_arm(uint32_t session, uint64_t token, IOMemoryDescriptor *memory, uint32_t surfaceID);
void piano_video_native_cancel(uint32_t session);
int piano_video_native_drain(uint32_t session);
// 1=ACK+LAST and inputs returned, 0=pending, negative=error. Explicit no-output
// tokens are returned individually only after the ACK/LAST fence.
int piano_video_native_drain_status(uint32_t session, uint64_t *noOutputToken);
// Always attempts STOP/CLOSE and PAS/routes/TLB teardown. On unconfirmed quiesce
// all DMA and dependencies remain retained and subsequent opens are refused.
// If requested, dmaStopped is true only after a confirmed CLOSE (or no native owner).
// It is independent of whether restoring the SMMU mappings also succeeded.
int piano_video_native_close(uint32_t session, bool *dmaStopped = nullptr);
bool piano_video_native_encoder_enabled(void);
bool piano_video_native_encoder_hevc_enabled(void);
// Worker-only after reserve. Submit/take use 1 for backpressure/no output.
// Drain status uses 1 for ACK+LAST+RAW returns, 0 for pending.
int piano_video_native_encoder_reserve(uint32_t codec, uint32_t *session);
// The dimensions are esta's; the kernel re-closes the geometry and its arena envelope.
int piano_video_native_encoder_prepare(uint32_t session, const pianovideo::enc::Settings *settings, uint32_t width, uint32_t height);
int piano_video_native_encoder_submit(uint32_t session, const uint8_t *raw, uint32_t size, uint64_t timestamp, bool forceKeyFrame);
int piano_video_native_encoder_poll(uint32_t session);
int piano_video_native_encoder_take(uint32_t session, uint8_t *out, uint32_t cap, uint32_t *size, uint64_t *timestamp);
int piano_video_native_encoder_drain(uint32_t session);
int piano_video_native_encoder_drain_status(uint32_t session);
int piano_video_native_encoder_resume(uint32_t session);
int piano_video_native_encoder_close(uint32_t session);
// The waiters' wake word (VideoIrq.h's contract, K11 #32): arm before a pump, wait after it. The IRIS A2H handler
// and the wire paths (piano_video_native_wake) end a wait early; the bound is the caller's. With the line not live
// (storm guard, misses, piano-video-irq=0) the wait is exactly the old one-millisecond poll.
uint32_t piano_video_native_arm(void);
bool piano_video_native_wait(uint32_t seen, uint32_t ms, bool awaitingHfi);
void piano_video_native_wake(void);
}
