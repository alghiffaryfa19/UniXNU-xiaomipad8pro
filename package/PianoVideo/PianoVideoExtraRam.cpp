// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// RAM16G R3 (docs/extra-ram.md): PianoVideo's extra-RAM pool (use 3, video) and its report machdep.piano_extra_ram_video. Apart from
// PianoVideo.cpp because <sys/sysctl.h> declares `struct session`, which collides with pianovideo::session there.
#include <PianoExtraRamSysctl.h>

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
void piano_video_direct_report(char *text, unsigned long size);
}
namespace {
struct sysctl_oid gDirectOid, gDirectStateOid, gAvcWideOid;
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
int directHandler(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&piano_video_direct_mode, __ATOMIC_ACQUIRE));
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
  static char text[640];   // CTLFLAG_LOCKED handlers are serialized by the report's own lock in PianoVideo.cpp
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
bool gDirectRegistered = false;
} // namespace

void pianoVideoDirectSysctl()
{
  if (gDirectRegistered) return;
  gDirectRegistered = true;
  directOid(gDirectOid, "piano_video_direct", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo: decode into the client's IOSurface (0 copy, 1 direct, 2 direct, cache sync at first use only)", directHandler);
  directOid(gDirectStateOid, "piano_video_direct_state", CTLTYPE_STRING | CTLFLAG_RD, "A",
            "PianoVideo: direct output counters (read only)", directStateHandler);
  directOid(gAvcWideOid, "piano_video_avc_wide", CTLTYPE_INT | CTLFLAG_RW, "I",
            "PianoVideo: AVC to 4096x2160 level 5.2 on the wide reservation (0 the 1080p envelope, 1 wide)", avcWideHandler);
}

