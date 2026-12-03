# PianoDpu

piano's display processor for native macOS 27: the SM8750 MDSS / DPU 12.0 that scans the boot framebuffer out to the NT36532 panel
through two bonded DSI 6G controllers. **Level 1**: a read-only survey of what the boot stages left driving the panel, so that the
zero-copy flips (B1b), refresh switching (B1c) and Night Light (B1d) start from measured facts. **Level 2 (B1b)**: the zero-copy
flips, a ladder of four steps (`piano-dpu-flip=1..4`), the last of which serves NativeGopDisplay (`native-gop-display-flip=1`).

- `piano-dpu=1`: the display clocks first (nothing of MDSS is loaded unless GCC's display AHB, the MDSS GDSC, its AHB and the MDP
  clock are on), then every pipe, CTL, layer mixer, DSPP (PCC/GC), MERGE_3D, DSC encoder, INTF and both DSI controllers; the panel ID
  pin; the apps SMMU's entries and bank for the DPU's streams 0x800-0x803; the refresh measured from INTF1/INTF2's frame counters
  read twice; the path and what a zero-copy flip would write. Every MMIO access is a load; no store at all. NativeGopDisplay is not
  touched. `piano-dpu-ahb-vote=1|2` (`DpuAhbVote.h`) adds the one register level 1 may write, GCC_DISP_AHB_CBCR, before the survey,
  under PianoA830's GCC vote lock: 1 its enable if clear and the gate's GCC check by Linux's rule (enabled and hardware-gated counts
  as on, as the tablet reads it), 2 also hardware gating off (forced on, CLK_OFF must clear); undone after the survey unless a later
  stage reads MDSS.
- `piano-dpu=2`: level 1, then B1b on the same thread: the pipes the survey found on the boot framebuffer re-pointed by their
  source address and stride with one CTL flush, latched at the next frame (the vsync interrupt, SPI 83, enabled only around a flush);
  step 1 re-flushes their own addresses, step 2 shifts the boot framebuffer by 64 rows for 2 s, step 3 reprograms the DPU stream's own
  SMMU bank in place (identity blocks for 2-4 GiB plus four 32 MiB windows below 2 GiB, never moving the stream) and shows a test
  pattern through a window, step 4 maps each IOSurface NativeGopDisplay hands over into a window and flips to it. Any missed latch,
  SMMU fault or underrun puts the boot framebuffer back, the bank as found, and turns flips off for the boot (NativeGopDisplay copies).
- `piano-dpu-clean-skip=1` opts step 4 into strict clean handling and an acquisition clean for verified write-combined backings.
  The flip summary and `machdep.piano_dpu_snapshot` report the clean counters. See the [M2 RAM-boot read list](../../docs/drivers/dpu-m2-analysis.md#ram-boot-read-list).
- Writing slices, each inert without its own argument (and all on top of `piano-dpu` >= 1): `piano-dpu-refresh=plan|60|120|auto`
  (B1c: 120 <-> 60 Hz by the vertical front porch, verified, reverted on an anomaly, an idle policy), `piano-dpu-pcc=1|2` (B1d: Night
  Light in the DSPPs' PCC from macOS's colour matrices), `piano-dpu-panel=1` (B1e: the panel's light sleep with display sleep over the
  DSI command FIFO, master-first shared CTL handoff). One thread, its own page maps and a store guard that cannot reach TLMM.

Design, hardware facts, the staged plan, the boot arguments and the test plan with the expected lines: `docs/drivers/dpu.md`.

| File | What |
|---|---|
| `PianoDpu.cpp` | the IOService on IOPlatformExpertDevice; the survey thread, its log lines and the `piano-dpu-survey` property; level 2 hands over to `DpuFlip.cpp` and forwards `callPlatformFunction` |
| `DpuSurvey.h` | portable: what level 1 reads (no store in the file), the clock gate, the decoders, the path and route verdicts, the walk |
| `DpuAhbVote.h` | portable: `piano-dpu-ahb-vote`, the GCC display AHB branch's enable / hardware gating under the GCC vote lock, and its undo |
| `DpuHw.h` | the facts, each with its source, including the blocks level 1 does not read |
| `DpuSmmu.h` | portable (B1b): the DPU's SMMU bank in place: geometry and plan (stage 1 or 2 from the bank), the table and windows, the enable and its exact undo, the TLB sync, the window slots |
| `DpuFlip.h` | portable (B1b): the flip path from the survey, program and latch, the ladder steps, the `PianoDpuFlip` service, the reverts, the rate-limited log |
| `DpuFlip.cpp`, `DpuFlipKernel.h` | B1b's kernel side: MMIO and SMMU pages, SPI 83, table and surface memory, cache cleans, the test pattern, the watch, the boot arguments |
| `DpuClean.h`, `tests/dpu_clean_host.cpp` | effective page-attribute predicate, initialized-backing epoch, strict fallback and host tests |
| `PianoDpuFlipClient.h` | the `PianoDpuFlip` request NativeGopDisplay sends (header only, no link dependency) |
| `tests/dpu_host.cpp` | host tests of level 1 against register models (the gate, what is and is never loaded, decoders, verdicts, SMMU, walk) |
| `tests/dpu_flip_host.cpp` | host tests of B1b against DPU/MDSS/SMMU/RAM models (`dpu_flip_host N` prints step N's lines) |
| `DpuSlices.h` | portable: what B1c/B1d/B1e share: the Io, the store guard, the live path, frame edges, line windows, latches, the rate |
| `DpuRefresh.h`, `DpuPcc.h`, `DpuPanel.h` | portable: B1c's switch and policy, B1d's conversion and stores, B1e's DCS FIFO packets and sleep/wake (bit 4: the on-command + PPS replay of `data/panel`) |
| `DpuDsc.h` | portable: our own VESA DSC 1.1 PPS packer over the committed panel configuration (`data/panel`, `PanelTables.h` generated); byte-checked in the host tests |
| `DpuSlices.cpp` | the slices in the kernel: arguments, the worker thread, page maps, the platform functions NativeGopDisplay calls |
| `tests/dpu_model.h`, `tests/dpu_{refresh,pcc,panel}_host.cpp` | a timed register model and the slices' host tests |

Build: `tooling/k27/build-native-piano-dpu.sh` (all host tests, the objects, the import check). PianoDpu is in
`configs/k27-native-kexts.txt` and inert without `piano-dpu`. Sources and licences: `UPSTREAM`, `LICENSE` (BSD-2-Clause-Patent).

## RGB desktop scaling on bonded DSI

`piano-dpu-scaler=0` disables the feature for the boot. The default is `1` on the serving B1b path. A swap qualifies when layer 0 covers
its entire source surface and targets the entire 3200×2136 panel. NativeGopDisplay composes the source and cursor into the reserved
splash buffer using source coordinates, then presents it through VIG0 and VIG1. The left pipe takes `floor(width / 2)` pixels. The
right pipe takes the remainder. Both pipes keep their inherited panel output rectangles. PianoDpu validates the crossbar, both
half widths and ratios, the pitch, and the reserved backing size before programming either pipe. An unqualified swap uses the
legacy presentation path. A transition back to native restores the captured firmware words at the latch. Routine native flips
perform the original address, stride and format writes. The fixed-size v1 shot interface returns `ENOTSUP` while the splash holds
a scaled composition. With `piano-dpu-snapshot=1`, `sudo sysctl -n machdep.piano_dpu_snapshot` reports live `scaler VIG0` and
`scaler VIG1` register words on the qualified, awake path.

The comparison uses upstream Linux `d06ce6f1eb5eeffd4ebcfde345dc34a98131d106` as a register reference.
[SM8750 catalog](https://github.com/torvalds/linux/blob/d06ce6f1eb5eeffd4ebcfde345dc34a98131d106/drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_12_0_sm8750.h),
[common catalog](https://github.com/torvalds/linux/blob/d06ce6f1eb5eeffd4ebcfde345dc34a98131d106/drivers/gpu/drm/msm/disp/dpu1/dpu_hw_catalog.c),
[plane](https://github.com/torvalds/linux/blob/d06ce6f1eb5eeffd4ebcfde345dc34a98131d106/drivers/gpu/drm/msm/disp/dpu1/dpu_plane.c),
[SSPP](https://github.com/torvalds/linux/blob/d06ce6f1eb5eeffd4ebcfde345dc34a98131d106/drivers/gpu/drm/msm/disp/dpu1/dpu_hw_sspp.c),
[SSPP header](https://github.com/torvalds/linux/blob/d06ce6f1eb5eeffd4ebcfde345dc34a98131d106/drivers/gpu/drm/msm/disp/dpu1/dpu_hw_sspp.h),
[scaler utility](https://github.com/torvalds/linux/blob/d06ce6f1eb5eeffd4ebcfde345dc34a98131d106/drivers/gpu/drm/msm/disp/dpu1/dpu_hw_util.c),
[CRTC](https://github.com/torvalds/linux/blob/d06ce6f1eb5eeffd4ebcfde345dc34a98131d106/drivers/gpu/drm/msm/disp/dpu1/dpu_crtc.c),
[CTL](https://github.com/torvalds/linux/blob/d06ce6f1eb5eeffd4ebcfde345dc34a98131d106/drivers/gpu/drm/msm/disp/dpu1/dpu_hw_ctl.c).

| Linux file and lines | PianoDpu file and lines | Comparison |
|---|---|---|
| `catalog/dpu_12_0_sm8750.h:54–84`, `dpu_hw_catalog.c:229–236,356–357` | `DpuHw.h:62–75`, `DpuScaler.h:7–10` | Same VIG0/VIG1 bases and QSEED3 v3.4 at VIG + `0xa00`. |
| `catalog/dpu_12_0_sm8750.h:18`, `dpu_plane.c:886,908–946,951–970` | `DpuOverlayPlan.h:13,62–103` | Same 8192-pixel input line limit. Different split policy. Piano has one pre-staged solo pipe per half, an integer split and the firmware's global output coordinates. Linux can allocate additional pipes and uses mixer-relative coordinates. |
| `dpu_hw_sspp.c:446–470`, `dpu_hw_sspp.h:357–379` | `DpuOverlayPlan.h:49–54`, `DpuScaler.h:22–24,43–52` | Same rect-0 source and output words. Piano qualifies solo VIG RGB. |
| `dpu_plane.c:38–39,441–476`, `dpu_hw_util.c:356–368` | `DpuScaler.h:13–17,43–52` | Same truncated Q21 source/destination steps and 4/2 preload. RGB uses identical phase steps in both component groups. |
| `dpu_plane.c:535–541`, `dpu_hw_util.c:338–354` | `DpuScaler.h:25,51–52` | Same zero initial phases for whole-pixel origins. Piano uses the four v3.x init registers. The legacy packed `0x1002` variant is outside this implementation. |
| `dpu_plane.c:482–489`, `dpu_hw_sspp.h:80–85`, `dpu_hw_util.c:300–309,376–388` | `DpuScaler.h:11–12,51–52` | Same RGB bilinear selector 3, 8-bit input bit, blend bit and scaler enable. YUV, DX and per-pixel-alpha scaler modes are outside this implementation. |
| `dpu_plane.c:462–468,482–483`, `dpu_hw_util.c:317–324,370–374` | `DpuScaler.h:27,45–52` | Same RGB, UV and destination size words. No chroma subsampling in this path. |
| `dpu_plane.c:487,535–541`, `dpu_hw_util.c:326–336` | `DpuScaler.h:11–12,48–52` | Same default RGB behavior. LUT upload, direction detection and detail enhancement are disabled. |
| `dpu_plane.c:492–509,553–562`, `dpu_hw_sspp.c:347,373–427` | `DpuScaler.h:11,24,48–52` | Same software pixel extension override with zero extra fetch/repeat and source extent as the required pixels. |
| `dpu_plane.c:1490–1495`, `dpu_hw_sspp.c:430–440`, `dpu_crtc.c:431–435`, `dpu_hw_ctl.c:180–199` | `DpuFlip.h:401–427,491–512,1037–1110` | Same SSPP-before-flush dependency and VIG bits 0/1. Piano stages both pipes before one flush and waits for CTL acceptance and a bonded frame edge. |
| `dpu_plane.c:478–480`, `dpu_hw_util.c:297–298,376–388` | `DpuFlip.h:401–425,491–512` | Different RGB bypass sequencing. Linux writes an op-mode word for identity. Piano leaves routine native geometry untouched and restores the saved firmware words on exit from scaling. |
| `dpu_plane.c:437–439,447–468,974–980` | `GopDirectScanout.h:107–113` in NativeGopDisplay | Missing generalized rotation, fractional crop and chroma handling. The driver accepts a whole integer RGB desktop surface for this feature. |
