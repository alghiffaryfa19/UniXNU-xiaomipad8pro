// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. cover_mt_host.cpp -o /tmp/cover_mt_host && /tmp/cover_mt_host
// The cover trackpad's Apple-multitouch route (piano-keyboard-mt=1, Wn8030Piano.h CoverMt): the dispatch split against
// the byte-identical plain fallback (=0: the wheel and the Control+arrow swipes), the coordinate map with the y flip,
// the per-contact lifecycle (start, touching, lift, gone, empty) with the mid-gesture lift and the remaining-finger
// hold, the claimed tap's header pulse and press bit, the typing guard, palm and resting-thumb exclusion, the detach
// release sequence, and the device's feature answers (the 9400 x 4200 surface) with the frame encoding.
#include "CoverFixture.h"

static const pianotouch::MtFinger &finger(const CoverMtFrame &frame, unsigned i)
{
  CHECK(i < frame.n);
  return frame.f[i];
}

// The end sequence three ways (finalize and release): the lift (sizes zeroed), gone 10 ms later (type undefined), empty
// 20 ms later. `liftIndex` is 1 for a claimed tap, whose frames[liftIndex - 1] is the header's pulse (button, touching).
static void expectEndSequence(const CoverMtOut &o, unsigned expectFrames, unsigned liftIndex, bool claimed = true)
{
  CHECK(o.claimed == claimed);
  CHECK(o.frameCount == expectFrames);
  if (liftIndex > 0) {
    const CoverMtFrame &pulse = o.frames[liftIndex - 1];
    CHECK(pulse.dtMs == 0 && pulse.button == 1 && pulse.n >= 1);
    for (unsigned i = 0; i < pulse.n; ++i) CHECK(finger(pulse, i).state == pianotouch::kMtStateTouching);
  }
  const CoverMtFrame &lift = o.frames[liftIndex];
  CHECK(lift.dtMs == 0 && lift.button == 0 && lift.n >= 1);   // the pulse releases on the lift frame
  for (unsigned i = 0; i < lift.n; ++i) {
    CHECK(finger(lift, i).state == pianotouch::kMtStateLift);
    CHECK(finger(lift, i).major == 0 && finger(lift, i).pressure == 0);
  }
  const CoverMtFrame &gone = o.frames[liftIndex + 1];
  CHECK(gone.dtMs == 10 && gone.button == 0 && gone.n == lift.n);
  for (unsigned i = 0; i < gone.n; ++i) {
    CHECK(finger(gone, i).state == pianotouch::kMtStateGone);
    CHECK(finger(gone, i).type == pianotouch::kMtTypeUndefined);
  }
  const CoverMtFrame &empty = o.frames[liftIndex + 2];
  CHECK(empty.dtMs == 20 && empty.n == 0);
}

// piano-keyboard-mt=0: byte-identical legacy - two fingers scroll into one AC Pan count after the axis lock, a
// three-finger swipe sends Control + arrow through the keyboard device, a one-finger tap is the plain click pair.
static void testLegacyFallbackByteIdentical()
{
  CoverFixture legacy;
  CHECK(legacy.i2cRead(packet({coverState(0x23)}), 0));   // attach
  CHECK(legacy.mt.empty());

  const auto down = contacts(0, 2, {{1, 1000, 800}, {2, 1600, 800}});
  const auto m1 = contacts(0, 2, {{1, 1020, 800}, {2, 1620, 800}});
  const auto m2 = contacts(0, 2, {{1, 1040, 800}, {2, 1640, 800}});
  const auto m3 = contacts(0, 2, {{1, 1060, 800}, {2, 1660, 800}});
  CHECK(legacy.i2cRead(packet({down}), 1000));
  CHECK(legacy.pointer.empty());
  CHECK(legacy.i2cRead(packet({m1}), 1150));
  CHECK(legacy.i2cRead(packet({m2}), 1300));   // the axis locks (40 X counts of travel): 8 Pan counts
  CHECK((legacy.pointer == std::vector<PointerReport>{{0, 0, 0, 0, 0, 0, 8}}));
  CHECK(legacy.i2cRead(packet({m3}), 1450));   // the next 20 counts: 4 more
  CHECK((legacy.pointer == std::vector<PointerReport>{{0, 0, 0, 0, 0, 0, 8}, {0, 0, 0, 0, 0, 0, 4}}));
  CHECK(legacy.i2cRead(packet({kLift}), 1900));   // 900 ms: no tap
  CHECK(legacy.pointer.size() == 2 && legacy.mt.empty());

  CoverFixture swipes({.gestures = 1});
  CHECK(swipes.i2cRead(packet({coverState(0x23)}), 0));
  const auto three = contacts(0, 3, {{1, 1000, 800}, {2, 1200, 800}, {3, 1400, 800}});
  const auto threeMoved = contacts(0, 3, {{1, 650, 800}, {2, 850, 800}, {3, 1050, 800}});
  CHECK(swipes.i2cRead(packet({three}), 2000));
  CHECK(swipes.keys.empty());
  CHECK(swipes.i2cRead(packet({threeMoved}), 2200));   // 350 X counts left: the Space to the right
  CHECK(swipes.pointer.empty());
  const std::vector<KeyReport> shortcut{{kIdKeyboard, 0x01, 0, 0, 0, 0, 0, 0, 0},
                                        {kIdKeyboard, 0x01, 0, 0x4f, 0, 0, 0, 0, 0},
                                        {kIdKeyboard, 0x01, 0, 0, 0, 0, 0, 0, 0},
                                        {kIdKeyboard, 0x00, 0, 0, 0, 0, 0, 0, 0}};
  CHECK(swipes.keys == shortcut);   // Left Control + Right Arrow, byte for byte
  CHECK(swipes.i2cRead(packet({kLift}), 2700));
  CHECK(swipes.keys.size() == 4 && swipes.mt.empty());

  CoverFixture taps;
  CHECK(taps.i2cRead(packet({coverState(0x23)}), 0));
  const auto one = contacts(0, 1, {{1, 1600, 800}});
  CHECK(taps.i2cRead(packet({one}), 3000));
  CHECK(taps.i2cRead(packet({kLift}), 3120));   // 120 ms, no travel: a tap
  CHECK((taps.pointer == std::vector<PointerReport>{{1, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0, 0}}));
  CHECK(taps.mt.empty());
}

// piano-keyboard-mt=1 (the default): two counted fingers are the MT device's - the coordinate map with the y flip, the
// start/touching lifecycle, and the plain wheel gone while claimed. The end sequence when the fingers lift.
static void testMtScrollCoordinatesYFlip()
{
  CHECK(mtCoverX(0) == -4065 && mtCoverX(kTouchXMax) == pianotouch::kMtMaxX);   // clamped at the far edge
  CHECK(mtCoverX(1600) == 2);
  CHECK(mtCoverY(0) == 2601 && mtCoverY(1067) == 0 && mtCoverY(kTouchYMax) == pianotouch::kMtMinY);   // y up: flipped
  CHECK(mtCoverY(800) == 651);

  CoverFixture cover({.mt = true});
  CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  CHECK(cover.mt.empty());

  // The pad's centre and top edge: finger 1 centred, finger 2 at the pad's top (y 0 -> the MT surface's +2601, up).
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 1067}, {2, 1600, 0}})}), 100));
  CHECK(cover.mt.size() == 1 && cover.mt.back().claimed && cover.mt.back().frameCount == 1);
  const CoverMtFrame &start = cover.mt.back().frames[0];
  CHECK(start.dtMs == 0 && start.button == 0 && start.n == 2);
  CHECK(finger(start, 0).id == 1 && finger(start, 0).type == pianotouch::kMtTypeIndex);
  CHECK(finger(start, 0).state == pianotouch::kMtStateStart);
  CHECK(finger(start, 0).x == 2 && finger(start, 0).y == 0);
  CHECK(finger(start, 1).id == 2 && finger(start, 1).type == pianotouch::kMtTypeMiddle);
  CHECK(finger(start, 1).x == 2 && finger(start, 1).y == 2601);   // the pad's top is the surface's top: y flipped
  CHECK(finger(start, 0).major == pianotouch::kMtMajor && finger(start, 0).pressure == pianotouch::kMtPressure);

  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 1067}, {2, 1600, 0}})}), 250));
  const CoverMtFrame &touching = cover.mt.back().frames[0];
  CHECK(touching.n == 2 && finger(touching, 0).state == pianotouch::kMtStateTouching);
  CHECK(finger(touching, 1).state == pianotouch::kMtStateTouching);

  // Finger 2 down the pad (y 1700 -> -1543; the pad's bottom fifth is the resting thumb's, so not the clamped edge):
  // a scroll the plain wheel must not mirror.
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 1067}, {2, 1600, 1700}})}), 400));
  CHECK(finger(cover.mt.back().frames[0], 1).y == mtCoverY(1700));
  CHECK(cover.pointer.empty() && cover.keys.empty());   // claimed: no wheel report, no Control+arrow

  CHECK(cover.i2cRead(packet({kLift}), 1000));   // 900 ms: no tap, the end sequence
  expectEndSequence(cover.mt.back(), 3, 0);
  CHECK(cover.gestures.size() == 1 && cover.gestures.back().scrolls == 0);   // the plugin scrolls, ours did not
  const CoverMtFrame &lift = cover.mt.back().frames[0];
  CHECK(lift.n == 2 && finger(lift, 0).x == 2 && finger(lift, 1).y == mtCoverY(1700));   // the last places
  CHECK(cover.pointer.empty());
}

// A finger that disappears mid-gesture ends the gesture (both tracked lift), and the remaining finger moves nothing
// until every finger is up; a fresh one-finger touch moves the cursor again (no double move anywhere).
static void testMtLifecycleMidGestureLift()
{
  CoverFixture cover({.mt = true});
  CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 800, 800}, {2, 2400, 800}})}), 100));
  CHECK(cover.mt.back().claimed && cover.mt.back().frameCount == 1);

  CHECK(cover.i2cRead(packet({contacts(0, 1, {{1, 850, 800}})}), 300));   // finger 2 gone: the gesture ends
  expectEndSequence(cover.mt.back(), 3, 0);
  CHECK(cover.mt.back().frames[0].n == 2);   // the still-counted finger lifts too (TouchMt's mtEnd)
  CHECK(finger(cover.mt.back().frames[0], 0).x == mtCoverX(800) && finger(cover.mt.back().frames[0], 1).x == mtCoverX(2400));

  CHECK(cover.i2cRead(packet({contacts(0, 1, {{1, 900, 800}})}), 500));   // held: claimed, but nothing sent
  CHECK(cover.mt.back().claimed && cover.mt.back().frameCount == 0);
  CHECK(cover.pointer.empty());   // no cursor jump from the leftover finger

  CHECK(cover.i2cRead(packet({kLift}), 1000));
  CHECK(cover.mt.back().claimed && cover.mt.back().frameCount == 0 && cover.pointer.empty());
  CHECK(cover.i2cRead(packet({contacts(0, 1, {{1, 1000, 800}})}), 1100));   // fresh touch: idle again
  CHECK(!cover.mt.back().claimed && cover.mt.back().frameCount == 0);
  const size_t before = cover.pointer.size();
  CHECK(cover.i2cRead(packet({contacts(0, 1, {{1, 1060, 800}})}), 1300));
  CHECK((cover.pointer.size() == before + 1 && cover.pointer.back() == PointerReport{0, 60, 0, 0, 0, 0, 0}));
}

// A claimed touch's tap is the header's pulse (the fingers touching with the button, then lifting with it clear), not
// the plain device's tap reports; the press travels as the header's left bit (the physical right bit has no header slot).
static void testMtTapPulseAndPressBit()
{
  CoverFixture cover({.mt = true});
  CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 1000}, {2, 1700, 1000}})}), 100));
  CHECK(cover.mt.back().frameCount == 1);   // the start frame
  CHECK(cover.i2cRead(packet({kLift}), 200));   // 100 ms, no travel: a two-finger tap
  expectEndSequence(cover.mt.back(), 4, 1);   // pulse (button 1), lift, gone, empty
  CHECK(cover.mt.back().frames[1].button == 0);   // the pulse releases on the lift frame
  const CoverMtFrame &pulse = cover.mt.back().frames[0];
  CHECK(pulse.n == 2);
  CHECK(cover.pointer.empty());   // no plain tap reports on the claimed touch

  CHECK(cover.i2cRead(packet({contacts(1, 2, {{1, 1600, 1000}, {2, 1700, 1000}})}), 3000));   // a press with two fingers
  CHECK(cover.mt.back().claimed && cover.mt.back().frameCount == 1);
  CHECK(cover.mt.back().frames[0].button == 1);   // the header's left-press bit
  CHECK(cover.pointer.empty());   // the plain button is suppressed while claimed
  CHECK(cover.i2cRead(packet({contacts(3, 2, {{1, 1600, 1000}, {2, 1700, 1000}})}), 3100));   // + the physical right bit
  CHECK(cover.mt.back().frames[0].button == 1);   // still the left bit only
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 1000}, {2, 1700, 1000}})}), 3200));
  CHECK(cover.mt.back().frames[0].button == 0);
  CHECK(cover.i2cRead(packet({kLift}), 3700));
  expectEndSequence(cover.mt.back(), 3, 0);   // no tap (the press disqualified it)
}

// The typing guard (ignored_) claims nothing; the press still works on the plain device. Palms (no confidence) and the
// resting thumb are not counted, so one good finger plus either never claims the multitouch path.
static void testMtTypingPalmResting()
{
  CoverFixture cover({.mt = true});
  CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  const KeyReport letter{kIdKeyboard, 0, 0, 0x04};
  CHECK(cover.i2cRead(packet({letter, kKeysUp}), 100));   // a key: the guard arms for 250 ms
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 800}, {2, 1800, 800}})}), 150));
  CHECK(!cover.mt.back().claimed && cover.mt.back().frameCount == 0);   // the typing touch is not the MT device's
  CHECK(cover.pointer.empty());   // and its motion is ignored as ever
  CHECK(cover.i2cRead(packet({contacts(1, 2, {{1, 1600, 800}, {2, 1800, 800}})}), 250));
  CHECK((cover.pointer.back() == PointerReport{2, 0, 0, 0, 0, 0, 0}));   // the press works (two fingers: right)
  CHECK(!cover.mt.back().claimed);

  CHECK(cover.i2cRead(packet({kLift}), 300));   // the typing touch lifts: ignored stays for its whole life
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 800}, {2, 1800, 800}})}), 600));   // past the guard: claimed
  CHECK(cover.mt.back().claimed);
  CHECK(cover.i2cRead(packet({kLift}), 1200));

  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 500}, {2, 1600, 600, 3}})}), 2000));   // a palm (no confidence)
  CHECK(!cover.mt.back().claimed && cover.mt.back().frameCount == 0);   // one counted finger: not the MT device's
  const size_t before = cover.pointer.size();
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1660, 500}, {2, 1600, 600, 3}})}), 2200));
  CHECK(cover.pointer.size() == before + 1);   // the cursor moves on the plain device

  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 100}, {2, 1600, 1900}})}), 3000));   // a resting thumb at y 1900
  CHECK(!cover.mt.back().claimed && cover.mt.back().frameCount == 0);
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 100}, {3, 1600, 300}})}), 3200));   // two above the thumb: claimed
  CHECK(cover.mt.back().claimed && cover.mt.back().frames[0].n == 2);
}

// A detach or a blank releases the multitouch device with the end sequence, as PianoKeyboard::releaseAll does.
static void testMtReleaseAllEndSequence()
{
  CoverFixture cover({.mt = true});
  CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1200, 800}, {2, 2000, 800}})}), 100));
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1200, 800}, {2, 2000, 800}})}), 200));
  CHECK(cover.i2cRead(packet({coverState(0x20)}), 300));   // the cover detached: the input released
  CHECK(cover.mt.size() >= 2);
  expectEndSequence(cover.mt.back(), 3, 0, false);   // a release claims nothing
  CHECK(cover.mt.back().frames[0].n == 2);
  CHECK(cover.pointer.back() == kPointerUp && cover.keys.back() == kKeysUp);
  CHECK(!cover.mt.back().claimed);

  CHECK(cover.i2cRead(packet({coverState(0x23)}), 400));   // back on
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1200, 800}, {2, 2000, 800}})}), 500));
  CHECK(cover.mt.back().claimed);
  cover.sleep(true, 600);   // a blank releases too
  expectEndSequence(cover.mt.back(), 3, 0, false);
  cover.sleep(false, 700);
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1200, 800}, {2, 2000, 800}})}), 800));
  CHECK(cover.mt.back().claimed);   // tracking again after the wake
}

// Codex P1 (the stuck plain button): a press the plain device holds when the multitouch route claims is released on
// the plain device once - the frames carry the press from there - so no later button-up is suppressed into a hold the
// plain mouse never lets go of.
static void testMtClaimReleasesPlainButton()
{
  CoverFixture cover({.mt = true});
  CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  CHECK(cover.i2cRead(packet({contacts(1, 1, {{1, 1600, 1000}})}), 100));   // a press with one finger: the plain left button
  CHECK((cover.pointer == std::vector<PointerReport>{{1, 0, 0, 0, 0, 0, 0}}));
  CHECK(!cover.mt.back().claimed && cover.mt.back().frameCount == 0);

  CHECK(cover.i2cRead(packet({contacts(1, 2, {{1, 1600, 1000}, {2, 1700, 1000}})}), 200));   // a second finger: the route claims
  CHECK(cover.mt.back().claimed && cover.mt.back().frames[0].button == 1);   // the frames carry the press
  CHECK((cover.pointer == std::vector<PointerReport>{{1, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0, 0}}));   // the handover release

  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 1000}, {2, 1700, 1000}})}), 300));   // the press ends while claimed
  CHECK(cover.mt.back().claimed && cover.mt.back().frames[0].button == 0);
  CHECK(cover.pointer.size() == 2);   // nothing plain: the plain mouse already let go

  CHECK(cover.i2cRead(packet({kLift}), 400));   // both fingers up: no stranded hold, no stray press
  CHECK(cover.pointer.size() == 2 && cover.pointer.back() == kPointerUp);
  CHECK(cover.mt.back().frameCount == 3);   // the end sequence (the press disqualified the tap)

  // The plain device stays healthy: a fresh one-finger touch moves the cursor again.
  CHECK(cover.i2cRead(packet({contacts(0, 1, {{1, 1600, 1000}})}), 600));
  const size_t before = cover.pointer.size();
  CHECK(cover.i2cRead(packet({contacts(0, 1, {{1, 1660, 1000}})}), 700));
  CHECK((cover.pointer.size() == before + 1 && cover.pointer.back() == PointerReport{0, 60, 0, 0, 0, 0, 0}));
}

// Codex P1 (the staggered two-finger tap): finger 1 lifting a few ms before finger 2 (2 -> 1 -> 0) ends the gesture's
// MT frames at the first lift, so the tap is decided when the MT path can no longer pulse it - the plain device then
// taps (two fingers: the right click), and the tap is neither lost nor sent twice.
static void testMtStaggeredTwoFingerTap()
{
  CoverFixture cover({.mt = true});
  CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  CHECK(cover.i2cRead(packet({contacts(0, 2, {{1, 1600, 1000}, {2, 1700, 1000}})}), 1000));   // two fingers
  CHECK(cover.mt.back().claimed && cover.mt.back().frameCount == 1);

  CHECK(cover.i2cRead(packet({contacts(0, 1, {{2, 1700, 1000}})}), 1080));   // finger 1 lifts first: the gesture's MT end
  expectEndSequence(cover.mt.back(), 3, 0);   // lift, gone, empty - no pulse (the tap is not decided yet)
  CHECK(cover.pointer.empty());   // the remaining finger's hold keeps the plain engine silent

  CHECK(cover.i2cRead(packet({kLift}), 1090));   // finger 2 follows 10 ms later: 90 ms, no travel - a two-finger tap
  CHECK((cover.pointer == std::vector<PointerReport>{{2, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0, 0}}));   // the right click
  CHECK(cover.mt.back().claimed && cover.mt.back().frameCount == 0);   // the MT device is done: no second tap there

  // The simultaneous lift keeps the MT pulse and stays the only tap (no plain tap on top of it).
  CoverFixture together({.mt = true});
  CHECK(together.i2cRead(packet({coverState(0x23)}), 0));
  CHECK(together.i2cRead(packet({contacts(0, 2, {{1, 1600, 1000}, {2, 1700, 1000}})}), 2000));
  CHECK(together.i2cRead(packet({kLift}), 2100));   // both up at once, 100 ms: a two-finger tap
  expectEndSequence(together.mt.back(), 4, 1);   // the header's pulse, then lift, gone, empty
  CHECK(together.pointer.empty());
}

// Codex P1 (the dropped start): replacing one of three tracked fingers ({1,2,3} -> {1,2,4}) needs four records in the
// transition frame (3's lift + 1, 2 touching + 4's start); the frame carries all of them, so 4 is never touching
// without its start.
static void testMtReplacementCarriesLiftAndStart()
{
  CoverFixture cover({.mt = true});
  CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  CHECK(cover.i2cRead(packet({contacts(0, 3, {{1, 1000, 800}, {2, 1600, 800}, {3, 2200, 800}})}), 100));
  CHECK(cover.mt.back().claimed && cover.mt.back().frameCount == 1);
  const CoverMtFrame &start = cover.mt.back().frames[0];
  CHECK(start.n == 3);
  for (unsigned i = 0; i < 3; ++i) CHECK(finger(start, i).id == i + 1 && finger(start, i).state == pianotouch::kMtStateStart);

  CHECK(cover.i2cRead(packet({contacts(0, 3, {{1, 1000, 800}, {2, 1600, 800}, {4, 2200, 800}})}), 200));   // 3 out, 4 in, one frame
  CHECK(cover.mt.back().claimed && cover.mt.back().frameCount == 1);
  const CoverMtFrame &swap = cover.mt.back().frames[0];
  CHECK(swap.n == 4);   // the lift and the start both fit the frame
  CHECK(finger(swap, 0).id == 3 && finger(swap, 0).state == pianotouch::kMtStateLift);
  CHECK(finger(swap, 1).id == 1 && finger(swap, 1).state == pianotouch::kMtStateTouching);
  CHECK(finger(swap, 2).id == 2 && finger(swap, 2).state == pianotouch::kMtStateTouching);
  CHECK(finger(swap, 3).id == 4 && finger(swap, 3).state == pianotouch::kMtStateStart);
  CHECK(finger(swap, 3).x == mtCoverX(2200) && finger(swap, 3).type == pianotouch::kMtTypeLittle);

  CHECK(cover.i2cRead(packet({contacts(0, 3, {{1, 1000, 800}, {2, 1600, 800}, {4, 2200, 800}})}), 300));
  const CoverMtFrame &on = cover.mt.back().frames[0];   // the frame after: 4 touching, its start seen before this
  CHECK(on.n == 3);
  CHECK(finger(on, 2).id == 4 && finger(on, 2).state == pianotouch::kMtStateTouching);

  CHECK(cover.i2cRead(packet({kLift}), 1000));
  expectEndSequence(cover.mt.back(), 3, 0);   // the three tracked fingers lift together at the end
}

// The device's answers (the cover's 9400 x 4200 surface) and the frame encoding, as MtHid.h gives them.
static void testMtFeatureAnswersAndFrameEncoding()
{
  const pianotouch::MtSurface surface{kMtCoverSurfaceWidth, kMtCoverSurfaceHeight};
  CHECK(surface.width == 9400 && surface.height == 4200);
  CHECK(pianotouch::mtFeatureBytes(0xd9) == 17 && pianotouch::mtFeatureBytes(0xd3) == 13 && pianotouch::mtFeatureBytes(0xd0) == 16);
  CHECK(pianotouch::mtFeatureBytes(0xdb) == 74 && pianotouch::mtFeatureBytes(0x01) == 5 && pianotouch::mtFeatureBytes(0x7f) == 5);
  CHECK(pianotouch::mtFeatureBytes(0x44) == 0);   // not a feature this device answers

  uint8_t buf[128] = {};
  CHECK(pianotouch::mtFeature(0xd9, 0, surface, buf, sizeof buf) == 17);
  CHECK(buf[0] == 0xd9);
  CHECK(buf[1] == 0xb8 && buf[2] == 0x24 && buf[3] == 0 && buf[4] == 0);   // 9400 = 0x24b8, u32 LE
  CHECK(buf[5] == 0x68 && buf[6] == 0x10 && buf[7] == 0 && buf[8] == 0);   // 4200
  CHECK(pianotouch::mtFeature(0x01, 0xd9, surface, buf, sizeof buf) == 5);
  CHECK(buf[0] == 0x01 && buf[1] == 0xd9 && buf[2] == 0x00 && buf[3] == 0x10 && buf[4] == 0x00);
  CHECK(pianotouch::mtFeature(0xdb, 0, surface, buf, sizeof buf) == 74);
  CHECK(buf[50] == 0xd9 && buf[51] == 0xb8 && buf[52] == 0x24);   // the surface inside the bundle
  CHECK(pianotouch::kMtDescriptor.length > 60 && pianotouch::kMtDescriptor.length <= 128);
  CHECK(pianotouch::kMtDescriptor.bytes[0] == 0x05 && pianotouch::kMtDescriptor.bytes[2] == 0x09);   // GD / Mouse

  const pianotouch::MtFinger two[3] = {{1, mtCoverX(800), mtCoverY(800), pianotouch::kMtTypeIndex, pianotouch::kMtStateTouching,
                                        pianotouch::kMtMajor, pianotouch::kMtMinor, pianotouch::kMtSize, pianotouch::kMtPressure},
                                       {2, mtCoverX(2400), mtCoverY(800), pianotouch::kMtTypeMiddle, pianotouch::kMtStateTouching,
                                        pianotouch::kMtMajor, pianotouch::kMtMinor, pianotouch::kMtSize, pianotouch::kMtPressure},
                                       {3, 0, 0, pianotouch::kMtTypeRing, pianotouch::kMtStateTouching, 20, 20, 10, 5}};
  uint8_t frame[pianotouch::kMtMaxReport] = {};
  CHECK(pianotouch::mtFrame(two, 2, 1, 100, frame) == 12 + 9 * 2);
  CHECK(frame[0] == pianotouch::kMtReportId && frame[1] == 1);   // the header's left bit
  CHECK(frame[7] == 0x03 && frame[8] == 0x31);                   // a finger or the button active, the multitouch ID
  CHECK(frame[9] == 0x24 && frame[10] == 0x03 && frame[11] == 0);   // (100 ms << 3) | 4, LE24
  pianotouch::MtFinger back{};
  pianotouch::mtUnpack(frame + 12, back);
  CHECK(back.id == 1 && back.type == pianotouch::kMtTypeIndex && back.state == pianotouch::kMtStateTouching);
  CHECK(back.x == mtCoverX(800) && back.y == mtCoverY(800) && back.pressure == pianotouch::kMtPressure);
  pianotouch::mtUnpack(frame + 12 + 9, back);
  CHECK(back.id == 2 && back.x == mtCoverX(2400) && back.y == mtCoverY(800));
  CHECK(pianotouch::mtFrame(two, 2, 2, 100, frame) == 30 && frame[1] == 0);   // the right bit has no header slot
  CHECK(pianotouch::mtFrame(two, 3, 0, 0, frame) == 39);   // three slots, the report stays inside the descriptor
  CHECK(pianotouch::kMtMaxReport >= 39);
}

int main()
{
  testLegacyFallbackByteIdentical();
  testMtScrollCoordinatesYFlip();
  testMtLifecycleMidGestureLift();
  testMtTapPulseAndPressBit();
  testMtTypingPalmResting();
  testMtReleaseAllEndSequence();
  testMtClaimReleasesPlainButton();
  testMtStaggeredTwoFingerTap();
  testMtReplacementCarriesLiftAndStart();
  testMtFeatureAnswersAndFrameEncoding();
  std::puts("cover_mt_host: fallback byte-identity, split, coordinate map, lifecycle, tap pulse, typing guard, "
            "release, claim button handover, staggered tap, replacement start and feature answers passed");
}
