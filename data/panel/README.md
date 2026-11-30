# NT36532 panel on-command and DSC PPS tables (data only)

The panel side of the display bring-up that no native code carries (the M5 grey wake, `private/host-checks/
20261130-verify13/M5-GREY.md`): the NT36532's on-command — the vendor page writes the IC's own configuration
consists of — and its DSC picture parameter set. PianoDpu replays both at a panel sleep wake (machdep
.piano_dpu_panel bit 4) through the C header `tooling/panel/panel-tables.py header` generates from this directory
at build time, and `package/PianoDpu/DpuDsc.h` packs the PPS from the configuration fields with our own VESA
DSC 1.1/1.2 implementation.

## Provenance

| Table | Taken from | Pinned file (SHA-256) |
|---|---|---|
| `nt36532-on-command.tbl` | the pinned Linux reference `yzddmr6/linux-sm8750-piano`, branch `piano/dev`, commit `83f0f89bed14a0cb7d582a26e72bced0387870f4` (the pin `docs/drivers/dpu-m5-analysis.md` cites): `drivers/gpu/drm/panel/panel-novatek-nt36532.c` (GPL-2.0), `piano_init_sequence` (:513-674) with the BOE module (:507-511) — the byte sequence of `piano_dsc_cfg`'s panel, the BOE 35-02-0b this unit carries | `0e7a9692367e70493f712d0e7237c8c4e27da7886ea4134b342fddffeeb89e08` |
| `nt36532-dsc.tbl` | the same commit: the `drm_dsc_config` the panel driver fills (:461-470) and the two values its sequence applies (:664-665), plus the msm DSI host's population chain (`drivers/gpu/drm/msm/dsi/dsi_host.c`, `dsi_populate_dsc_params` :1902-1945) that completes the configuration from the DSC 1.1 pre-SCR recommended parameters; `packed128` is the packed result of that whole chain | the msm `dsi_host.c` blob at the pin; the pack semantics are the VESA DSC 1.1/1.2 PPS layout |

The stock boot loader carries the same bytes twice: its panel descriptor for this exact variant
(`Panel_P81_35_02_0b_dualdsi_dsc_vid.xml`, `<DSIInitSequence>` — byte-identical to the table, cross-checked
2026-11-30) and the 128-byte PPS it sends at boot by memory DMA (the inherited `DMA_LEN 0x84` word and the
`80 00 0a c0` packet header M5-GREY records). The Linux driver is the only source that shows both the bytes and
their order; the loader XML confirms the variant.

**What is carried, and on what terms.** The owner decision of 2026-11-12 (`docs/BACKLOG-hardware.md` §4,
extended to panel/DSI data by this file): these are hardware data — the on-command's register addresses and
values in the driver's boot order, the DSC configuration fields and their packed PPS payload — committed as
calibration data. Only the data is here: no function, comment, structure or other code text of the GPL sources
is copied. The C-side RC arithmetic in `package/PianoDpu/DpuDsc.h` is written from the VESA DSC 1.1/1.2
specification's field list and formulas (its results are checked byte-for-byte against `packed128` in the host
tests). Nothing here is per-unit: the on-command and the PPS are the same for every piano panel of this variant.
The CSOT 42-02-0a twin panel's bytes (a different ESD D1, a different vendor block, B3 before B2) are not
carried; this unit's panel is the BOE 35-02-0b.

## Format

Text, one item a line, `#` comments, hexadecimal:

```
# nt36532-on-command.tbl
panel NAME                      the panel variant
source PATH SHA256              the driver file the bytes were read from, at the pinned commit
W <dc> [params...]              a DCS write: the DCS command byte, then its parameters (the packet data type follows
                                the length: 0x05 / 0x15 short, 0x39 long write)
D <ms>                          a delay in milliseconds before the next line
```

The order is the boot order (the whole block runs on every prepare after a Sleep In; `W 11` sleep-out + `D 120`
+ `W 29` display-on end it, followed by the PPS on the wire). The wake replay consumes the prefix up to and
excluding the `W 11` line; the B2/B3 rate bytes it sends are the live rate's from `DpuHw.h kModes` (the same
bytes the table lists, which are the 120 Hz boot values).

```
# nt36532-dsc.tbl
dsc                             the configuration section (decimal)
version_major N version_minor N the DSC version in PPS byte 0
...                             one key = value line per configuration field (see the file for the full list)
buf_thresh B1..B14              the 14 RC buffer thresholds (spec values, the PPS carries them >> 6)
range_min_qp|range_max_qp|range_bpg_offset R0..R14   the 15 RC range parameters (offset 6-bit two's complement)
packed128 <128 bytes>           the packed PPS payload, hexadecimal — the bytes that go on the wire
```

`package/PianoDpu/DpuDsc.h` recomputes everything below the line the panel driver itself sets (slice widths,
the RC arithmetic of the VESA formulas) and the host tests require its 128 bytes to equal `packed128` and to
describe the configuration the DPU's own DSC encoders are programmed with (the boot survey's witnessed
`docs/drivers/dpu.md` §2 dsc lines: bpc 10, bpp 8.0, block prediction on, v1.1, picture 3200x2136, slice
800x24, two slices).
