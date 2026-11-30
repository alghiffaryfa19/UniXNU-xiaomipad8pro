// SPDX-License-Identifier: GPL-2.0-or-later
// PianoIR's portable waveform part (C++ header: the kext, tests/ir_host.cpp and the CLI share it; no IOKit, no I/O here):
// the carrier arithmetic of the piano IR LED on the SE15 MOSI line, the MSB-first sample bitmap and the segment splitter.
// Re-implemented from the Linux piano ir-spi behaviour (UPSTREAM; facts only, no GPL text): sample rate 1.92 MS/s, carrier
// period in samples = DIV_ROUND_CLOSEST(1920000, carrier), the first period*duty/100 samples of every carrier period high,
// spaces zero, each duration rounded to round(us*1.92) samples, bits MSB first inside native 32-bit words, the wire zero-padded
// to a 1024-byte boundary, one engine segment at most 32768 bytes. Deviation from Linux (task-specified): instead of refusing
// a wire longer than one segment we split it into back-to-back segments (clocks stay up for the whole call) and impose a total
// cap of kMaxSegments = 8 segments (262144 bytes of wire, about 1.09 s at 1.92 MS/s); -EINVAL beyond that.
// Splitting policy: segments start at a space->pulse boundary whenever possible (each segment starts with a pulse). An entry
// alone longer than a segment is split inside it: a space into zero runs (the next segment then starts inside the space, the
// documented exception to starts-with-a-pulse; the wire is low there anyway) and a pulse at carrier period boundaries (the
// continuation restarts a period, so the phase is exact). Every segment is zero-padded: MOSI idles low between segments.
#ifndef PIANO_IR_WAVE_H
#define PIANO_IR_WAVE_H
#include <stddef.h>
#include <stdint.h>

namespace pianoir {

// errno-style results (literals, as GeniSpi.h: no errno header in the portable part)
constexpr int kErrOk = 0, kErrInval = -22, kErrNodev = -19, kErrBusy = -16, kErrIo = -5, kErrTimeout = -110, kErrPerm = -1;

constexpr uint32_t kSampleHz = 1920000;      // the SPI sample rate the engine runs at
constexpr uint32_t kCarrierMinHz = 30000, kCarrierMaxHz = 56000, kCarrierDefaultHz = 38000;
constexpr uint32_t kDutyMin = 1, kDutyMax = 99, kDutyDefault = 40;
constexpr unsigned kMaxDurations = 1024;     // entries of one send: odd count, pulse first and last
constexpr uint32_t kMaxDurationUs = 500000;  // one duration's bound (rc-core's IR_MAX_DURATION)
constexpr uint32_t kMaxSegmentBytes = 32768; // one SE DMA/FIFO segment's wire cap
constexpr uint32_t kSegmentPadTo = 1024;     // every segment's wire is zero-padded to this boundary
constexpr unsigned kMaxSegments = 8;         // the total cap: at most this many segments in one transmit (see above)
constexpr uint32_t kSegmentCapSamples = kMaxSegmentBytes * 8u;   // 262144 samples fit one padded segment

// The carrier period in samples: DIV_ROUND_CLOSEST(kSampleHz, carrier).
constexpr uint32_t carrierPeriod(uint32_t carrierHz) { return (kSampleHz + carrierHz / 2u) / carrierHz; }
// Samples of a period that are high: the first period*duty/100 of them.
constexpr uint32_t highSamples(uint32_t period, uint32_t dutyPct) { return period * dutyPct / 100u; }
// One duration in microseconds to samples: round(us*1.92) = (us*1920 + 500) / 1000.
constexpr uint32_t usToSamples(uint32_t us) { return (us * 1920u + 500u) / 1000u; }

// The whole send as a sample stream: start[i] is the global sample index where entry i begins (entry 0 is a pulse, entries
// alternate; the waveform of global sample i is decided by irBitAt, so a segment may be cut anywhere without losing the phase).
struct IrStream {
  uint32_t carrierHz, dutyPct;
  uint32_t period, high;           // samples per carrier period, high samples in it (0 < high < period)
  uint32_t count;                  // entries
  uint32_t start[kMaxDurations];   // global sample index of each entry's first sample; start[count] = totalSamples
  uint32_t totalSamples;           // the whole list's samples
  uint32_t wireUs;                 // the waveform's length in microseconds (samples / kSampleHz), without inter-segment gaps
};

// Checks a durations list (pulse first, alternating, pulse last, odd count 1..kMaxDurations, each 1..kMaxDurationUs us) and
// fills the stream. carrierHz 0 gets the default; dutyPct 0 gets the default. 0 or -EINVAL.
inline int irStreamBuild(const uint32_t *durations, unsigned count, uint32_t carrierHz, uint32_t dutyPct, IrStream *st)
{
  if (!durations || !st || !count || count > kMaxDurations || (count & 1u) == 0u) return kErrInval;
  if (!carrierHz) carrierHz = kCarrierDefaultHz;
  if (!dutyPct) dutyPct = kDutyDefault;
  if (carrierHz < kCarrierMinHz || carrierHz > kCarrierMaxHz) return kErrInval;
  if (dutyPct < kDutyMin || dutyPct > kDutyMax) return kErrInval;
  const uint32_t period = carrierPeriod(carrierHz), high = highSamples(period, dutyPct);
  if (!high || high >= period) return kErrInval;   // strictly 0 < high < period
  st->carrierHz = carrierHz;
  st->dutyPct = dutyPct;
  st->period = period;
  st->high = high;
  st->count = count;
  uint64_t total = 0;
  st->start[0] = 0;
  for (unsigned i = 0; i < count; ++i) {
    if (!durations[i] || durations[i] > kMaxDurationUs) return kErrInval;
    total += usToSamples(durations[i]);
    if (total > UINT32_MAX) return kErrInval;
    st->start[i + 1] = uint32_t(total);
  }
  st->totalSamples = uint32_t(total);
  st->wireUs = uint32_t(uint64_t(total) * 1000000ull / kSampleHz);
  return 0;
}

// Whether global sample i of the stream is high: a pulse entry carries the carrier with its phase restarting at the entry's
// first sample; a space entry is low.
inline bool irBitAt(const IrStream &st, uint32_t i)
{
  for (unsigned e = 0; e < st.count; ++e)
    if (i < st.start[e + 1]) {
      if ((e & 1u) != 0u) return false;   // a space
      return (i - st.start[e]) % st.period < st.high;
    }
  return false;
}

// One segment: a slice [firstSample, firstSample+samples) of the stream. bytes is the padded wire length.
struct IrSegment {
  uint32_t firstSample, samples;
  uint32_t bytes;            // the segment's wire: its words zero-padded to kSegmentPadTo
  bool startsWithPulse;      // policy: each segment starts with a pulse (see the header note for the oversized-space case)
};

// The segment's wire bytes for its word count: raw bytes rounded up to a kSegmentPadTo boundary, capped by kMaxSegmentBytes.
inline uint32_t segmentBytes(uint32_t samples)
{
  const uint64_t words = (samples + 31u) / 32u, raw = words * 4u;
  const uint64_t padded = (raw + kSegmentPadTo - 1u) / kSegmentPadTo * kSegmentPadTo;
  return padded > kMaxSegmentBytes ? 0u : uint32_t(padded);
}

// Splits the stream into segments of at most kMaxSegmentBytes bytes. 0 or -EINVAL (too many segments for the total cap).
// Policy: a pulse entry that no longer fits closes the segment at the space->pulse boundary just before it (so the next
// segment starts with the pulse); an entry alone longer than a segment is split inside it (space: any cut, zeros; pulse:
// only at carrier period boundaries, so the continuation restarts a period and the phase stays exact).
inline int irSplitSegments(const IrStream &st, IrSegment *segs, unsigned segCap, unsigned *nSegs)
{
  if (!segs || !nSegs || segCap < kMaxSegments) return kErrInval;
  unsigned n = 0;
  uint32_t first = 0, samples = 0;
  auto closeSeg = [&]() {   // close the current segment; false when the total cap (or the array) is exhausted
    if (n >= segCap || n >= kMaxSegments) return false;
    segs[n].firstSample = first;
    segs[n].samples = samples;
    segs[n].bytes = segmentBytes(samples);
    segs[n].startsWithPulse = irBitAt(st, first);
    ++n;
    return true;
  };
  for (unsigned e = 0; e < st.count; ++e) {
    uint32_t left = st.start[e + 1] - st.start[e];   // this entry's samples
    const bool pulse = (e & 1u) == 0u;
    if (pulse && samples && samples + left > kSegmentCapSamples) {   // prefer the space->pulse boundary
      if (!closeSeg()) return kErrInval;
      first += samples;
      samples = 0;
    }
    while (left) {
      const uint32_t room = kSegmentCapSamples - samples;
      uint32_t take = left <= room ? left : room;
      if (pulse && take < left) {
        take -= take % st.period;   // cut a pulse only at a period boundary
        if (!take) {                // less than one period of room: close the segment, retry with a full one
          if (!samples) return kErrInval;
          if (!closeSeg()) return kErrInval;
          first += samples;
          samples = 0;
          continue;
        }
      }
      samples += take;
      left -= take;
      if (left) {   // the entry spilled into the next segment: close this one and continue at the cut
        if (!closeSeg()) return kErrInval;
        first += samples;
        samples = 0;
      }
    }
  }
  if (samples && !closeSeg()) return kErrInval;
  *nSegs = n;
  return n ? kErrOk : kErrInval;
}

// Synthesizes one segment's bitmap into native u32 words, MSB first: local sample li (global firstSample+li) sets bit
// (31 - li%32) of word li/32. Words past the last sample are zero up to the padded byte count; wordCap must cover it.
// Returns the segment's byte count or -EINVAL.
inline int irSynthSegment(const IrStream &st, const IrSegment &seg, uint32_t *words, size_t wordCap)
{
  const uint32_t bytes = segmentBytes(seg.samples);
  const size_t need = bytes / 4u;
  if (!words || !bytes || need > wordCap) return kErrInval;
  for (size_t w = 0; w < need; ++w) words[w] = 0;
  for (uint32_t li = 0; li < seg.samples; ++li)
    if (irBitAt(st, seg.firstSample + li))
      words[li / 32u] |= 1u << (31u - (li & 31u));
  return int(bytes);
}

// The engine shifts 8-bit words MSB first and the Linux piano driver sends native u32 words MSB first: the equivalent byte
// stream is each word's four bytes big-endian (W>>24, W>>16, W>>8, W).
inline void irWireBytes(const uint32_t *words, size_t wordCount, uint8_t *out)
{
  for (size_t w = 0; w < wordCount; ++w) {
    const uint32_t v = words[w];
    out[w * 4u] = uint8_t(v >> 24);
    out[w * 4u + 1u] = uint8_t(v >> 16);
    out[w * 4u + 2u] = uint8_t(v >> 8);
    out[w * 4u + 3u] = uint8_t(v);
  }
}

}  // namespace pianoir
#endif
