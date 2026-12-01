# PianoIR

Piano's IR transmitter for native macOS 27: the MOSI line of QUP2 serial engine 7 ("SE15", `spi@89c000`), GPIO29, active high.
The waveform is the SPI bit stream itself at ~1.92 MHz with the carrier built from bits (as Linux's piano ir-spi variant does).
Owner item HW-IR; design and the tablet checklist: `docs/drivers/ir.md`.

- `piano-ir=1` (the only level; bigger values clamp to 1 with a note): a survey of the pins, the QUP2 votes and branches, the
  s7 clock and its DFS table and SE15's registers when clocked, then the transmitter brought up (votes under PianoA830's lock
  word, the 0x423 bypass when the FIFO is off, GENI setup, the 1.92 MS/s clock pick, the pins handed to the engine and put back
  to the DT's idle state). Absent or 0: the kext is inert - no MMIO maps, no DMA, no thread.
- `piano-ir-gpi=1` (the GPI-DMA lane's opt-in; DEFAULT OFF - absent, 0 or any non-1 keeps it off): only a FIFO-disabled
  engine (IF_DISABLE=1, pad2's SE15) ever selects the lane, and only with this argument. Without it the bring-up stays the
  c17.4b-proven survey-only shape (`gpi: disabled by default (set piano-ir-gpi=1 to opt in)`). With it, gpiUp reads
  `GSI_EE_n_GSI_HW_PARAM_0` (PA 0x810000) first and refuses a window that reads 0 (orphaned/clamped) before any store -
  the pad2 early-death (C175-EARLY-DEATH-RCA 2026-12-02) is unreachable either way.
- One IOUserClient method (selector 0): transmit a durations list (carrier, duty, odd count of 1..1024 entries, pulse first and
  last). The kext splits a long wire into back-to-back segments (see `IrWave.h`); beyond the total cap it refuses with -EINVAL.
- `machdep.piano_ir_state` (a runtime sysctl OID, never a static SYSCTL_* macro): the level, readiness and send statistics.
- `tooling/native/piano-ir`: `piano-ir status | send-nec ADDR CMD [--repeat N] | send-raw [--carrier HZ] [--duty PCT] D ...`
  (the encoder is `IrEncoders.h`: NEC, RC5, SIRC 12; the CLI appends Sony's carrier-stop pulse itself).

Files: `IrWave.h` (portable C++: the carrier arithmetic, the MSB-first sample bitmap, the segment splitter), `IrValidate.h`
(the boot-argument gate and the transmit-argument checks), `IrBus.h` (MMIO bases, votes, branches, the s7 RCG, the pins, the
SMMU stream - facts, no I/O), `PianoIrMsg.h` (the user-client in/out structs), `IrEncoders.h` (plain C: the frame encoders the
future app reuses), `PianoIrUc.h` (the IOUserClient), `PianoIR.cpp` (the kext). The GENI engine is `package/PianoTouch/GeniSpi.c`,
compiled in unchanged. Host suites: `tests/ir_host.cpp` (the waveform, splitter, validation, bus facts, the NEC golden frame) and
`tests/enc_host.c` (the encoders); both run under ASan/UBSan from `tooling/k27/build-native-piano-ir.sh`.
