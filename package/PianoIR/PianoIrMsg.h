// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoIR's shared user-client contract (C-clean: the kext and tooling/native/piano-ir include the same file). ONE method:
// selector 0 transmits one IR waveform. The in list is a durations script: microseconds, alternating pulse/space, the first
// entry a pulse and the last entry a pulse (odd count); carrierHz 0 means the default 38 kHz, dutyPct 0 the default 40 %.
// The out is the result in errno-style codes (err 0 ok, else -EINVAL/-ENODEV/-EPERM/-EBUSY/-ETIMEDOUT/-EIO) with the measured
// wire: bytes is the whole split wire's bytes (segments zero-padded), wireUs the waveform's length, mode always 1 (FIFO PIO;
// 2 SE DMA stays defined but is unreachable), cmdDone 1 when the engine is idle again after the last segment
// (SE_GENI_STATUS M_ACTIVE clear), carrierHz/period/high what the engine actually ran at.
#ifndef PIANO_IR_MSG_H
#define PIANO_IR_MSG_H
#include <stdint.h>

#define kPianoIrSelectorTransmit 0u   // the only selector
#define kPianoIrModeFifo 1u           // FIFO PIO (the only mode PianoIR runs and reports)
#define kPianoIrModeDma 2u            // SE DMA: defined for the later GPI-DMA gate, never reported

typedef struct PianoIrTxIn {
  uint32_t carrierHz;          // 0 = default 38000; 30000..56000
  uint32_t dutyPct;            // 0 = default 40; 1..99 (the high share must stay strictly between 0 and the period)
  uint32_t count;              // 1..1024, odd: pulse first, alternating, pulse last
  uint32_t reserved;           // 0
  uint32_t durationsUs[1024];  // microseconds, 1..500000 each; only the first `count` entries are read
} PianoIrTxIn;

typedef struct PianoIrTxOut {
  int32_t err;                 // errno-style: 0, -EINVAL, -ENODEV, -EPERM, -EBUSY, -ETIMEDOUT, -EIO
  uint32_t bytes;              // the whole wire in bytes (every segment zero-padded to 1024, concatenated)
  uint32_t wireUs;             // the waveform's length in microseconds (samples at 1.92 MS/s, without segment gaps)
  uint32_t mode;               // 1 FIFO PIO (the only value PianoIR reports; 0 when nothing ran)
  uint32_t cmdDone;            // 1 when the engine is idle after the last segment (M_ACTIVE clear)
  uint32_t carrierHz;          // the carrier actually used (defaults applied)
  uint32_t period;             // samples per carrier period
  uint32_t high;               // high samples per period (0 < high < period)
} PianoIrTxOut;

#if defined(__cplusplus)
static_assert(sizeof(PianoIrTxIn) == 4u * (4u + 1024u), "PianoIrTxIn layout");
static_assert(sizeof(PianoIrTxOut) == 4u * 8u, "PianoIrTxOut layout");
#else
_Static_assert(sizeof(PianoIrTxIn) == 4u * (4u + 1024u), "PianoIrTxIn layout");
_Static_assert(sizeof(PianoIrTxOut) == 4u * 8u, "PianoIrTxOut layout");
#endif

#endif
