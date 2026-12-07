# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Drive the production native owner admission and arena-view code on the host."""
import os
from pathlib import Path
import re
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1])
source = (video / "PianoVideo.cpp").read_text()


def section(first, end):
    start = source.index(first)
    return source[start:source.index(end, start)]


apertures = re.findall(r"owner->layout\.apertureBytes=([^;]+);", source)
if len(apertures) != 2 or len(set(apertures)) != 1:
    raise RuntimeError(f"expected two identical production aperture assignments, got {apertures}")
aperture = apertures[0].replace("owner->", "owner.")
bind_arena = section("  void bindArena() {", "  explicit NativeOwner")

unit = build / "native_owner.cpp"
unit.write_text("""
#include "VideoArena.h"
#include "VideoBringup.h"
#include "VideoStreamState.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace pianovideo;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %u: %s\\n", __LINE__, #x); ++failures; } } while (0)
void note(const char *, ...) {}
uint64_t nowUs() { return 0; }
struct IOLock {};
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
struct NativeOp { NativeOp() {} };
struct { int level = 6; } gArgs;
struct HostCore {
  int quarantineReason = 0;
  bool dmaHeld = true, firstHfi = false;
  Dma dma;
  HostCore() { dma.arenaBytes = 908u * 1024 * 1024; }
} gBringup;
IOLock nativeLock, nativeOpLock;
IOLock *gNativeLock = &nativeLock, *gNativeOpLock = &nativeOpLock;
stream::Owner gNativeState;
stream::Owner gNativeDecoderState[2];
struct NativeOwner {
  HostCore &core;
  session::Layout layout;
  Dma dma;
  struct {
    volatile uint8_t *dmaArena = nullptr;
    bool dmaMixedArena = false;
  } tx;
  unsigned slot;
""" + bind_arena + """
  NativeOwner(HostCore &core, unsigned slot) : core(core), slot(slot) { bindArena(); }
};
static void productionAperture(NativeOwner &owner) {
  owner.layout.apertureBytes = """ + aperture + """;
}
static void narrowArenaTest() {
  using namespace session;
  std::vector<uint64_t> words(vsmmu::kSessionTablePages * 512), pages(kAvcArenaBytes / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = 0x8d0000000ull + i * 4096ull;
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = 0x900000000ull + i * 4096ull;
  vsmmu::Tables tables{words.data(), 0x8e0000000ull, vsmmu::kSessionTablePages};
  CHECK(vsmmu::build(tables, uc.data(), uc.size(), 0x8e1000000ull));
  HostCore core;
  core.dma.arenaBytes = kAvcArenaBytes;
  core.dma.arenaPages = pages.data();
  NativeOwner owner(core, 0);
  CHECK(owner.dma.arenaOffset == 0);
  CHECK(owner.dma.arenaBytes == kAvcArenaBytes);
  CHECK(owner.dma.arenaPages == pages.data());

  // The cold core.run() path uses the layout's default aperture. Two later
  // resident prepares use the production assignment extracted above.
  Layout cold;
  CHECK(cold.init(1920, 1088));
  CHECK(buildArena(tables, cold, pages.data(), kAvcArenaBytes));
  for (unsigned cycle = 0; cycle < 2; ++cycle) {
    CHECK(owner.layout.init(1920, 1088));
    productionAperture(owner);
    CHECK(owner.layout.apertureBytes == kAvcArenaBytes);
    CHECK(owner.layout.setBase(kArenaBase + owner.dma.arenaOffset));
    CHECK(buildArena(tables, owner.layout, owner.dma.arenaPages, core.dma.arenaBytes));
  }

  HostCore wide;
  NativeOwner first(wide, 0), second(wide, 1);
  CHECK(first.dma.arenaBytes == kDualSessionBytes && second.dma.arenaBytes == kDualSessionBytes);
  CHECK(second.dma.arenaOffset == kDualSessionBytes);
  productionAperture(second);
  CHECK(second.layout.apertureBytes == kDualSessionBytes);
}
""" + section("extern \"C\" bool piano_video_native_ready", "extern \"C\" bool piano_video_native_wide_hevc")
+ section("extern \"C\" int piano_video_native_open", "extern \"C\" int piano_video_native_prepare") + """
int main() {
  narrowArenaTest();
  CHECK(piano_video_native_ready());
  CHECK(piano_video_native_session_limit() == 2);
  gBringup.dma.arenaBytes = session::kAvcArenaBytes;
  CHECK(piano_video_native_session_limit() == 1);
  gBringup.dma.arenaBytes = session::kWideReservationBytes;
  CHECK(piano_video_native_session_limit() == 2);
  uint32_t first = 0, second = 0;
  CHECK(piano_video_native_open(&first) == 0 && first);
  CHECK(piano_video_native_open(&second) == 0 && second && second != first);

  // A failed first session retains DMA and quarantines the core. The second
  // session then closes healthily, making its lease available for reuse.
  CHECK(gNativeDecoderState[0].closing(first, false) == 0);
  gNativeDecoderState[0].closed(true, -70);
  CHECK(gNativeDecoderState[0].phase == stream::Owner::Poisoned);
  CHECK(gNativeDecoderState[1].closing(second, false) == 0);
  gNativeDecoderState[1].closed(false, 0);
  CHECK(gNativeDecoderState[1].phase == stream::Owner::Idle);
  gBringup.quarantineReason = -70;

  CHECK(!piano_video_native_ready());
  CHECK(piano_video_native_session_limit() == 0);
  const uint32_t firstSerial = gNativeDecoderState[0].serial;
  const uint32_t secondSerial = gNativeDecoderState[1].serial;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    uint32_t reopened = 0;
    CHECK(piano_video_native_open(&reopened) == -45);
    CHECK(reopened == 0);
    CHECK(gNativeDecoderState[0].serial == firstSerial);
    CHECK(gNativeDecoderState[1].serial == secondSerial);
  }
  std::printf("native owner %s: quarantine reopen refused; narrow resident apertures remap\\n",
              failures ? "FAIL" : "PASS");
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
""")
binary = build / "native_owner_host"
subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", str(video), "-I", str(video.parent / "include"), str(unit), "-o", str(binary)], check=True)
subprocess.run([str(binary)], check=True)
