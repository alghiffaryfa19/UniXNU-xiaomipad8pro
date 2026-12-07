# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Drive the production native owner admission and arena-view code on the host."""
import os
from pathlib import Path
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1])
source = (video / "PianoVideo.cpp").read_text()


def section(first, end):
    start = source.index(first)
    return source[start:source.index(end, start)]


unit = build / "native_owner.cpp"
unit.write_text("""
#include "VideoStreamState.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using namespace pianovideo;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %u: %s\\n", __LINE__, #x); ++failures; } } while (0)
void note(const char *, ...) {}
uint64_t nowUs() { return 0; }
struct IOLock {};
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
struct NativeOp { NativeOp() {} };
namespace pianovideo { namespace session {
inline bool wideReservationHeld(uint32_t arenaBytes, uint32_t) {
  return arenaBytes == 908u * 1024 * 1024;
}
}}
struct { int level = 6; } gArgs;
struct Core {
  int quarantineReason = 0;
  bool dmaHeld = true, firstHfi = false;
  struct { uint32_t arenaBytes = 908u * 1024 * 1024, extraArenaBytes = 0; } dma;
} gBringup;
IOLock nativeLock, nativeOpLock;
IOLock *gNativeLock = &nativeLock, *gNativeOpLock = &nativeOpLock;
stream::Owner gNativeState;
stream::Owner gNativeDecoderState[2];
""" + section("extern \"C\" bool piano_video_native_ready", "extern \"C\" bool piano_video_native_wide_hevc")
+ section("extern \"C\" int piano_video_native_open", "extern \"C\" int piano_video_native_prepare") + """
int main() {
  CHECK(piano_video_native_ready());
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
  std::printf("native owner admission %s: quarantine refuses every decoder reopen\\n",
              failures ? "FAIL" : "PASS");
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
""")
binary = build / "native_owner_host"
subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", str(video), "-I", str(video.parent / "include"), str(unit), "-o", str(binary)], check=True)
subprocess.run([str(binary)], check=True)
