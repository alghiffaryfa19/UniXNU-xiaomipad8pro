# RAM16G R1 region1 GPU memory

## Status as of 2026-11-27

**The region1 GPU tier remains in qualification.** Installed daily **v13.1y12u** uses the 13 GiB XNU window
(13310 MiB measured on v13.1y12l on November 26). The daily boot keeps `piano-extra-ram=0`, `piano-gpu-tier=0`
and `piano-video-extra-ram=0`. The November 26 EFI audit classified 319/322 two-MiB slabs (638 MiB) as non-runtime.
Ownership verification remains open and 0 MiB was released. The 684 MiB mixed 4K Main10 HEVC RAM trial exercised
region0 and XNU backing for video. [Support status](../STATUS.md) · [November 26 memory results](../results-2026-11-26.md#efi-memory-battery-and-video)

### Turnip 0015 private-tier RAM qualification (ram16g-tier3w, 2026-11-27)

On the tablet RAM boot, Turnip 0015 ran with kernel 0077, which loaded three Normal WC `region1` runs for
`PianoA830`'s `A830GpuTier`. All three runs passed both S8 endpoint probes (`self-test ok` × 3,
`pass-mask=0x7`, `fail=0`). The tier reported `mode=1 state=ready` with 870 MiB free.

`piano-tier-workload` (`TW`) stepped through **0 → 2 → 6 → 14 → 30 → 62 → 126 MiB** of private residency.
At peak, `free-mib` fell from 870 to 744, `used-mib=126`, `allocs=6` and `private-req=6`, with `refusals=0`,
`tier-import-denied=0` and `tier-cpu-map-denied=0`. All 126 MiB returned to the pool after exit.
Staged and control readbacks were byte-exact across **1,512 MiB (~1.5 GiB)** of reported copies.
Warm ran 18 iterations (378.0 MiB, GPU time p50 4.71 ms), and hold ran 54 (1134.0 MiB, GPU time p50 4.74 ms).
Both phases recorded `mismatches=0`, `control-mismatches=0` and `errors=0`.

WindowServer held PID 102 through desktop login, Safari (`BR4`), Metal Image (`M`, 30/30), the 3D bench (`RXL`)
and `TW`, with zero WindowServer crashes and zero GPU faults or recoveries. BR4 missed its accelerator-open
marker. The boot log and live kernel records confirmed Safari's GPU connection. The 3D bench issued zero private requests.

- **`TW` (`test/harness`).** Exit 4 reported `require-tier not met: fail-mask=0x2`. The older workload
  (`66ffd6911`) printed `mode=2` to label bit 1 and expected `state=active` from the live sample. The driver
  reported `mode=1 state=ready`. Allocation, residency, release, readback and denial checks passed. The updated
  workload accepts `--require-tier --expect-mode 1` or `--require-tier --expect-mode 2` and requires the selected
  mode with `state=ready` at both reads. The three-sample offline `--tier-report` takes the same option.
- **`RXV` (pre-fix frozen image).** AVC `video-v6` passed 12 phases, then timed out at `cancel-recreate`
  with eight accepted frames and four pending. The frozen image predates `a426ce70` on `main`, which defers
  the `dinv` reply in `PianoVideoVTHost.cpp` until terminal `Demt` dispositions are acknowledged. The fix passed
  all 13 phases on standard-arena RAM `v131y12u-ram1`. [RAM qualification](video-hevc-cancel.md#ram-qualification-2026-11-27)
- **`RXB` (`test/environment`, known `LT-B4`).** `install-chrome-pad.sh` completed and Chrome launched on RAM-backed
  volatile Data, then the tablet reset to ABL at +1719 s. The abort matches the known RAM-Data exhaustion reset.
  Chrome is installed-only. The paired `ram16g-tctl3` control reproduced the reset.

The residency evidence covers this RAM boot. [Workload and verdict](ram16g-tier-crash.md#positive-tier-workload-piano-tier-workload)

### Paired tier-OFF control (ram16g-tctl3, 2026-11-27)

The RAM control (`02f02d50`, `rc=2`, 1557 s) set `piano-extra-ram=0` and `piano-gpu-tier=0`. It reported
`mode=0 state=off`, 0 MiB used and zero kernel 0077 lines. Metal Image passed 30/30, the 3D bench opened
successfully with zero GPU faults, and `RXV4` matched NV12 `bd230ec4`. The same pre-fix `RXV` cancellation
timeout (`V6_TOOL_EXIT=124`) reproduced with the tier off. `a426ce70` on `main` closes that timeout, with
the fix verified on RAM `v131y12u-ram1`. The control also reproduced the volatile-Data Chrome reset,
one Safari H.264 dropped frame and the `RXX` harness path mismatch.
[Tier-OFF results](../results-2026-11-27.md#ram16g-tctl3-tier-off-control-2026-11-27)

## R1 design and admission checks (2026-11-26)

R1 gives eligible Adreno 830 buffer objects (BOs) access to reserved RAM below
XNU's single contiguous RAM window. The captured memory layout has three
candidate ranges totalling 870 MiB after rounding inward to 2 MiB boundaries.
DarwinBoot's live UEFI map determines the reservations. Only GPU-qualified runs
become allocatable.

### Reference path

Ubuntu v1.4.0 pins Linux `83f0f89bed14` in `kernel/source.json`. The Linux and
sheng paths below establish the GPU allocation and mapping model. The 27.3
Metal/IOKit boundary follows the `AGXDeviceUserClient` ABI in
[gpu-userspace.md](gpu-userspace.md). Turnip 0015 opts its internal two-pass image-copy scratch into the private BO contract.
The Android capture has no stock allocator source for this path.

| Step | Ubuntu / sheng reference | Piano R1 |
|---|---|---|
| GPU and SMMU | Linux `arch/arm64/boot/dts/qcom/sm8750.dtsi:2318–2328` identifies Adreno 830 and the GPU SIDs | Same GPU and SIDs. `NativeAdrenoGpuContext` uses the existing CB0 page tables and TLB protocol. |
| BO backing | Linux `drivers/gpu/drm/msm/msm_gem.c:204–245` gets normal pages and builds a scatterlist. sheng's Adreno740 `7487f72` `NativeAdrenoUserClient.cpp:236` starts allocation in its user-client core. | Different source for eligible BOs. `NativeAdrenoMemory::allocateTier` reserves whole slabs, clips the last exposed span to the requested length and falls back through the existing allocation chain on refusal. |
| GPU mapping | Linux `msm_gem.c:505–532` maps the scatterlist. Cached-coherent backing explicitly opts in to cached IOMMU access. | Same scatter/gather principle. `NativeAdrenoVm::attributes` assigns tier BOs non-cacheable leaves. Paged VM pressure and the client cap still count their mapped bytes. |
| CPU view | Linux `msm_gem.c:357–361,1192–1194` sets write combining for WC objects. sheng's Adreno740 `NativeAdrenoPublish.cpp:532` creates a Physical64 descriptor with `withAddressRanges`. | Tier-backed BOs reject user CPU maps and task or scanout aliases. The kernel uses explicit WC mappings for slab zeroing and S8 readback. |
| Admission | Linux GEM obtains already-managed pages. | Different ownership. DarwinBoot reserves the runs before ExitBootServices. PianoA830 validates the handoff and probes both endpoint pages with the GPU before exposing a run. |

### GPU tier controls

The combined analysis gate and RAM-boot reads are in [RAM16G extra RAM](../extra-ram.md).
PianoA830 validates the shared 24-byte records against its physical window and uses bank 1/use 1 only.
Mode 2 additionally tries sub-2 MiB BOs, each occupying at least one slab. Full cached coherence
(`piano-gpu-coherent=2`, upstream `pagani-gpu-coherent=2`) closes the tier. A probe failure closes the affected
run. If recovery or TLB cleanup cannot quiesce the probe, S8 stops before Metal publication.

## Fix-image gate

1. Prepare one 27.3 volatile-Data RAM payload for `ram16g-tier4` with revision `a426ce70` in the PianoVideo build,
   Turnip 0015, the updated `piano-tier-workload` and DarwinBoot patches 0001–0003. Set `PIANO_K27_GPU_TIER_WC=1`
   and `PIANO_K27_ARMDT_OPTIONS=0` for K27 preparation. Set `K27_TREE_TOP` to the baseline patch level
   (default `0066`). Use the printed standalone relink path as `K273_KERNEL`. Build the audit FD with
   `PIANO_EFI_MAP_AUDIT_FD=1` and stage the RAM payload with the builder's `--extra-ram`
   and `piano-efi-map-audit=1` on the loader line. Record image provenance and verify `data-persist=0`,
   `piano-extra-ram=0` and `piano-video-extra-ram=0` in each boot. [RAM image and EFI evidence](../extra-ram.md#fix-image-gate)
2. Qualify `piano-gpu-tier=1` first, then repeat with `piano-gpu-tier=2` on that payload. Use the same KC, FD,
   seed, ADT reservations, observation window and workload in both modes. Require `Normal WC reserved runs 3` and
   `mode=<N> state=ready` with all three S8 runs passing both endpoints (`pass-mask=0x7`, `fail=0`) and 870 MiB
   total (`free-mib + used-mib`). Run the default workload sizes with `--require-tier --expect-mode N` and check
   positive warm and hold copy counts, byte-exact staged and control readback, at least six private requests and
   allocations, at least 126 MiB of private residency, return to within 2 MiB of baseline after exit, and zero
   refusals or new CPU-map/import denials. Use the same `--expect-mode N` in the saved report. The default sizes
   qualify the staging workload in each mode and exercise BO sizes of 2 MiB and up.
3. Keep the desktop and GPU observations for at least 960 seconds in each positive run. Require stable WindowServer
   and loginwindow PIDs, no new client crashes, and zero GPU faults, DEVICE LOST or recoveries. Run Safari, Metal
   Image and the 3D bench, and run `video-v6 --qualify` with standard-arena backing. Require 13/13 including
   `cancel-recreate`, `V6_TOOL_EXIT=0`, four terminal `Demt` dispositions and zero real Iris faults. Omit Chrome
   installation and launch from this RAM payload (`RXB`, `LT-B4`). [VT qualification](video-hevc-cancel.md#ram-qualification-2026-11-27) · [LT-B4](../troubleshooting.md#chrome-resets-a-ram-boot)
4. Retain the successful ExitBootServices map and all 322 slab rows. Compare CMA 128/128, lower DXE 184/186 and FD
   7/8 to the November 26 baseline. Reconcile any changed descriptor, runtime, gap or GOP overlap before signing off
   the EFI audit. Keep owner disposition at HOLD with 0 MiB released. An EFI non-runtime classification supplies one
   ownership receipt. [Slab and owner receipts](ram16g-owners.md#exact-next-host-audit-and-missing-probe-receipt)

### Mode 1 combined RAM qualification (`v131y12u-ram16g-tier4`, 2026-11-27)

Bounded volatile-Data RAM run **`v131y12u-ram16g-tier4`** (`rc=0`, 507 s, 130 PASS / 0 code FAIL; commit `35f04e39`,
kernel `0077r` `a36890fc…`, `efimap` FD `4f81c50b…`, KC `6f5ba4cf…`, Turnip `0015`, image `9a491a92…`, Chrome omitted)
passed all `piano-gpu-tier=1` functional, coexistence, and EFI-audit checks:

- `Normal WC reserved runs 3`, `mode=1 state=ready`, 3/3 S8 endpoint probes (`pass-mask=0x7`, `fail=0`), **870 MiB**
  `region1` total (`758 + 84 + 28 MiB`), `piano-video-extra-ram=0` (`0` slabs).
- `piano-tier-workload --require-tier --expect-mode 1` exited **`0`** and graded **`tier-report PASS`** (`private-req
  0→6`, `allocs 0→6`, `used-mib 0→126→0`, `refusals 0→0`, `cpu-map-denied 0→0`, `import-denied 0→0` across all 10 phases,
  `hold-iterations=36`, `hold-copied-mib=756`, `0` mismatches).
- `video-v6 --qualify` **13/13** (`V6_TOOL_EXIT=0`, `a426ce70` `terminal Demt` / `worker-joined-next 1`, SMMU
  `PASS RXV native-submits=278 stale-snapshots=15 issues=0`), Metal Image **30/30**, `PianoGpuBench` **60 fps**, Safari
  WebGPU (`21.86 fps`, `0` mismatches) + H.264 1080p (`306/0`, `30.54 fps`), `WindowServer` PID `100` unchanged, zero
  gated crashes/faults/panics.
- Complete 322-slab `ExitBootServices` EFI map decoded (CMA `128/128`, DXE `184/186`, FD `7/8`, `gop_overlap=0`, 0 MiB
  released, HOLD preserved).
- **Mode 2 combined RAM qualification (`v131y12u-ram16g-tier4-m2`, 2026-11-27, 132 PASS / 0 FAIL / 0 VOID):**
  paired volatile-Data run (`3ecada19…`, KC `4904fb76…`, `rc=0`, 525 s, Chrome omitted) passed all `piano-gpu-tier=2`
  checks cleanly: `mode=2 state=ready` (3/3 S8 ok, 870 MiB `region1`), `piano-tier-workload --require-tier --expect-mode
  2` `exit 0` & `tier-report PASS` (`0→126→0 MiB`, `756 MiB` copied, 0 denials/refusals across all 10 phases),
  `video-v6 --qualify` **13/13** (`V6_TOOL_EXIT=0`, 0 video faults/watchdog, SMMU `issues=0`), Metal Image **30/30**,
  `PianoGpuBench` **60 fps**, Safari WebGPU (`18.77 fps`, 0 mismatches) + H.264 1080p (`303/0`, `30.24 fps`), 322-slab
  EFI map audit (`HOLD`, 0 MiB released), `WindowServer` PID `102` unchanged, zero gated crashes/faults/panics.
  [November 27 mode-2 results](../results-2026-11-27.md#ram16g-private-gpu-tier-mode-2-qualification-v131y12u-ram16g-tier4-m2)
- **Still open before promotion:** the full >=960 s soak window and combined `0077 + 0076-opt` kernel RAM check;
  installed daily `v13.1y12u` keeps `piano-extra-ram=0` and `piano-gpu-tier=0`.
  [November 27 mode-1 results](../results-2026-11-27.md#ram16g-private-gpu-tier-combined-qualification-v131y12u-ram16g-tier4)

## Round 2 kernel with RAM16G and BH-2

Under `OWNER-1225`, the `v13.1y12w` recipe combines 0075 (47-bit user VA), 0076 (merged boot arguments),
0076-opt (BH-2 `ArmDTPlatform::excludeList()` returns `"('options')"`) and 0077 (Normal WC GPU tier) in one kernel.
This example uses a verified vma2 reference kernel built through patch 0076.
[27.3 kernel preparer](../../tooling/k273/prepare-k27-tree.sh)

```sh
K27_TREE_TOP=0076 PIANO_K27_GPU_TIER_WC=1 PIANO_K27_ARMDT_OPTIONS=1 \
  bash tooling/k273/prepare-k27-tree.sh
```

Use the printed standalone relink path as `K273_KERNEL`. Run both native-kernel checkers on that same kernel
after linking. [47-bit VA checker](../../tooling/k27/check-uva47-kc.py) · [Merged boot-args checker](../../tooling/k27/check-piano-bootargs-kc.py)

The combined recipe is **host-only**. Patch application and synthetic preparation passed for all four flag
combinations. The combined binary (`kernel-k273-0077-opt-s0001-native.macho`, `ca6f21ee…`) has since been built and
verified against `check-uva47-kc.py`, `check-piano-bootargs-kc.py`, `kc27-layout.py`, `0077` WC symbols, and `0076-opt`
`ArmDTPlatform::excludeList()` disassembly.

**RAM qualification PASSED (`v131y12w-combo-qual1`, 2026-11-27): 427 PASS / 0 code FAIL / 0 VOID**, a 1,044 s soak, GPU
tier mode 2 (`piano-tier-workload` 4/4), video `region0` HEVC 72/72 and AVC 13/13 twice, `0/1562` `powerd` errors. The
one FAIL was a tight 5-frame boot-time refresh bound (`test/tight-bound`). It is merged locally and ready for the paired
`v13.1y12w` install; installed daily stays `v13.1y12v` until then.
[Results](../results-2026-11-27.md#round-2-combined-ram-qualification-v131y12w-combo-qual1-owner-1355--owner-1225)

**Owner decision `OWNER-1355` (2026-11-27):** Include the video `region0` buffer (`piano-extra-ram=1` +
`piano-video-extra-ram=1`, the mixed `region0`/XNU arena that passed `ram16g-hevc1` 24/24) in the Round 2 combined
build (**`v13.1y12w`**, alongside GPU tier `region1` + `0076-opt` BH-2 + `0077`). Qualify both `region0` video and
`region1` GPU tier together on the combined `0077 + 0076-opt` kernel RAM run and the `>=960 s` soak (plus the matching
`piano-video-extra-ram=0` control boot if needed), rechecking `IODeviceTree:/options` as `IODTNVRAM` and live battery
health alongside the GPU tier and video gates before promoting Round 2 to disk under `OWNER-1225`. Camera, DSP, Wi-Fi
and the 638 MiB firmware region stay later as planned. [BH-2 fix-image gate](power-bh2-powerd-analysis.md#fix-image-gate)

## Second GPU pool (region0, stage 3; 2026-11-29)

Owner decision 2026-11-29: the general pool that an S3 FD releases outside XNU's window goes to the GPU. It is a second tier pool
next to region1's 870 MiB. Video keeps its 684 MiB.

**Layout.** The pool spans the stage-3 spans of [PianoExtraRam.h](../../package/include/PianoExtraRam.h) and
[region0-allow.json](../../firmware/patches/darwinboot/region0-allow.json) (`"firmware": "S3"` rows):

| span | range | use | what |
|---|---|---|---|
| `fd-kernel` | 0xa7000000..0xb8000000 | GPU | UEFI FD (its runtime slab stays out) + the 256 MiB EfiReserved Kernel load area |
| `dxe-video` | 0xbda00000..0xc7400000 | video | the lowest 154 MiB of the audited DXE heap (modem 274 + CMA 256 + 154 = 684) |
| `dxe-gpu` | 0xc7400000..0xd4e00000 | GPU | the rest of the DXE heap |
| `dxe-tail` | 0xd5200000..0xd7e00000 | GPU | the upper DXE tail |

The never list keeps the fixed edges: the DXE head 0xbd930000..0xbda00000, hwfence plus UEFI descriptor 57
(0xd4e00000..0xd5200000), and Piano_Log 0xd7e00000..0xd8000000. Runtime slabs and inherited-DMA slabs move with the FD, so the FD
leaves them out on each boot, using that boot's final EFI map.

A host model of the publication rule replays the six captured maps (the S4 run and five earlier RAM boots). Each map gives 15 of
the 16 records and a 516 to 518 MiB GPU pool. Below `piano-extra-ram-stage=3` every stage-3 record is refused as `stage`, the same
outcome the never list gave before. Video's pool starts with stage limit 3 (PianoVideo.cpp `gExtra.start(..., 3)`): at stage 3 with
`piano-extra-ram-any=3` the 684 MiB arena is modem 274 + CMA 256 + `dxe-video` 154 and takes nothing from XNU
(`RAM16G HEVC mixed boot self-test PASS: reserved 684 MiB region0 684 MiB XNU 0 MiB`); VideoHw.h `extraArenaPa` admits pages of
those three runs. With the 0002 FD or a lower stage nothing changes (the modem run only).

**GPU side.** [A830GpuTier.h](../../package/PianoA830/adreno830/A830GpuTier.h) takes up to 16 runs: region1 first, then region0.
The pass-mask bits 0..2 stay region1's.
- A refused region0 GPU record closes pool 2 only. Region1 keeps working.
- Every pool-2 slab passes a CPU pattern test through a write-combined view, then carries a canary until its first allocation. A
  failed slab is left out.
- A canary hit, whether at allocation or in a scan, quarantines the slab and closes pool 2 for the boot.
- Allocation fills region1 first, then region0, and can cross segments. `machdep.piano_gpu_tier_pool2=3` (pool 2 first,
  `private/host-checks/20261129-extra-ram-plan/TIER-FILL-IMPL.md`, local) reverses the order per allocation: new tier
  allocations try pool 2's runs before region1's and fall back to region1 when pool 2 cannot take the size; existing
  allocations are untouched; `=1` restores region1 first.
- Tier BOs get the same non-cacheable GPU leaves, CPU-map refusal and import-alias denial in both pools.

**Kernel side.** k27 [0089](../../patches/k27/0089-k27-gpu-tier-region0-normal-write-combining.patch) gives the region0 GPU
runs 0077's Normal WC. A bad region0 record drops region0 only.

**Controls.**
- `piano-extra-ram-stage=3` must be on the loader line (DarwinBoot) and in the boot args (the kexts).
- `machdep.piano_gpu_tier` appends `stage= pool2-records= pool2-stage-skipped= pool2-refused= pool2-runs= pool2-open= pool2-mib=
  pool2-free-mib= bad-slabs= canary-slabs= canary-hits= canary-scans=` and, last, `order=` (r1/p2) and `pool2-used-mib=`
  (pool 2's in-use MiB; appended only, the older keys keep their positions).
- `machdep.piano_gpu_tier_pool2` (root): write 0 to close pool 2, 1 to open it (refused after a canary hit) and restore the
  region1-first order, 2 to scan the canaries now (EIO on a hit), 3 for pool 2 first (opens pool 2, refused after a canary hit;
  reads back 3 while pool 2 is open; one `gpu tier: allocation order <region1-first|pool2-first>` console line per change).

**Host tests.**

| test | covers |
|---|---|
| `test_a830gputier` | parsing, ordering, slab test, canaries, quarantine, the switch, the pool-2-first order and its region1 fallback, 3000 churn rounds across both pools |
| `test_tier_boalloc` | BoAlloc, BoMap and BoFree with region0 segments; zeroing; alias denial; switch fallback; the pool-2-first order through BoAlloc |
| `extra_ram_host` | the stage-3 classes |
| `test-piano-gpu-wc.py` | 0089 against pool 2 |
| `region0_allow_check.py` | the S3 rows and 0089's table |

**Firmware side: DarwinBoot [0005](../../firmware/patches/darwinboot/0005-DarwinBoot-stage-3-post-ExitBootServices-extra-ram.patch).**
- `piano-extra-ram-stage=N` (loader line) is honoured up to 3; absent = stage 1 (the records an 0002 FD publishes), 0 = none.
  Stage 2 adds the CMA block (pre-ExitBootServices, conventional memory reserved).
- Stage 3: after a successful ExitBootServices, `DarwinExtraRamPostEbs` (ExtraRam.h, pure: no boot service, no output) walks the map
  that call took. It publishes whole slabs of the four stage-3 rows covered by types 1/2/3/4/7 without `EFI_MEMORY_RUNTIME`, or by one
  type-0 descriptor inside the Kernel load area; never a slab of the window or one holding inherited DMA. Adjacent slabs of a row
  make one record; at most 16 records (the smallest GPU records are dropped first, a video record never for a GPU one).
- Inherited DMA: the DWC3 event buffer (GEVNTADR/GEVNTSIZ) and the UFS transfer and task lists (UTRLBA/UTMRLBA, the slot counts from
  CAP), read before and after ExitBootServices, each block only when the GCC shows its GDSC on and its bus clocks running, and only
  through a page the MMU maps as Device (before ExitBootServices a missing page is added to the GCD as MMIO and mapped uncached).
  After ExitBootServices a controller still running (DCTL.RS) or a UFS doorbell set means unknown; unknown publishes no slab of the
  DXE heap (the FD and Kernel area still go out).
- With stage >= 2 every published run is cleaned and invalidated to PoC by PA after the MMU and the data cache are off
  (`DarwinEnterExtra`, Entry.S): UEFI used the memory cacheable, the consumers map it non-cacheable, and nothing cacheable runs after
  the clean.
- Host tests: `Test/extra-ram.c` (runtime, gap, type, Kernel-area split, window, DMA across a slab boundary, DMA unknown, malformed
  map, budget, exactly 16), `Test/test-extra-ram-adt.py` (the stage argument), `check-darwinboot-efi-map.py` (0005's branch of the
  ExitBootServices loop); `tooling/firmware/test-darwinboot-extra-ram.sh` runs them all.

**Status.** Built (RAM-proof FD with the EFI-map recorder and the boot_a candidate without it); a replay of the six captured final
maps through the compiled `DarwinExtraRamPostEbs` gives the host model's 15 records on each (GPU pool 2 516 to 518 MiB). Not yet run
on a tablet: RAM proof first, boot_a only after it.
