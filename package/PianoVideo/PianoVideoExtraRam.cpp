// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// RAM16G R3 (docs/extra-ram.md): PianoVideo's extra-RAM pool (use 3, video) and its report machdep.piano_extra_ram_video. Apart from
// PianoVideo.cpp because <sys/sysctl.h> declares `struct session`, which collides with pianovideo::session there.
#include <PianoExtraRamSysctl.h>
#include "VideoDirectMode.h"
#include "VideoDecodeControls.h"

namespace pianovideo {
uint32_t decodeStageOverride = 0;
uint32_t decodeQuiet = 1;
uint32_t decodeStageLinuxFlags = 0;
uint32_t decodeWide = 1;
uint32_t decodeHevcL61 = 0;
}

// constinit: no static constructor needed (a kext C++ initializer must not be relied on for the defaults, e.g. testArg = 1).
constinit pianoxram::KernelPool gPianoVideoExtra;

namespace {
struct sysctl_oid gOid;
int handler(struct sysctl_oid *, void *, int, struct sysctl_req *req) { return pianoxram::sysctlRead(gPianoVideoExtra, req); }
bool gRegistered = false;
} // namespace

void pianoVideoExtraRamSysctl()
{
  if (gRegistered) return;
  gRegistered = true;
  pianoxram::registerSysctl(gOid, "piano_extra_ram_video", handler);
}

// Direct output (VideoDirect.h): machdep.piano_video_direct (root writes 0 copy, 1 direct with a cache sync at every arm, 2 direct
// with the sync at a destination's first use only; a session latches the value at its start) and the read-only counters
// machdep.piano_video_direct_state. The state lives in PianoVideo.cpp.
// AVC above 1080p (AVC-4K.md): machdep.piano_video_avc_wide (root writes 0 the 1080p envelope, 1 to 4096x2160 level 5.2 when
// the wide reservation is held). New admissions only; a running session is not touched.
extern "C" {
extern volatile uint32_t piano_video_direct_mode;
extern volatile uint32_t piano_video_avc_wide;
// VP9 native switch (vt/PianoVideoVTHost.cpp): machdep.piano_video_vp9_native (root writes 1 to route mask-bit0's
// vp09 through the native bounded VP9 session; 0 = today's stub refusal). New admissions only.
extern volatile uint32_t piano_video_vp9_native;
extern volatile uint32_t piano_video_codecs_mask;
// AV1 native switch (vt/PianoVideoVTHost.cpp): machdep.piano_video_av1_native (root writes 1 to route mask-bit1's
// av01 through the native bounded AV1 session; 0 = today's stub refusal). New admissions only.
extern volatile uint32_t piano_video_av1_native;
void piano_video_direct_report(char *text, unsigned long size);
// The VideoToolbox endpoint (vt/PianoVideoVTHost.cpp): machdep.piano_video_vt_state (every decoder request's outcome, read only;
// it also reports the access-unit cap in force, the largest AU seen and refusals by reason: au-over-cap, message-over-limit)
// and machdep.piano_video_vt_park (default 500; ms of idleness after which a client's open decoder yields the core to its new one; 0 = off).
// IRIS-2SESSION (b): machdep.piano_video_retire_wait_ms (default 250; 0 = today's behaviour) bounds how long that second decoder
// waits for the predecessor to go QUIET (nothing pending/owed/rejected, idle >= 100) before the park; past the budget it is refused.
extern volatile uint32_t piano_video_vt_park_ms;
extern volatile uint32_t piano_video_vt_pipeline;
extern volatile uint32_t piano_video_vt_retire_wait_ms;
extern volatile uint32_t piano_video_enc_10bit;
bool piano_video_vt_timing_init();
void piano_video_vt_timing_report(char *, unsigned long);
void piano_video_latency_report(char *, unsigned long);
void piano_video_vt_report(char *text, unsigned long size);
}
namespace {
struct sysctl_oid gDirectOid, gDirectStateOid, gAvcWideOid, gVp9OfferOid, gVp9NativeOid, gAv1NativeOid;
struct sysctl_oid gDecodeStageOid, gDecodeQuietOid, gDecodeStageFlagsOid, gDecodeWideOid, gDecodeHevcL61Oid;
template<uint32_t &control, int maximum>
int decodeControlHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&control, __ATOMIC_RELAXED));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > maximum) return EINVAL;
  __atomic_store_n(&control, uint32_t(value), __ATOMIC_RELAXED);
  return 0;
}
int avcWideHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_avc_wide, __ATOMIC_ACQUIRE));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 1) return EINVAL;
  __atomic_store_n(&piano_video_avc_wide, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
// Change only the VP9 inventory bit seeded by piano-video-codecs at boot.
int vp9OfferHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_codecs_mask, __ATOMIC_ACQUIRE) & 1u);
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 1) return EINVAL;
  if (value) __atomic_fetch_or(&piano_video_codecs_mask, 1u, __ATOMIC_RELEASE);
  else __atomic_fetch_and(&piano_video_codecs_mask, ~1u, __ATOMIC_RELEASE);
  return 0;
}
// machdep.piano_video_vp9_native (root writes 0/1): the native VP9 lane for piano-video-codecs bit0's vp09. Only
// new admissions are touched; a running session is not.
int vp9NativeHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_vp9_native, __ATOMIC_ACQUIRE));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 1) return EINVAL;
  __atomic_store_n(&piano_video_vp9_native, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
// machdep.piano_video_av1_native (root writes 0/1): the native AV1 lane for piano-video-codecs bit1's av01. Only
// new admissions are touched; a running session is not.
int av1NativeHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_av1_native, __ATOMIC_ACQUIRE));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 1) return EINVAL;
  __atomic_store_n(&piano_video_av1_native, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
int directHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(pianovideo::directSettingValue(__atomic_load_n(&piano_video_direct_mode, __ATOMIC_ACQUIRE)));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 2) return EINVAL;
  __atomic_store_n(&piano_video_direct_mode, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
int directStateHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  char text[1536];
  piano_video_direct_report(text, sizeof text);
  return SYSCTL_OUT(req, text, strnlen(text, sizeof text) + 1);
}
void directOid(struct sysctl_oid &oid, const char *name, int kind, const char *fmt, const char *descr,
               int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *))
{
  // Filled in at run time: the parent and the handler are signed pointers on arm64e.
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(kind | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = name;
  oid.oid_handler = handler;
  oid.oid_fmt = fmt;
  oid.oid_descr = descr;
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}
int vtParkHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_vt_park_ms, __ATOMIC_ACQUIRE));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 60000) return EINVAL;
  __atomic_store_n(&piano_video_vt_park_ms, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
int vtRetireWaitHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_vt_retire_wait_ms, __ATOMIC_ACQUIRE));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 60000) return EINVAL;
  __atomic_store_n(&piano_video_vt_retire_wait_ms, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
int vtTimingHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  char text[384];
  piano_video_vt_timing_report(text, sizeof text);
  return SYSCTL_OUT(req, text, strnlen(text, sizeof text) + 1);
}
int latencyHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr || !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  char text[2560]; // 8 rows, 12 full-width counts per row and their labels
  piano_video_latency_report(text, sizeof text);
  return SYSCTL_OUT(req, text, strnlen(text, sizeof text) + 1);
}
int vtStateHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  char text[3072];   // full-width counters for every codec and client class
  piano_video_vt_report(text, sizeof text);
  return SYSCTL_OUT(req, text, strnlen(text, sizeof text) + 1);
}
// machdep.piano_video_enc_10bit (default 0): the HEVC Main10 / P010 10-bit lane (RE-10BIT-HEIC-MVHEVC.md).
// New admissions only; until a tablet run proves the firmware accepts the 10-bit raw config, it stays closed.
int encTenBitHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_enc_10bit, __ATOMIC_ACQUIRE));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 1) return EINVAL;
  __atomic_store_n(&piano_video_enc_10bit, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
int vtPipelineHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_vt_pipeline, __ATOMIC_ACQUIRE));
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || value > 1) return EINVAL;
  __atomic_store_n(&piano_video_vt_pipeline, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}
struct sysctl_oid gVtPipelineOid, gVtParkOid, gVtRetireWaitOid, gVtStateOid, gVtTimingOid, gLatencyOid, gEncTenBitOid;
bool gDirectRegistered = false;
} // namespace

void pianoVideoDirectSysctl()
{
  if (gDirectRegistered) return;
  gDirectRegistered = true;
  directOid(gDirectOid, "piano_video_direct", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo override (0 copy, 1 sync at every direct arm, 2 sync at install); see direct state for the default rule", directHandler);
  directOid(gDirectStateOid, "piano_video_direct_state", CTLTYPE_STRING | CTLFLAG_RD, "A",
            "PianoVideo: direct output counters (read only)", directStateHandler);
  directOid(gDecodeStageOid, "piano_video_stage", CTLTYPE_INT | CTLFLAG_RW, "I",
            "Decoder work mode at OPEN (0 Linux size rule, 1 force stage 1, 2 force stage 2)",
            decodeControlHandler<pianovideo::decodeStageOverride, 2>);
  directOid(gDecodeStageFlagsOid, "piano_video_stage_linuxflags", CTLTYPE_INT | CTLFLAG_RW, "I",
            "Use Linux STAGE flags at OPEN and SETTINGS_CHANGE (1 sends without requesting a reply)",
            decodeControlHandler<pianovideo::decodeStageLinuxFlags, 1>);
  directOid(gDecodeWideOid, "piano_video_wide_decode", CTLTYPE_INT | CTLFLAG_RW, "I",
            "Allow wide decoder sessions on a validated reservation (0 narrow, 1 wide)",
            decodeControlHandler<pianovideo::decodeWide, 1>);
  directOid(gDecodeHevcL61Oid, "piano_video_hevc_l61", CTLTYPE_INT | CTLFLAG_RW, "I",
            "Allow new wide HEVC sessions through level 6.1 at the qualified 4K decode cadence (0 off, 1 on)",
            decodeControlHandler<pianovideo::decodeHevcL61, 1>);
  directOid(gDecodeQuietOid, "piano_video_quiet", CTLTYPE_INT | CTLFLAG_RW, "I",
            "Suppress successful per-frame traces and AU hashes (0 verbose, 1 quiet)",
            decodeControlHandler<pianovideo::decodeQuiet, 1>);
  directOid(gVtPipelineOid, "piano_video_vt_pipeline", CTLTYPE_INT | CTLFLAG_RW, "I",
            "AVC/HEVC decode cycle for new sessions (0 serial, 1 four publication credits and ordered output lookahead)", vtPipelineHandler);
  directOid(gVtParkOid, "piano_video_vt_park", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo VT: ms of idleness after which a client's open decoder yields the core to its new one (0 off)", vtParkHandler);
  directOid(gVtRetireWaitOid, "piano_video_retire_wait_ms", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo VT: ms a client's second decoder waits for its predecessor to go quiet before retiring it (0 off)", vtRetireWaitHandler);
  if (piano_video_vt_timing_init()) {
    directOid(gLatencyOid, "piano_video_timing", CTLTYPE_STRING | CTLFLAG_RD, "A",
              "Decoder latency counts per session, inclusive microsecond buckets, reset on open", latencyHandler);
    directOid(gVtTimingOid, "piano_video_vt_timing", CTLTYPE_STRING | CTLFLAG_RD, "A",
              "Last 256 acknowledged copy-mode frames, min/avg/max microseconds", vtTimingHandler);
  }
  directOid(gVtStateOid, "piano_video_vt_state", CTLTYPE_STRING | CTLFLAG_RD, "A",
            "PianoVideo VT: outcome counters of decoder requests (read only)", vtStateHandler);
  directOid(gAvcWideOid, "piano_video_avc_wide", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo: AVC to 4096x2160 level 5.2 on the wide reservation (0 the 1080p envelope, 1 wide)", avcWideHandler);
  directOid(gEncTenBitOid, "piano_video_enc_10bit", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo: HEVC Main10 10-bit encode lane (0 refused as today, 1 P010/Main10 admitted)", encTenBitHandler);
  directOid(gVp9OfferOid, "piano_video_vp9_offer", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo VT: publish vp09 to new decoder inventories (piano-video-codecs bit 0)", vp9OfferHandler);
  directOid(gVp9NativeOid, "piano_video_vp9_native", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo VT: route piano-video-codecs bit0's vp09 through the native bounded VP9 session (0 the stub refusal)", vp9NativeHandler);
  directOid(gAv1NativeOid, "piano_video_av1_native", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo VT: route piano-video-codecs bit1's av01 through the native bounded AV1 session (0 the stub refusal)", av1NativeHandler);
}

