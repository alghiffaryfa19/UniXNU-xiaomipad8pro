// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adaptive idle back-off of a polling loop (2026-11-29). PianoWifi's
// ladder thread polls the chip every 2 ms while associated and PianoBluetooth's worker polls its UART every 1 ms: together about
// 1500 wake-ups a second while nothing happens, which keeps a CPU out of deep idle. This is the policy both loops share, and
// nothing else: a number of milliseconds to sleep after each turn.
//
//   - max == 0 (the default): the fixed interval `base`, exactly as before; only the counters run.
//   - max  > 0: the longest interval an idle loop may reach, in ms. After kQuietPolls turns in a row with no work at one rung the
//     interval doubles (base, 2 base, 4 base ... capped at max); a turn with work, a turn the caller says must stay fast (a scan,
//     a join, a key exchange, a live Bluetooth link) or a kick from another thread (a frame or a command queued from above) puts
//     it back to `base` at once.
//   - max is read at every turn, so a change from a sysctl takes effect at the next turn: 0 returns to `base` at once, a smaller
//     max cuts the current interval down to it, a larger one lets the next quiet period climb further.
//
// Threads: step(), state and the counters belong to the loop's thread; kick() is the only call from another thread (one atomic
// add), and kicks() / seenKicks() let the loop skip a sleep for a kick that came in after step() looked.
#ifndef PIANO_POLL_BACKOFF_H
#define PIANO_POLL_BACKOFF_H

#include <stdint.h>

struct PianoPollBackoff {
  static constexpr uint32_t kQuietPolls = 50;   // empty turns at one rung before the interval doubles
  static constexpr uint32_t kCapMs = 1000;      // no loop may ever sleep longer than this, whatever the request

  uint32_t base = 1;      // the fast interval (ms): today's fixed one
  uint32_t cur = 1;       // the interval the loop sleeps now
  uint32_t quiet = 0;     // empty turns at this rung
  uint32_t maxSeen = 0;   // the last max step() was given (for the state line)
  uint32_t backoffs = 0;  // transitions up
  uint32_t resets = 0;    // transitions down (work, hold, kick, a lowered max or the switch turned off)
  uint32_t kicksSeen = 0; // kicks() as step() last read it
  uint32_t kicksTotal = 0;   // written by kick() from any thread
  uint64_t turns = 0;     // calls to step(): one wake-up each
  uint64_t windowAt = 0, windowTurns = 0;
  uint32_t perSecond = 0; // wake-ups a second over the last full window (about a second)

  void init(uint32_t baseMs)
  {
    base = cur = baseMs ? baseMs : 1;
    quiet = backoffs = resets = 0;
    kicksSeen = __atomic_load_n(&kicksTotal, __ATOMIC_ACQUIRE);
    turns = windowAt = windowTurns = 0;
    perSecond = 0;
  }

  // From any thread: new work arrived from above; the loop returns to its fast interval at its next step().
  void kick() { (void)__atomic_add_fetch(&kicksTotal, 1u, __ATOMIC_ACQ_REL); }
  uint32_t kicks() const { return __atomic_load_n(&kicksTotal, __ATOMIC_ACQUIRE); }
  // The loop's last look: a sleep should be skipped when a kick came in since.
  bool kickedSince() const { return kicks() != kicksSeen; }
  bool backedOff() const { return cur > base; }

  // One turn is done. `work`: it found or did something (a received frame, a completion, an event, a byte on the wire).
  // `hold`: the loop must stay fast whatever it found (a scan, a join, a key exchange, a live link). Returns the ms to sleep.
  uint32_t step(uint32_t max, bool work, bool hold, uint64_t nowMs)
  {
    ++turns;
    if (!windowAt) {
      windowAt = nowMs;
      windowTurns = turns;
    } else if (nowMs >= windowAt + 1000) {
      perSecond = uint32_t((turns - windowTurns) * 1000 / (nowMs - windowAt));
      windowAt = nowMs;
      windowTurns = turns;
    }
    maxSeen = max;
    const uint32_t k = kicks();
    const bool kicked = k != kicksSeen;
    kicksSeen = k;
    if (max == 0 || work || hold || kicked) {
      if (cur != base) ++resets;
      cur = base;
      quiet = 0;
      return cur;
    }
    uint32_t limit = max > kCapMs ? kCapMs : max;
    if (limit < base) limit = base;
    if (cur > limit) {   // the switch was lowered while the loop was backed off
      cur = limit;
      quiet = 0;
      ++resets;
      return cur;
    }
    if (cur < limit && ++quiet >= kQuietPolls) {
      const uint32_t twice = cur * 2;
      cur = twice > limit ? limit : twice;
      quiet = 0;
      ++backoffs;
    }
    return cur;
  }
};

#endif
