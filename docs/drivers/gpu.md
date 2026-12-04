# GPU: Adreno 830 (PianoA830 = Adreno830 + piano's board glue; Metal side = AdrenoMetal plugin + Turnip on ABI v2)

## Daily status (2026-11-27)

- **Installed v13.1y12q.** Adreno 830 runs WindowServer and Metal apps with the Android-aligned 14-level frequency curve
  up to **1100 MHz** and the default docked skin-temperature table. The daily configuration uses **4 KiB paged GPU memory**
  capped at **7168 MiB**, with no fixed pool, and **64 client windows of 4 GiB** in a 256 GiB aperture, with a 1 GiB per-object
  limit. The November 26 installed v13.1y12l check recorded no GPU open refusals or page faults and passed **30/30** graded
  ImageIO, Core Image on Metal, MetalKit texture and Quick Look paths, including the 4032-pixel JPEG and HEIC cases.
  [Support status](../STATUS.md) · [Docked table default](../../package/PianoA830/board/PianoA830.cpp) · [November 26 Metal results](../results-2026-11-26.md#core-image-and-metal)
- **Sustained Metal 3D on installed v13.1y12q, November 27.** The ten-minute Goal 12 run on `inst-y12q-obs4` completed
  **35,985 frames at 59.98 fps**. The GPU sustained **967–1050 MHz** with **zero recoveries or faults**. Drawable
  `presentedTime` was unavailable (`presented=0`), so FPS measures Metal completions.
  [Full benchmark and SSH wrapper outcome](../results-2026-11-27.md#sustained-metal-3d-installed-v131y12q)
- **Chrome on installed v13.1y12q, November 27.** With no GPU, WebGPU or sandbox flags, **6/6 WebGPU contexts** opened on
  `qualcomm` / `adreno-8xx` with `fallback_adapter = false`, correct compute results and exact pixel readback. **WebGL 2 reached
  37.89 fps** at 3200 × 1738 through ANGLE Metal. All 17 Chrome processes reported secure V8 sandbox mode.
  [November 27 Chrome results](../results-2026-11-27.md#chrome)
- **Extra RAM.** The daily system uses a 13 GiB memory window (13310 MiB). The November 26 RAM EFI audit released **0 MiB**
  and awaits owner verification. Qualification of the extra-RAM GPU tier and driver pools is still pending.
  [November 26 memory results](../results-2026-11-26.md#memory) · [EFI audit](../results-2026-11-26.md#efi-memory-battery-and-video) · [Extra-RAM GPU tier](ram-extra.md)

Chrome on RAM boots remains pending.
[November 27 results](../results-2026-11-27.md) · [Support status](../STATUS.md)

## Hang recovery and render-server replacement

A watchdog or CP report holds submissions. The recovery worker closes connection admission before resetting the GPU. A sleeping fence waiter wakes and can retry. Once the GPU stops, the first outstanding submit identifies the culprit by connection token. That token matters because the kernel and the render server share queue range zero. Only the owning connection gets device loss. Replay preserves innocent fences and uses fence-only packets for later work of the lost context. An unsafe replay plan, failed reset or exhausted restart budget goes through final loss.

| Comparison | Qualcomm KGSL | Linux msm | PianoA830 |
|---|---|---|---|
| Same — fault attribution and snapshot | Records a context fault, snapshots and applies the guilty-context policy. [adreno_hwsched.c:2180–2205](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_hwsched.c#L2180-L2205) | Looks up the stalled submit and increments its queue fault count. [msm_gpu.c:511–550](https://github.com/yzddmr6/linux-sm8750/blob/d9d5ae101a165f681bc870ee54938ac351a16634/drivers/gpu/drm/msm/msm_gpu.c#L511-L550) | Captures BR/BV and SMMU state. A client hang invalidates the owning connection. |
| Same — preserve innocent work | Retires completed or invalid-context commands and resubmits eligible commands. [adreno_hwsched.c:1828–1865](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_hwsched.c#L1828-L1865) | Advances the hung ring by one fence, retires the culprit and resubmits the remainder. An unusable VM supplies zero commands. [msm_gpu.c:599–641](https://github.com/yzddmr6/linux-sm8750/blob/d9d5ae101a165f681bc870ee54938ac351a16634/drivers/gpu/drm/msm/msm_gpu.c#L599-L641) | Restarts at the culprit fence and replays other contexts in order. |
| Different — reset and throttle | Can request a context soft reset, throttle faults, or cold-boot the GMU and replay. [adreno_hwsched.c:2083–2094, 2303–2320](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_hwsched.c#L2303-L2320) · [adreno_gen8_hwsched.c:1584–1632](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_gen8_hwsched.c#L1584-L1632) | a6xx_recover performs the hardware reset under the worker's retirement/replay sequence. [a6xx_gpu.c:1635–1684](https://github.com/yzddmr6/linux-sm8750/blob/d9d5ae101a165f681bc870ee54938ac351a16634/drivers/gpu/drm/msm/adreno/a6xx_gpu.c#L1635-L1684) | Forces off and restarts the GMU/CP. Two charged hangs block new opens by that application name. A third hardware hang within 60 s triggers final loss. |
| Missing — firmware attribution and compositor slots | Gen8 can obtain context IDs from the firmware fault packet. [adreno_hwsched.c:2246–2268](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/adreno_hwsched.c#L2246-L2268) | DRM uses submit queues and VM references. [msm_gpu.c:531–556](https://github.com/yzddmr6/linux-sm8750/blob/d9d5ae101a165f681bc870ee54938ac351a16634/drivers/gpu/drm/msm/msm_gpu.c#L531-L556) | Infers the owner from the stopped single ring. WindowServer's reserved slot is local policy. Reopen retries releaseAll on closed connections under the registry lock before a replacement can acquire slot 0. |

Before the first recovery, opens and closes follow the kext12 slot policy. The first render-server open takes slot 0 and its mailbox. After a clean close the same PID can immediately acquire both again. A persistent slot-0 orphan gets one zero-timeout teardown attempt and a busy result. Only an orphan that participated in a completed reset can extend the replacement wait. The render open/close console records identify the connection and slot, sleeps, teardown status and producer/mailbox grants. Physical panel publication separately requires NativeGopDisplay to verify the DPU mode during framebuffer startup.

The release watchdog defaults to 10 s on this board. An explicit `piano-gpu-hang-ms=0` selects the shared 2 s default. The latest `GPU recovery event` in `machdep.piano_gpu_recovery` includes the outcome, cause, reason, culprit PID and name, captured fault address, elapsed microseconds, innocent submits replayed and orphans freed during reopen. The unified log emits up to eight such lines per minute. An unknown address means neither captured context bank reported a fault. An unknown owner means the driver could not attribute the event. The existing `machdep.piano_gpu_recovery_replay=0` selects the legacy fail-all-in-flight policy for a hang. The default is 1.

## Host audit for OWNER-GOAL-GPU-1650 (2026-11-28)

The daily profile keeps `piano-gpu=2 piano-gpu-daily=1 piano-gpu-user-vm=1 piano-gpu-r3b=1`.
The board supplies the hang interval to both watchdogs and bounds it to 1000–60000 ms. The audit exercised 10000 ms and three
wire workers. The docked thermal table, qualification limits and external ceiling slots retain their existing settings.

| Path | Finding and repair |
| --- | --- |
| Command ring and fences | The submit lock serializes client context selection, job references and WPTR publication. The ring reserves a gap and publishes both spans of a wrapped write before ringing the doorbell. On 32-bit rollover the ring now advances from `0xffffffff` to 1. Fence 0 is reserved by ABI v2. Wait validation, retry, fault attribution, replay and retirement accounting handle that transition. The display reads the current hardware completion word, since an old cached observation can compare as newer after half a counter cycle. |
| Client VM and teardown | PianoA830 uses one GPU SMMU context in CB0 with ASID 1. Each connection gets a VA window, a queue range and a CP context token. `piano-gpu-user-vm=1` selects pageable named-entry backing for user BOs. A job holds its BOs until CP retirement or confirmed reset. Retirement now clears the matching BO fence watermark so a long-idle BO remains releasable. An interrupted close can leave a core and its window with the orphan reaper until the last fence retires. Unmap publishes the removed leaves, invalidates by page or ASID and waits for TLBSYNC before freeing backing. A separate trim invalidates the ASID and syncs before recycling unlinked tables. Runtime map, unmap and trim hold CX access across those transactions. Full CX collapse restores the SMMU contexts and routes before GMU restart. |
| Wire workers | Close publishes cancellation before taking the connection lock and wakes fence sleepers. An allocation stops claiming new parts on cancellation or the first prepare failure. It joins every prepare already started, completes the successfully wired parts, then releases the descriptors. Failure to prove release keeps the affected backing quarantined. |
| Watchdog, GMU and DCVS | Recovery closes admission, drains host register and table access, checks force-off and GX-off proof, initializes HFI, and resets the CP ring before replay. A timed-out register or table operation, failed force-off, failed HFI init or failed ring reset leaves the device lost and preserves backing whose safety is uncertain. A successful daily recovery starts at the qualification low vote, carries the acknowledged GMU vote into DCVS, and can replay innocent jobs with their original fences. Existing restart and external thermal ceilings still bound the next vote. |

The sanitizer fixtures exercise four concurrent client cores through 120 submission bursts, ring and fence rollover, a simulated
abrupt close with a pending job, delayed teardown, TLB sync and VA reuse. The replay fixture triggers the watchdog at 10 seconds on
either side of rollover and checks a capped restart, innocent-client replay and fresh work after recovery. The wire fixture blocks
all three workers, cancels a client during prepare, injects an allocation failure in another batch and accounts for every descriptor.

The full PianoA830 runner and targeted reruns validated 60 Adreno checks in each configuration (upstream and macOS) with
ASan/UBSan and warnings treated as errors. All nine board suites and both macOS policy checks passed. The ABI v2 host handshake
passed, and the SM8750 power test caught all 26 injected mutations. The arm64e kext built and linked against the macOS 27.3
mac17j collection with 505 kernel imports and four family imports resolved, and zero problem slots in the 272-slot IOAccelerator
vtable check. The runner records four known input differences per configuration. The register comparison needs the unpublished
Mesa export, and three upstream firmware tests expect 13T firmware. The build verified all four Piano firmware pins. The optional
upstream kernel archive check needs its own UniXNU build tree.

### Metal and Turnip bridge

| Path | Host audit |
| --- | --- |
| IOKit ABI v2 | The direct and NTNL transports now reject successful replies of the wrong size. ABI v2 still uses a 3,104-byte Submit and a 64-bit wire fence constrained to nonzero 32-bit values. The layout tests check field offsets, sizes, selector lengths and independent capability bits. The IOKit handshake submits 256 commands, retires them at depth three and rejects a 416-byte v1 Submit. |
| Fences and reset | Darwin publishes a resolved sync and its fence atomically. An empty submit inherits the queue's full unsigned fence, including values above `0x7fffffff`. Wait-any returns device loss on a failed fence and polls each sync once per pass. Pending submission waits check the device-loss latch between short condition waits. The software CP test exercises multi-frame fence reuse, a pending empty submit, and a wait that observes an injected reset status. |
| BOs and IOSurfaces | The frontend locks and retains the IOSurface per import attempt, holds active texture generations through completion, and drops idle cache retains outside the import lock. Turnip defers release until the fence retires and keeps the IOVA reserved when BO cleanup is uncertain. A short successful CPU view now unmaps before the lease is returned. Connection loss during allocation, import or map propagates as device loss without capacity retries. Frontend drawable callbacks present only after a successful command; refusal still releases owners and delivers the command error. |
| WindowServer and WebGPU | The software-CP plugin test exercises render, compute, blit and IOSurface churn in desktop and smaller client windows. The family and cache fixtures cover the browser image allowlist and the sandboxed cache fallback. Host tests exercise these paths through the plugin and kernel ABI. Live WindowServer, Chrome and Safari behavior remains part of the image gate. |
| Frame times | The display probe reports distinct positive presentations, nearest-rank percentiles, histogram, estimated missed slots and stalls. The sustain grader derives each ten-second completion window from callback times, carries the gap across window boundaries and reports drawable cadence separately. The saved PianoGpuBench CSV can be regraded without its mixed GPU-end/completion fallback or duplicate presentation timestamps. |

[Userspace build and tests](gpu-userspace.md#metal-bridge-host-audit) · [Frame-time probe](../tools/frametime.md) · [Sustained 3D grader](../tools/metal-sustain.md)

## Fix-image gate

**HOLD under OWNER-1037.** The bridge audit used host-only fixtures and incremental relinks. The available Rust bridge archive
still embeds compile-time source paths, so the updated staging gate requires a path-remapped archive and a fresh bundle check.
Hardware qualification needs matched control and fix-image evidence:

- Capture at least 60 seconds of distinct positive drawable timestamps at 60 Hz. Apply the [frame-time gate](../tools/frametime.md#proposed-goal-12-gate)
  to p50, p95, p99, maximum interval and missed slots. Keep both scanout links and the in-run DPU new-surface cadence as corroboration.
- Capture the undisturbed ten-minute textured Metal 3D run with frame CSV, console markers, verified process exit, and before/after
  GPU recovery counters. Keep completion and presentation cadence visible and require zero unexpected hangs, resets, SMMU faults or
  fence stalls. The historical 30 fps sustain floor alone cannot establish steady 60 Hz presentation.
- In a separate mixed-load run, compare WindowServer, Chrome and Safari WebGPU while Metal 3D is active. Reopen browser or Metal
  clients and check that mappings, wired bytes and orphan slots return to baseline. Test deliberate timeout recovery separately,
  require a fresh client to complete work, and verify GPU and bus votes against active thermal ceilings through sleep/wake.

## Historical bring-up notes

The design, boot arguments, test plans and measurements below describe the builds under test at the time.

Status 2026-11-11: `package/PianoA830` is in the native kext list (`configs/k27-native-kexts.txt`), inert unless `piano-gpu=N`.
Late on 2026-11-11, built and host-tested, not run: the GPU's part of a system suspend (`piano-gpu-suspend=1`), the LLCC island slice
(read at every GPU boot; `piano-llcc-island=1` programs it), one ceiling slot per caller (§8).
On the tablet: the read-only survey (piano-gpu=1, 07:12), S1..S10 all ok on the first full run (`GPU RUN 160M`, 44-53 C), and with
the NativeAdrenoMetal plugin (Turnip on ABI v2) in the seed **the macOS login screen composited by WindowServer on the A830**
(camera, about 3.5 min into the boot).

### 1. Purpose and gate

GPU-composited macOS desktop (WindowServer/Core Animation on Metal) on the real A830 instead of the VM's virtio tunnel. Gates
**M5** (plan §5). Until then WindowServer composites in software into the GOP framebuffer (display.md, soft-metal.md).

### 2. Hardware facts

| Item | Value | Source | State |
|---|---|---|---|
| GPU | A830, Gen8, chip id `0x44050001` | boot DT `compatible = "qcom,adreno-44050001"`; survey | verified |
| SoC | SMEM socinfo **639**, feature code 2 (13T: 618) | survey S0; boot DT `qcom,msm-id 0x100027f`; stock DT lists 618/639 | verified |
| Speed bin | fuse `0x221c8138` bits 8:0 = **0xe8** = KGSL bin 2 (14 levels to 1100 MHz) | survey S0 | verified |
| Windows | GPU `0x3d00000+0x40000` (boot DT: +0x6d000), RSCC `0x3d50000`, CX_DBGC `0x3d61000`, CX_MISC `0x3d9e000`, GMU `0x3d37000+0x68000` (KGSL base; boot DT `gmu@3d6c000+0x32000` inside), GMU AO `0x3d40000`, GPU_CC `0x3d90000+0x9800`, GCC `0x100000`, SMMU `0x3da0000+0x40000` | `package/PianoA830/board/PianoGpuInputs.h` | verified (DTs) |
| Interrupts (INTID) | GPU 332, cx_host 112, GMU hfi 336 / gmu 337, SMMU global 706 + CB 710..713 (25 banks), SCM wait queue 994 | same | verified (DTs); unused: polled |
| Streams | GPU SID 0, LPAC SID 1, GMU SID 5 | boot DT iommus | verified |
| Reserved | cmd-db `0x81c60000+0x20000`, SMEM `0x81d00000+0x200000`, ZAP `0x9b09a000+0x2000` (all no-map) | boot DT | verified; ZAP readable before PAS (survey) |
| RPMh | apps RSC DRV-2 `0x16520000`, v3, NTCS 8, NCMD 16, TCS 0..2 idle at hand-over | survey | verified |
| Power state at hand-over | GCC GPU_CFG_AHB on (0x88000003), GPLL0 locked, GPU votes clear; GPU_CC: CX GDSC collapsed (CX_GDSCR 0x0222f801), PLL0 off (L 0x440000), GMU/HUB RCGs off, AHB/CX_GMU/SMMU-vote branches off | survey | verified: GPU fully off, as the 13T's cold state |
| Firmware | `gen80000_gmu.bin` (= 13T), `_sqe.fw`, `_aqe.fw` (piano builds), piano-signed `gen80000_zap.mbn`; pins in `board/piano-gpu-firmware.json` | stock vendor_a/odm_a copies | verified (S0 "FW ok") |

### 3. Ubuntu as the specification

Linux `drm/msm` (a8xx), KGSL and `clk/qcom` (GPL-2.0) are read as specification only; nothing is copied. Adreno830's `A830Regs.h` and
the generated `A830HwInit.h` are register facts as upstream ships them. piano's two device trees are the board input (§7).

### 4. UniXNU template to build on

**Adreno830** 1a13210 (MIT), the 13T's whole A830 kernel driver (S0-S10 and a GPU desktop under iPadOS on the same SoC and Gunyah),
with **ArmSmmu4K** 3ba9245 (the revision it was tested with) and **AdrenoPM4**; board glue derived from **UniXNU-Pagani_SM8750**
25b1109 (`PaganiGpuBoard.cpp`, the inputs generator, the firmware embed); the macOS accelerator from the VM-era GPU
kext. Provenance, hashes and every changed file: `package/PianoA830/UPSTREAM`.

macOS-27 deltas (compiled only with `-DADRENO830_MACOS`; host tests build both ways):
- S9 without the iPadOS-only staged `IOAcceleratorES`: `native_adreno_publish` registers `NativeAdrenoGpuPublished`, the kext's
  `AGXAccelerator : IOAccelerator` personality matches it (MetalPluginName `NativeAdrenoMetal`, MetalPluginClassName
  `NativeAdrenoMetalDevice`, the VM's contract). The personality also carries `IOGLBundleName AppleMetalOpenGLRenderer` /
  `IOGLESBundleName AppleMetalGLRenderer` (the 70dd32ea re-land, K15 VLC / K18 IINA: 27.3's libGFXShared skips accelerators
  without `IOGLBundleName`, so without it CGL has zero renderers and every `vo=gpu`/`caopengllayer` client stalls; the named
  bundles are Apple's own, gated on our device by frontend 0015's caller-scoped Apple7 answer).
  `piano-gpu-gl=0` (compiled default 1, args-governed-defaults.txt) removes both keys again in `AGXAccelerator::start` — the
  A/B switch if a CGL client trips the renderer's next gate (`gldCreateContext`); the VM path publishes the same pair in
  `kMetalPrepare`, guarded the same way.
- WindowServer is the render server (the six "backboardd" sites, as Adreno740 7487f72); macOS client lists (`NativeAdrenoPublish.h`).
- The 128 KiB cmd-db snapshot and the 128 KiB BO-pool extent table on the heap (the KC's largest native `__DATA` gap is ~166 KiB).
- k27 KPIs: none missing for this code (`check-kext-imports.py`: 0 unresolved); `armcpu_spi_attach/count` bind the kernel's exports
  — the k27 kernel defines both (docs/power-irq.md §2.1) and `build-native-piano-a830.sh` passes `coalesce-weak.py --externalize`
  for them, since with one weak definition per symbol the native linker would bind `kArmCpu` to A830Irq.cpp's own refusing stubs
  (the fence line INTID 332 never attached, every stage polled); `armcpu_spi_enable/disable` stay the driver's weak refusing
  defaults (the kernel exports neither): the optional lines are refused and recorded, their owners poll.
- Weak definitions: the KC's native linker has no weak coalescing (each object would keep its own `adreno830_profile_value`, the
  publish shell its no-op `adreno830_dcvs_submit`); `tooling/k27/coalesce-weak.py` gives the objects ld's semantics (17 symbols).
- The BootProgress hooks are the kext's: the status rows, stage results and the register trace go through a line ring that a
  logger thread prints with IOLog (the driver calls them with interrupts off; printing there hung the first S1 run).

### 5. IOKit family / ABI

`PianoA830 : IOService` on `IOPlatformExpertDevice` (probe declines without `piano-gpu`); `NativeAdrenoGpuPublished` (S9);
`AGXAccelerator : IOAccelerator` (IOGraphicsFamily, vtable check 272 slots: 0 problems); user client `AGXDeviceUserClient`, open type
`0x4147` only, **ABI v2** over direct selectors or the NTNL tunnel (`package/PianoA830/adreno830/NativeAdrenoABI.h`).
Turnip builds against `package/PianoA830/abi` (v2 + the one v1 name the darwin KMD uses). A Turnip built against the VM's v1 ABI
cannot talk to it (version 1 vs 2, Submit 416 vs 3104 bytes). Offline handshake: `tooling/k27/check-a830-abi-host.py` (PASS).

Selectors 1–16 are the base ABI. Boot with `piano-gpu-abi-ext=1` to enable the following selectors and advertise Query bits
`0x08` (SubmitManifest) and `0x10` (tagged access records and GetSurfaceGen). DeviceInfo keeps its existing fields and flags.

| Selector | Request and behavior |
|---|---|
| 17 SetPriority | An 8-byte foreground/background pair. The connection records the requested values. The single ring continues to execute jobs in order. |
| 18 Note | A 128-byte pass or pipeline record, with up to 30 words. Each kind has a 512-row kernel log allocated on first use. Rows contain the count, caller PID and payload. |
| 19 SubmitManifest | A fixed 4,080-byte record carrying up to 128 IBs and either 40 tagged or 60 legacy accesses. The kernel validates the declared BO ranges and then uses Method 5's admission, fence, cache maintenance, watchdog and recovery path. |
| 20 GetSurfaceGen | An 8-byte BO handle and 8-byte reply. A mapped import gets a conservative write epoch shared across physical ranges. Any submitted work, newly mapped import or recovery can invalidate the epoch. A missing, unmapped or owned BO, an unfinished fence or active recovery returns zero. |

The userspace half is built: the VM's `NativeAdrenoMetal.bundle` with Turnip on ABI v2, checked offline against Adreno830's host
kernel stack and staged by `build-native-image.sh` when PianoA830 is linked. [gpu-userspace.md](gpu-userspace.md) §4 lists what the
kernel side must provide (2026-11-11).

### 6. Boot args

| Argument | Default | Effect |
|---|---|---|
| `piano-gpu=N` | 0 | 0 off (nothing mapped or published); 1 read-only survey around the driver's S0; 2 staged bring-up S1..S10, polled |
| `piano-gpu-abi-ext=1` | 0 | Expose plug-in selectors 17–20 and their Query capability bits. At the default, all four selectors return `kIOReturnUnsupported`. |
| `piano-gpu-survey=<bits>` | 0x7f at N=1, 0 at N=2 | 1 inputs/firmware, 2 GCC, 4 GPU_CC, 8 SMMU, 0x10 GMU/RSCC/CX_MISC, 0x20 DRV-2, 0x40 ZAP region, 0x80 GX GDSC (opt-in) |
| `piano-gpu-delay=<s>` | 0 | the survey/bring-up thread starts that late (ladder images: 20, after the root) |
| `piano-gpu-stop=N` | none | stop after S_N (N=1 forces 0) |
| `piano-gpu-trace=0/1/2/3` | 1 at N=2 | the register trace: every access and SMC before it is made; 0 off, 1 runs counted, 2 verbatim, both printed by the logger thread from a ring (with `-v` it can lag the driver by the whole bring-up); 3 runs counted and printed synchronously by the thread making the access, before it, with each line's uptime, plus a heartbeat line every second ([../forensics-2026-11-11.md](../forensics-2026-11-11.md)); slow with `-v` (tens of seconds for S1..S10) |
| `piano-gpu-logger-ms=<ms>` | 0 | the logger thread's wait (2026-11-12, `docs/power.md` "Idle wakeups by driver"): 0 woken by each line pushed (thread_wakeup after the ring's unlock), a look once a second for the canary and the held rows; N polls every N ms (1: the 1 ms poll of before, 1000 wakeups a second whatever the GPU did); `piano-gpu-trace=3` always polls every 1 ms |
| `piano-gpu-mailbox-poll=1` | 0 | the render server's mailbox server polls as before 2026-11-12 (1 ms for a second after a request, else 16 ms: about 1000 wakeups a second while WindowServer draws). Default: a look every 100 ms once the requests come with the mailbox's doorbell (8 rung, at most one in 64 not; line `gpu mailbox: the render server rings the doorbell: ...`), polled as before otherwise or when they stop ringing (`gpu mailbox: requests without the doorbell: polled again ...`); `board/PianoGpuIdle.h`, host test `test_gpu_idle` |
| `piano-gpu-mailbox-dark-ms=<ms>` | 250 | the mailbox server's wait while the display is off (NativeGopDisplay's `piano-display-power`, followed through its messages: `package/include/PianoDisplayFollow.h`) and no request came for a second; 0 keeps the lit wait; at most 1000; the display's power-on wakes the server at once |
| `piano-gpu-status=0..3` | 2 at N=2 | status rows (2: the diagnostic page) |
| other `piano-gpu-*`, `piano-screenoff`, `piano-diag` | driver's | Adreno830's `pagani-*` knobs renamed (README of `package/PianoA830/adreno830`), e.g. `piano-gpu-profile`, `piano-gpu-dcvs-max` |
| `piano-screenoff=2` (driver's, bit 1) | 0 | the DCVS screen rule: the GPU slumbers (CX kept; with bit 3 the full collapse) once the display has been off and the GPU quiet for 1 s. Since 2026-11-12 the board feeds the rule's word (`pagani_screen_state`: bit 0 off, the changes above it) from NativeGopDisplay's display power, so the rule can act natively; without the bit nothing reads it (default unchanged). Proposed default after a run: 2 (`docs/power.md` "Idle wakeups by driver") |
| `piano-gpu-tier=0/1/2` | 0 | Region1 GPU RAM. 1 tries qualified 2 MiB slabs for BOs of at least 2 MiB, and 2 tries them for every non-contiguous BO. Requires write-combined CPU views and the DarwinBoot reservation handoff. See [RAM16G R1](ram-extra.md). |
| `piano-gpu-pool=<MiB>` | a quarter of the RAM, 512..2048 (2048 on piano: XNU reports 8192 MiB, about 13300 MiB with the 13 GiB window; S0 takes at most 2048, but XNU maps no block of 2 GiB, so S3 starts at 1024: `NativeAdrenoContiguousMaxBytes`) | the write-combined BO pool S3 reserves (halved until it succeeds, 64..2048); §8, "The BO pool" |
| `piano-gpu-va=256/64/16/4/2` | 256 (macOS) | the GPU aperture and its client window table (driver's `pagani-gpu-va`). 256 (gpu/slots2, 2026-11-25): a 256 GiB aperture with a 38-bit SMMU input, in paged mode (`piano-gpu-mem=paged`) only: WindowServer 3.5 GiB, large 2/1/1 GiB, 59 ordinary 4 GiB windows on 4 GiB lines, the decoder's 1.5 GiB at the top; the per-object limit (Query's `max_bo_bytes`, Metal's maxBufferLength) stays 1 GiB in every slot but WindowServer's. Without paged mode 256 is the 64 GiB request. 64: the 2026-11-22 table (36-bit input, 54 ordinary 1 GiB windows), the A/B switch. Falls back 256 -> 64 -> 16 -> 4 GiB (the S3/S9 note `gpu aperture GiB, table pages`); ioreg `NativeAdrenoGpu`: `NativeAdrenoClientSlots`, `NativeAdrenoClientVaEndMiB`, `NativeAdrenoClientWindowMiB`, `NativeAdrenoClientObjectMiB`, `NativeAdrenoClientInputBits` |
| `piano-gpu-metal-opens=<n>` | 0 (no limit) | connections ever granted to the plugin |
| `piano-gpu-hang-ms=<ms>` | 0 (2000) | the time without progress (fence, ring read pointer, BR's IB1) the fence and recovery watchdogs call a hang, 1000..60000; 10000 for the first desktop sessions ([gpu-userspace.md](gpu-userspace.md), desktop section) |
| `piano-gpu-idle=0/1/2` | 1 | 0 for legacy behavior. 1 uses the DCVS floor (222 MHz with the Android preset), a 250 ms idle window, and disables the wake boost and touch pre-wake. 2 also enables host DDR and CX/MX idle votes and optional P1 full slumber. |
| `piano-gpu-idle-active-min=0/1` | 0 | With the guarded daily fullopp KGSL governor, a 222 MHz demand floor, and idle mode 1, vote 160 MHz after at least 80 ms quiet with no holders or work in flight. Submission admission restores the floor allowed by the existing ceilings and waits for the GMU ACK before dispatch. |
| `piano-gpu-idle-ms=<ms>` | 1000 | quiet (nothing submitted, in flight or held) this long: the idle votes and the slumber of level 2; 100..60000 |
| `piano-gpu-idle-slumber=0/1` | 1 | with level 2, P1's full slumber too (0: the votes alone); `piano-gpu-slumber` given wins |
| `piano-gpu-idle-ddr=<level>` | the scanout's (5 on piano) | the host DDR bus level of the display's floor: the lowest level holding twice the boot framebuffer's 120 Hz read rate (3.28 GB/s at 3200x2136); 5 = 6.67 GB/s |
| `piano-gpu-idle-rails=<vlvl>` | 0x140 | the host CX/MX level while idle (RPMh vlvl; 0x140 NOM_L1), never above what is held; 0 keeps the rails |
| `piano-gpu-idle-votes=0\|1\|2\|3` | 0 | level 1 only (the daily line, whose guarded fullopp curve refuses level 2): level 2's idle votes alone, without its slumber and S10 drop. Bit 0: host CX/MX to `piano-gpu-idle-rails` after `piano-gpu-idle-ms` of quiet; bit 1: host DDR to the display's floor; back at the next submission, rails first. Run-time switch `machdep.piano_gpu_idle_votes` (root; EBUSY outside level 1); `machdep.piano_gpu_idle_votes_state` reads `mode mask applied down blocked downs ups failures down_ms cx_vlvl mx_vlvl ddr_kbps`. Built and host-tested 2026-11-29, not run on the tablet |
| `piano-gpu-idle-p1=0\|1\|<ms>` | 0 | level 1 only (the daily line): A830PowerState's CX-keeping slumber as a run-time switch, the only slumber the daily line can have (S10 refuses level 2 on the guarded fullopp curve, and nothing else configures P1 there). After `piano-gpu-idle-ms` (1; or 100..60000 ms given) with nothing submitted, in flight or held: S1..S9 (OOB handshake, GPU interrupts masked, lowest idle, RSCC TCS idle, PREPARE_SLUMBER, CX idle, RSCC sleep, GBIF halt, GMU interrupts masked): the GMU stops, GX goes off with its RSC's sleep set, CX, the SMMU and the GPU_CC clocks stay. The next submission, VM map/free or GPU-time read wakes it with the bring-up the recovery runs on the tablet (gmuStart with the RSC wake, CP, secure resume; no firmware reload). A failed entry or wake: the recovery, then no slumber for the boot. The full collapse and IFPC stay off. Run-time switch `machdep.piano_gpu_idle_p1` (root; EINVAL for other values, EBUSY outside level 1 and on the strict R3b line); `machdep.piano_gpu_idle_p1_state` reads `mode ms phase entries aborts failures wakes blocked last_wake_us max_wake_us last_entry_us slept_ms gx_off gx_on` (gx_*: GFX_PWR_CLK_STATUS after each entry). Lines: `idle -> slumber ...`, `wake after N ms asleep ... the wake took X ms`, the minute summary. Built and host-tested 2026-11-29, not run on the tablet |
| `piano-gpu-ddr-floor=<level>` | the boot level (11) | the driver's S5 floor; given, level 2's S10 drop is skipped and the idle votes lower the DDR only while idle |
| `piano-gpu-suspend=0/1` | 0 | the GPU's part of a system suspend (§8, "System suspend"): kOff powers it down (the full slumber), PreSleep lowers its host votes, PostResume puts them back, kOn wakes it; only with `piano-gpu=2`, joined once the GPU runs |
| `piano-gpu-suspend-idle-ms=<ms>` | 500 | how long kOff waits for the GPU to be quiet (50..2000); not quiet: the suspend goes on without the GPU's share |
| `piano-gpu-suspend-rails=<vlvl>` | 0x140 | host CX/MX while suspended (RPMh vlvl, never above what is held, at least NOM_L1 while the panel scans); 0: the votes gone (CX-collapse configuration, only once UFS/USB/PCIe are down in their own kOff) |
| `piano-gpu-suspend-wake=0/1` | 1 | kOn wakes the GPU at once (0: the first submission wakes it) |
| `piano-gpu-suspend-fail-test=N` | 0 | a test's switch: suspend N counts as a failed slumber entry without touching the GPU (no gate, no wait, no slumber; no GPU suspend for the rest of the boot, as after a real failure): the cancel's proof (`docs/power.md` §6 test C2) |
| `piano-gpu-suspend-cancel=1` | 0 | (2026-11-12, host-tested, not run) a failed slumber entry (`A830SuspendFailed`: the recovery had the GPU, waited for up to 3 s, possibly still running) asks the kernel to cancel the whole sleep from kOff (k27 0064, `piano-sleep-cancel=1`; `docs/power.md` §3.7): line `gpu suspend #N: cancel of the sleep: taken, nothing is suspended (a normal wake follows)` (or `refused ...`). Busy, lost or off only lose the GPU's share: no cancel (`A830SuspendMachine::cancelWanted`, `test_a830suspend`) |
| `piano-gpu-sleep-ddr=1` | 0 | (2026-11-29, host-tested, not run; with `piano-gpu-suspend=1`) L2 stage 2: at PreSleep, after the votes went down, SH0 / MC0 / ACV go into the kernel's DRV2 sleep set (k27 0086 / 0087, `piano-sleep-rpmh=1`; asleep no bandwidth, awake the keepalive minimum, ordered by VCD with the commit on the last of each) when the GPU is in its full slumber, the scan-out is stopped, PianoDwc3's `piano-usb-quiesced` is true and `piano-usbhost` is 0; else none. Line `gpu suspend #N: sleep set: the DDR registered: 2 of 2 entries (...)` or `... NOT registered: <reason> (...)`; counts in the `piano-gpu-suspend` property (`A830SleepDdrVotes`, `A830SleepDdrGate`, `test_a830suspend`; `docs/power.md` §3.8) |
| `piano-gpu-suspend-wake-ms=<ms>` | 100 | the first-frame bound the wake is reported against (1..10000) |
| `piano-gpu-suspend-display-ms=<ms>` | 300 | how long PreSleep waits for PianoDpu's panel sleep to finish (0..2000) |
| `piano-llcc-island=0/1` | 0 | §8, "The LLCC island": 1 reserves ISLAND1's ways (SCID 12) at the start of a `piano-gpu=2` boot, verified by read-back; the read-only line comes at every GPU boot |
| `piano-metal-report=0/1/2` | 1 | the plugin's abort reporter: off / the desktop's system processes / every process that loads the plugin (userspace, read through kern.bootargs) |
| `native-gop-display-gpu-fence=0/1` | 1 | NativeGopDisplay waits for the GPU's fence before a swap's copy (§8) |

### 7. Kernel archive / component

Native kext `com.unixnu.driver.PianoA830` (`tooling/k27/kext/PianoA830.json`, objects `@OUT@/native-kexts/PianoA830/objects.json`).
Build: `tooling/k27/build-native-piano-a830.sh`: (1) `gen-piano-gpu-inputs.py --check` (board inputs from `out/inputs/piano-boot.dtb`,
dtc'd to `out/native-kexts/PianoA830/inputs/piano-boot.dts`, plus the stock DT's recorded KGSL policy, cross-checked; `--compare` with
the 13T's header: only digests, SoC 639 and bin 1's length differ); (2) `stage-piano-gpu-firmware.py` (pins checked, copies in the
ignored `out/native-kexts/PianoA830/firmware`, `.incbin` from there; firmware is never committed); (3) `run-a830-host-tests.py`
(45 upstream and 44 macOS pass with `test_a830idle` and `test_a830suspend`, then the board's `test_llcc_island` and `test_gpu_ceiling`; known: `test_sha256` SQE/AQE/ZAP against the 13T's built-in pin table, `test_a830regs` needs upstream's unpublished
`docs/inputs`, `test_userclient` asserts iPadOS names in the macOS pass, which has its own list check); (4) objects, coalescing,
import check. Image: `PIANO_EXTRA_KEXTS=$(tooling/k27/build-native-piano-a830.sh | tail -1) PIANO_EXTRA_ARGS="piano-gpu=1" tooling/k27/build-native-image.sh`;
ladder: `tooling/k27/build-gpu-ladder.sh` (out/ram-gpu/s1..s9, full).

### 8. Hardware test plan and results

1. **piano-gpu=1** (survey, read only; first tablet step). Look for, in order: `inputs:`, four `firmware ... = pin`, `board: SMEM socinfo
   id`, `adreno830_start: 0; stage 0 ... state 4` (stopped after S0), `S0 facts`, `GCC:`, `GPU_CC:` summary, SMMU/GMU lines or their
   `skipped` lines, `DRV-2`, the ZAP line, `survey done`. **Result 2026-11-11 07:12: as §2; no hang; S0 ok in 7 ms (row0 `GPU S0 INPUTS
   STOP ok 7ms p1`).**
2. **piano-gpu=2 ladder** (`piano-gpu-stop=1` → 9, then none), one RAM boot each, console live or from the pstore mailbox. Each stage
   prints `t g<S> <NAME> begin` and `end ok|stop|fail <ior> s<step> r<reason> <reg>=<value>`; the last `t` line before a hang names the
   register or SMC. S1 = DRV-2 MX/CX votes, GCC/GPU_CC power-up, CX_AHB timeouts; S2 SCM GPU_INIT_REGS + CN0/DDR votes; S3 SMMU CB0/CB2 +
   512 MiB BO pool; S4 GMU memory; S5 GMU cold boot + HFI; S6 CP; S7 ZAP (PAS 13); S8 fence self-test; S9 publish; S10 DCVS (`GPU RUN`).
   First run 07:20: hung after `t g start` — the trace hook printed with interrupts off; fixed (line ring + logger thread).
3. Then a Metal probe (plan step 5) with WindowServer kept on software, then WindowServer on Metal.
Fails safe: RAM boot, `piano-reset-after`, no partition is written; without `piano-gpu` nothing happens.

**The console mailbox after the login run (07:50, "no XNU log (signature 0x10054044)") was not overwritten.** XNU's DRAM is only
0x8c0000000-0xc00000000 (dts/piano.dts), so no kernel or GPU allocation can have a physical address in cvp@9cb00000, and PianoA830
maps nothing near it (MMIO, cmd-db, SMEM, ZAP at 0x9b09a000). The signature 0x10054044 is "DBGR" 0x52474244 with five 1-bits cleared
and no 0-bit set: DRAM retention decay across the reset (heavier after a hot run: the GPU at 56-57 C before the reset), which the
single-copy signature word and the reader's thresholds did not survive; the ring itself is printable log text in all 11 copies, no
foreign block. `tooling/native/xnu-log.py` now accepts a signature that only lost bits, and takes the vote threshold from the
1-population's own peak for the ring and the 11 header copies: the dump decodes (5653 lines, to "piano-reset-after: 300 s reached").
Guards in PianoA830 all the same: the logger watches the mailbox's signature word once a second ("CONSOLE MAILBOX OVERWRITTEN ..."
if it changes while XNU runs, when nothing decays), and after the bring-up and 60 s later `piano_a830_smmu_routes` logs where every
GPU-side stream ID 0..15 goes, flagging any that reaches memory untranslated (an S2CR bypass, a bank with SCTLR.M = 0, or no entry
with sCR0.USFCFG = 0): the only way the GPU could write memory XNU does not own, since every client window lies below 0x8c0000000.

**The display's fence rule.** WindowServer swaps a frame when its command buffer is scheduled, not when the A830 finished it, and
IOMFB's IOSurface fences do not see the A830's work. `native_adreno_fences(submitted, retired)` (NativeAdrenoPublish.cpp, lock-free)
gives the newest fence handed out and the newest the CP wrote. NativeGopDisplay finds PianoA830's registered service by class and asks
it with `callPlatformFunction("native-adreno-fences")` (no link dependency either way: the KC resolves a native kext's imports only
from natives linked before it): a swap records the newest fence handed out when it is programmed, and its copy waits until the GPU
retired it; since 2026-11-12 a frame the GPU has not finished is never copied (the previous one stays; after the hang guard,
`native-gop-display-gpu-fence-ms`, 1000 ms, the swap completes and the ticks retry), and a swap completes only once its copy is done
(native-gop-display.md §5a; before: at most 50 ms, then copied anyway); `native-gop-display-gpu-fence=0` turns it off. Its 10 s line
reports the waits.

**The session's GPU events (2026-11-11).** Besides the status rows (since then at most every 10 s once the GPU runs, at once when row
0's state, fault or hang count changes) and the minute's meter line, the publish shell prints `PianoA830: gpu ...` lines whatever
`piano-gpu-trace` says, the first time and then every 10th, 100th, ...: `call failed: <proc>[pid] slot N <ABI method> -> 0x...`, `open
refused: ... <why>`, `recovery: culprit ...`, `hang snapshot 1/3..3/3`, `recovery done`, `DEVICE LOST`, `page fault at 0x...: <proc>'s
window`, and `clients N (peak P, ...)` with every live connection's slot, process and MiB when they change (at most every 10 s). What
each means, and what the first desktop session must show: [gpu-userspace.md](gpu-userspace.md), "Desktop readiness, 2026-11-11".

**Default-on.** PianoA830 is listed (inert). `PIANO_GPU=2 tooling/k27/build-native-image.sh` adds `piano-gpu=2
piano-gpu-delay=${PIANO_GPU_DELAY:-20}`; make that the default once the plugin is staged in the default seed (and NativeSoftGpu stays
out): an accelerator without its MetalPluginName bundle would put WindowServer back into the crash loop of the VM-era stub. The
bring-up took about 1.1 s with the 512 MiB pool (S3's reservation 1.0 s of it; the 1536 MiB default, three times the pages, is to be
measured), so `piano-gpu-delay=0` would publish the accelerator before
WindowServer starts; try it once before making it the default. DCVS: keep the annibale default (at most 342 MHz, 160 MHz held from
70 C until below 60 C): the login run sat at 342 MHz and 56-57 C with no cooling and no charging control (PianoPower is read-only so
far), and until `piano-gpu-idle=2` has passed its A/B (below) the GPU never slumbers (P0) while host CX/MX stay at their top
votes and DDR at level 11. Raise it (`piano-gpu-dcvs-max=607 piano-gpu-maxlevel=7`) only after a 10-minute desktop soak with the
temperatures logged; slumber (`piano-gpu-slumber=2`, or level 2's full slumber) is untested on piano.

**GPU idle power (2026-11-11).** What the driver held all day before: P0 (no slumber); on every frame after 64 ms of quiet the
DCVS's wake boost to the ceiling for 50 ms (the login screen, ~10 frames a second of 2.5 ms of work, spent 47 % of its time at
342 MHz); the DCVS thread awake every 16 ms whether anything ran or not; and host votes on apps DRV-2 that nothing lowers: CX and
MX at the top of their cmd-db tables, DDR at bus level 11 (18.6 GB/s, the table's top) with ACV. They are the HLOS's only votes for
those resources (UFS, the display and the CPU have none of their own here; PianoAdsp votes lcx/lmx, PianoWifi and PianoKeyboard
regulators), so the DDR ran at its top frequency and CX/MX at their top voltage all day, in the installed profile too.
`piano-gpu-idle` (`adreno830/A830Idle.h`, the board's `adreno830_board_idle`):

- **1 (default): the DCVS floor.** No wake boost: an isolated frame runs at the floor (2.5 ms of 342 MHz work is about 5 ms at
  160 MHz, inside a 120 Hz frame); a sustained load still climbs through the governor's up rules (≥ 90 % busy: two levels; demand
  above the level: demand x 1.1) within a window or two. While the governor idles at the floor its window is 250 ms, not 16 ms; the
  first submission wakes the thread and the windows are 16 ms again. No touch pre-wake (nothing on piano counts touches for it).
  The down rule (demand under 85 % of the next level down for 4 windows, 6 after a step up) was checked against a mostly idle desktop: host-tested, the login
  screen's frames (a third of a 16 ms window at 160 MHz), an isolated frame and a light 120 Hz desktop (64 % busy at 160 MHz,
  demand 137 MHz) all stay at 160 MHz; with the design's boost every frame of the login screen went above it.
- **2: also the votes and the slumber.** (a) At S10 the boot DDR vote falls to the display's floor for the rest of the boot
  (`gpu idle: the boot DDR vote went to the display's floor, level 5 (6671 MB/s); the GMU votes the GPU's own`): the GMU votes
  each GPU level's bandwidth itself (its table from the DT's opp-peak-kBps), so the host vote only has to carry the scanout. (b)
  After `piano-gpu-idle-ms` with nothing submitted, in flight or held, the host CX/MX votes go to `piano-gpu-idle-rails` (NOM_L1)
  and, if a chosen `piano-gpu-ddr-floor` is above the display's, the DDR to it; back at the next submission, rails first, on the DCVS
  thread (the GPU's work does not wait: the GMU votes its own GX, CX and DDR through its RSC, and its CX levels are LOW_SVS/SVS).
  Every vote goes through `Sm8750RpmhWriteActive`, which takes the DRV-2 owner word (`sm8750_rpmh_drv2_owner`) as for every vote of
  this driver; cx is lowered first, raised last (`Sm8750RpmhHostRailsIdle`). (c) With `piano-gpu-idle-slumber=1` A830PowerState's
  P1 full slumber after the same quiet time: PREPARE_SLUMBER, RSCC sleep (the GMU's votes drop through its RSC's sleep set), GBIF
  halt, CX power-off; a submission wakes it (acquire, a few ms).
  Fail-safe: a failed vote puts back what went down and ends the idle votes for the boot; a failed slumber entry or wake goes
  through the recovery as before and ends P1 for the boot (`A830PowerStats::slumberBlocked`), so a slumber that does not work
  costs one recovery, not three.

The floors, from the Ubuntu port (facts only: [ubuntu-history/kernel.md](../ubuntu-history/kernel.md) §2.7, §3.4, and its
`sm8750.dtsi`/piano DT): the boot framebuffer's display path votes 3.28 GB/s average and 4.26 GB/s peak (3200x2136 at 120 Hz with the
2310-line vertical total) and the DPU at least 0.8 GB/s: level 5 (6.67 GB/s) is above all three. The same DT holds MMCX at NOM_L1
for the boot framebuffer (the MDP at 575 MHz), and on SM8750 MMCX has CX as its parent domain, so Linux keeps CX at NOM_L1 while the
panel is lit; UFS at HS-G5 (403 MHz), USB and PCIe Gen3 need NOM; this driver never votes MMCX. The other facts of that history,
checked against this driver: the boot bandwidth vote must go once the GMU votes bandwidth or DDR stays at top speed (K:97567648b85d:
level 2's S10 drop); the MX dependency index of each GX level comes from the GPU's own OPP levels (K:cbb3f4900bb4: A830Votes takes
the first mx level at or above each level's vlvl from the boot DT's table); GMXC is never at retention while GX is on
(K:925bbbba6eca: the GX vote's secondary is the first gmxc level at or above the GFX corner, 50 at 160 MHz; level 0 "off" only with
GX off); the HFI interrupt clears only its fault bits (K:891bc63f703a: 336's top half clears bits 1, 2, 15 and 23, never MSGQ or
the OOB acks) and the GMU's interrupts are masked before its boot (K:ce9c0ed98aab: the annibale profile, piano's, masks both and
polls); the GMU firmware's init wait is 100 ms (K:d86e3f7b2204: `A830_T_FW_INIT_US`). Linux slumbers this GPU 66 ms after its last
work and runs IFPC (hysteresis 0x1680); level 2 starts at 1000 ms and without IFPC.

What the lines say (all `PianoA830: gpu ...` through the line ring, the first 8 of each kind and then every 10th, 100th, ...):
`idle: piano-gpu-idle=2 (slumber 1, after 1000 ms); idle DDR level 5 (6671 MB/s; 3200x2136 scanout 3280 MB/s at 120 Hz), rails vlvl
0x140` at S8 (the power state's binding); `idle: votes down after 1000 ms quiet (#n): DDR level L (M MB/s), CX 0x140 MX 0x140` and `idle: votes up after N ms
down (#n): ...`; `idle -> slumber after 1000 ms quiet (#n, entry U us); votes CX x MX y DDR level z (M MB/s)`; `wake after N ms asleep
(#n): the wake took X.XXX ms (what the first submission waited)`: the first-frame latency after idle; once a minute with anything in
it `idle last 60 s: votes down D, up U, down P % of the time; slumbers S, wakes W, longest wake X.XXX ms`. Trouble: `idle: a host
vote failed (rpmh R, #n): no idle votes for this boot`, `idle: a slumber or wake failed (step S, E, F failures): no slumber for this
boot` (with the `gpu recovery` lines before it), `the boot DDR vote could not drop`. What level 2 could break, and its lever: a
display that flickers or tears at DDR level 5 (no underrun counter is wired on piano: watch the panel and the thumbnails;
`piano-gpu-idle-ddr=6` or `piano-gpu-ddr-floor=11`); UFS errors (`NativeUfs` lines) with the rails at NOM_L1
(`piano-gpu-idle-rails=0`); CPU-heavy work under a still screen with the DDR at 6.67 GB/s (no CPU DDR governor here;
`piano-gpu-ddr-floor=11` keeps the boot vote and lowers it only while the GPU idles); a first frame after a slumber a few ms late
(the wake line).

**The A/B power test** (PianoPower's `[Ns] battery: V mV, I mA (discharging), ...` line every 30 s; the same brightness, a still
wallpaper, charger unplugged, nothing touched after the login):

```sh
for idle in 0 2; do
  PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 exec-log=1 stderr-log=1 piano-gpu-hang-ms=10000 piano-gpu-idle=$idle" \
    tooling/k27/build-native-image.sh || break
  rm -rf out/ram-gpu-idle$idle && cp -R out/ram out/ram-gpu-idle$idle
done
tooling/native/native-loop.sh out/ram-gpu-idle0/boot-piano-macos-ram-A-bundled.img   # then out/ram-gpu-idle2/...
```

Both images carry the same seed and kernel collection; only the boot line differs. Per run: log in, leave the desktop alone, average
the `battery:` current from minute 3 to minute 10 after the login (14 lines), note `row0`'s temperature and, for level 2, the minute
summaries (an idle desktop should be down most of the time) and the longest wake. Then, one variable at a time: `piano-gpu-idle-ms=100`
(nearer Linux's 66 ms), `piano-gpu-ifpc=1` (P2, GX collapse between frames; Linux runs it on this GPU), `piano-gpu-idle-slumber=0`
(the votes without the slumber, if a wake line shows trouble).

The host votes are ACTIVE-only on DRV-2 and nothing programs its SLEEP/WAKE sets, so they survive into sleep: the system suspend below
lowers them before the CPUs park and puts them back after. The thermal ceiling PianoThermal asks for at its passive trip
(`callPlatformFunction("piano-gpu-ceiling", kHz)`, [thermal.md](thermal.md) §10.5) is in: `adreno830_dcvs_set_ceiling`, now one
slot per caller (below); macOS Low Power Mode uses the same call with its own slot (PianoPolicy, BACKLOG B5).

**System suspend (2026-11-11, `piano-gpu-suspend=1`, default 0; built and host-tested, not run).** The GPU's part of the power
contract (`../power.md` §4, `package/include/PianoPowerContract.h`), in four steps on the threads the system gives them
(`adreno830/A830Suspend.h`; the IOKit side `board/PianoA830.cpp`):

1. **kOff** (setPowerState on a thread call, acknowledged when done; budget 10 s): A830PowerState's suspend gate shuts (from then on
   a submission waits for the resume instead of waking the GPU, and no touch, screen or IFPC wake, no idle tick and no idle vote
   runs), the GPU must be quiet within `piano-gpu-suspend-idle-ms` (no holder, everything retired; a recovery in progress is waited
   out), then P1's full slumber: PREPARE_SLUMBER, the RSCC sleep (the GMU's own GX, CX and DDR votes through the GPU's RSC drop),
   GBIF halt, the GMU interrupts masked, the CX power-off. From a CX-keeping slumber it goes up first and down again with CX; a
   GPU already in its full slumber (`piano-gpu-idle=2`) stays as it is.
2. **The platform sleep action** (`IOPlatformSleepAction`, IOCPUSleepKernel's PreSleep: after every driver of the power tree
   acknowledged its kOff): the host votes, under a host-vote mutex the DCVS thread's idle votes share and the DRV-2 lock: the DDR
   (SH0/MC0/ACV) to the keepalive minimum once the display's scanout stopped, else to the display's floor (level 5); then CX and MX
   to `piano-gpu-suspend-rails` (default 0x140 NOM_L1; 0: hlvl 0, the votes gone), never below NOM_L1 while the panel scans and
   never above what is held. One TCS each, cx first when lowering (`Sm8750RpmhHostRailsSet`).
3. **The platform wake action** (`IOPlatformWakeAction`, PostResume, before any driver's kOn): the rails back as found (mx first),
   then the DDR.
4. **kOn**: the votes again if step 3 did not run or failed (the GPU is never powered up on rails that went to 0), the gate open,
   and with `piano-gpu-suspend-wake=1` the GPU woken at once, so the first frame after the wake waits for nothing; the wake's time
   is reported against `piano-gpu-suspend-wake-ms` (100). `piano-gpu-suspend-wake=0` leaves it asleep and the first submission
   wakes it (the wake line of the idle policy then gives that frame's wait).

Why the votes wait for PreSleep and why the rails stop at NOM_L1 by default: the GPU's host CX/MX/DDR votes are the only HLOS votes for
those resources (UFS, the display and the CPU have none of their own), the power tree's drivers go down in no fixed order, and today
no block that runs from them is gated in a sleep: NativeUfs's `native-ufs-suspend=1` takes the link to Hibern8 but keeps every UFS
clock and GDSC as UEFI left them ([ufs.md](ufs.md) §12.2), PianoDwc3 and PianoWifi have no kOff of their own (UFS at HS-G5, USB and
PCIe Gen3 need NOM, the lit panel's MMCX NOM_L1). `piano-gpu-suspend-rails=0` is the CX-collapse configuration, safe only once those
blocks are gated in their own kOff. The display's
state comes from the contract (`pianopower::displayScanout`): stopped only when PianoDpu's panel slice (B1e, `piano-dpu-panel=1`)
reports the panel asleep with its timing engines stopped; PreSleep waits up to `piano-gpu-suspend-display-ms` (300) for that slice's
own thread to finish; without PianoDpu's slice the boot framebuffer scans as ABL left it (unknown = running). CN0 stays (the CPU's
config-NoC keepalive). All votes stay ACTIVE-only: what persists through the sleep is these lowered values; SH0/MC0's keepalive
minimum and CN0 go to 0 only through a SLEEP set, which is the kernel's (`../power.md` §3.6).

Failures never leave the GPU half down: busy after the wait (work in flight, a holder, an unfinished recovery) or lost: nothing
changed, the GPU and its votes stay as they were; a failed slumber entry: the recovery takes the GPU (kOff waits up to 3 s for it)
and the GPU takes no part in a suspend for the rest of the boot. In both cases the suspend goes on without the GPU's share (k27
0064's driver cancel, `../power.md` §3.7, opt-in with `piano-sleep-cancel=1`, is not used here: a GPU left up is a lost saving, not a
state the system must not sleep in). A vote that fails at PreSleep puts back what went
down (the GPU stays down); one that fails at PostResume is tried again at kOn, and if it still fails the GPU stays asleep with its gate
shut (no power-up on missing rails). The service's `piano-gpu-suspend` property counts suspends, refusals, vote failures, wakes and the
longest wake. The GPU joins the power tree only once it runs (`bring-up done`); a sleep before that finds it outside the tree, as
today.

Lines (direct console lines, `PianoA830: gpu suspend ...` / `gpu resume ...`):
```
PianoA830: gpu suspend: piano-gpu-suspend=1: joined the power tree (0): kOff waits up to 500 ms for quiet, then the full slumber; PreSleep: DDR to the keepalive minimum (the display's floor, level 5, while it scans), CX/MX to 0x140 (at least NOM_L1 while the panel scans); PostResume puts them back; kOn wakes the GPU (bound 100 ms)
PianoA830: gpu suspend #1: GPU down in 3.120 ms (quiet after 0 us; full slumber entered; CX GDSC collapsed): submissions wait for the resume
IOPlatformSleepAction -> PianoA830
PianoA830: gpu suspend: votes down in 2210 us (scanout unknown (running)): DDR 6671 -> 6671 MB/s (the display's floor), CX 0x1c0 -> 0x140, MX 0x1c0 -> 0x140
  ... the kernel's suspend lines (power.md §5) ...
IOPlatformWakeAction -> PianoA830
PianoA830: gpu resume: votes back in 1830 us (PostResume): CX 0x1c0 MX 0x1c0, DDR 6671 MB/s
PianoA830: gpu resume #1: GPU awake in 6.512 ms (within the 100 ms bound): the first frame waits for nothing
```
Trouble: `gpu suspend #n: REFUSED: still busy after 500 ms ...`, `REFUSED: the slumber entry failed; the recovery brought it back
after N ms; no GPU suspend for the rest of the boot`, `REFUSED: the GPU is lost`, `CX STILL ON: another voter keeps the GDSC`, `votes
NOT lowered (rpmh R, ...)`, `votes NOT back`, `the WAKE FAILED`, `GPU awake in X ms (OVER the 100 ms bound)`.

**The LLCC island (2026-11-11).** The ADSP's ISLAND1 slice (SCID 12) must hold reserved ways 0x7fffffff and no bonus ways before any
CX-off suspend, or the SoC resets (`../ubuntu-history/kernel.md` §2.2: 16 of 16 suspends reset with bonus ways, 6 of 6 resumed with
reserved ways). PianoA830 owns the LLCC, so `board/PianoLlccIsland.h`:
- **at the start of every GPU boot** (`piano-gpu=1` or `2`, after `piano-gpu-delay`, before the survey or S0; read only, always):
  COMMON_HW_INFO (0x26864000), ATTR0..3 (0x26841300..0x26841314) and slice 12's TRP_STATUS (0x2680c004) through the broadcast-OR view, one line:
  `PianoA830: llcc: ISLAND1 (SCID 12) as found: ATTR0 0x... (0x26841300, expect 0x7fffffff) ATTR1 0x... (0x26841308, expect 0) ATTR2 0x...
  ATTR3 0x...; TRP_STATUS 0x... (not active); hw-info 0x...: reserved | NOT reserved | not accessible`, then `llcc: island ready (...)`
  or `llcc: island NOT ready: CX-off sleep must stay off`. The line before it names the addresses, so an abort is attributable.
- **`piano-llcc-island=1`** (only with `piano-gpu=2`; `piano-gpu=1` writes nothing): ATTR0 = 0x7fffffff and ATTR1 = 0 through the
  broadcast-OR view (every bank), ATTR2 (fixed size, priority 7) and ATTR3 (7936 KiB over the banks from COMMON_STATUS0) only where
  they read 0, as llcc-qcom programs a slice; the per-slice algorithm bits are never written. Refused with nothing written when the
  block does not answer as LLCC v6 (all ones, a version below 6.0: not accessible under Gunyah), when ATTR3 is needed and there is no
  bank count, and when slice 12 is active on a bank (its user has it). Verified by reading ATTR0 back through the OR and AND views
  (every bank holds every reserved way) and ATTR1 through the OR view; a mismatch (writes the hypervisor ignores or masks) puts the
  values found back: `llcc: piano-llcc-island=1: programmed and read back; ATTR0 0x7fffffff (AND view 0x7fffffff) ATTR1 0 ...` or
  `READ-BACK FAILED ... restored as found` with the first mismatch.
- **"island ready"**: `callPlatformFunction("piano-llcc-island-ready", false, bool *)` on the PianoA830 service (lock-free, any
  thread: the two words read again), `piano_a830_llcc_island_ready()` for kexts linked after PianoA830, and the contract's
  `pianopower::llccIslandReady()`; the service property `piano-llcc-island` says what was found and whether PianoA830 programmed it.
  PianoAudio's release of the LPASS votes waits for it. k27 0061/0062 read the slice themselves once at boot (their probe, before any
  kext starts) and do not see a later programming; with k27 0064's `piano-llcc-island-live=1` (`../power.md` §3.6) they read the same
  two words again at each ss3 decision and at each suspend's entry, so ss3 after a successful programming needs no
  `piano-llcc-island-ok=1` (the kernel's boot line still says what the boot found; its later lines say `now reserved`).

**Ceiling slots (2026-11-11, `../policy.md` §5.3).** `callPlatformFunction("piano-gpu-ceiling", false, (void *)kHz, (void *)client)`:
one slot per caller, client 0 (param2 null: PianoThermal's passive trip and every caller before the slots), 1 the power profile
(PianoPolicy), 2 and 3 free; kHz 0 clears that caller's slot; the DCVS ceiling is the lowest non-zero slot
(`board/PianoGpuCeiling.h`, `adreno830_dcvs_set_ceiling`), so no caller lifts another's limit and clearing one leaves the others. The
service publishes `piano-gpu-ceiling-clients` = 4; a client past it is refused (kIOReturnBadArgument). A line per change of the
ceiling in force: `gpu ceiling 160 MHz (thermal's; slots thermal 160, power profile 342, 0, 0 MHz; the lowest wins; #n)`, `gpu
ceiling cleared (no slot holds one; #n)`. PianoPolicy is client 1 since 2026-11-12 (it reads `piano-gpu-ceiling-clients` on this service
and, with it, drops its interim arbitration: `../policy.md` §5.3); PianoThermal stays client 0.

**The BO pool (2026-11-11).** The write-combined pool S3 reserves while memory is unfragmented holds the BOs Turnip allocates
(`BoAlloc`; imported IOSurfaces are not in it): a pooled BO is one span of the GPU's table and needs no page attribute change. What
does not fit is, as before, a contiguous attempt and then scattered pages: 3 ms a BO and 90-130 ms a surface-sized one of attribute
changes, one span per 4 KiB page out of the VM's table ranges (262144 then, 524288 since 2026-11-12; int-137 ran out at 65536). The login run used 486 MiB of the 13T board's
512 MiB with 6 clients (WindowServer 446 MiB); the desktop adds 15-25 Metal clients (Dock, Finder, SystemUIServer, ControlCenter,
NotificationCenter, WindowManager, Spotlight, ...) of tens of MiB each and WindowServer's surfaces for them, so most of it would have
been scattered. The default was then an eighth of the RAM; XNU reports 8192 MiB (`max_mem`), so the first desktop ran with 1024 MiB,
used 936 of it and had 701 MiB of own BOs outside it (below). Since 2026-11-12 it is a quarter of the RAM in 256 MiB steps,
512..2048 MiB (`piano_a830_pool_default`, compile-time checked): 2048 MiB on piano (`board: BO pool 2048 MiB (a quarter of the RAM,
512..2048; RAM 8192 MiB)`; S3 halves it until a reservation succeeds, as before; `piano-gpu-pool=<MiB>` wins, 64..2048). The `MEM`
row shows pool and use; S3's time grows with the pool (1.0 s for 512 MiB, 1.8 s for 1024). The 2048 MiB was never granted: XNU's
kernel map refuses one mapping above 2 GiB less a page, and only after `kmem_alloc_contig` has taken the contiguous pages, which
k27 up to 0064 gives back to the free list still gobbled: phantom wired pages (17:27, 8 GiB: 1.6 GiB counted twice) and the 13 GiB
boot's `vm_page_unwire` panic (`docs/bringup-debugging.md` §6, `patches/k27/0065`). Since that boot S3 does not ask for it
(`NativeAdrenoContiguousMaxBytes`, also the bound of a contiguous BO) and starts at 1024 MiB, what every boot got.

**The per-object limit (2026-11-12).** Upstream's BoAlloc and BoImport refuse more than 256 MiB (`NativeAdrenoAbiMaxBoBytesShift`,
Query's `max_bo_bytes`) whatever the client's window, so Metal's 16384x16384 textures (1 GiB at 4 bytes a texel) never reached the
memory. In the macOS build the limit is the connection's GPU window (`NativeAdrenoUserClient::maxObjectBytes`: the render server's 3.5
GiB, a large client's 768 MiB, a small one's 320 MiB; at most 4 GiB less a page, `NativeAdrenoMemoryMaxBytes`, the largest size Turnip
can describe): a larger object could never be mapped. Behind it the real limits: the BO pool (a 1 GiB BO is one extent of it when one
is free; else scattered wired pages, one table range each: 262144 of the VM's 524288 for 1 GiB, so two such BOs would fill the table: `gpu BoMap refused by the VM: table ranges full`), the
pages XNU gives, the window's room. A refused BoAlloc or BoImport now says why after its `call failed` line, as BoMap does: `gpu
BoAlloc refused: 1026 MiB is past this connection's per-object limit of 320 MiB (its GPU window)`, `gpu BoAlloc refused: 1088 MiB:
pool 412 MiB free, largest 96, 512 kept for the render server; then no pages from XNU (0xe00002bd NoMemory)`, `gpu BoImport refused:
26 MiB at 0x...: the task's pages were not pinned (0x... VMError, stage 18)`. Turnip takes the window's limit before any kernel call
(0008), and Metal reports it (`maxBufferLength`): gpu-userspace.md, "Allocation limits and the video wallpaper". Host-checked: a 1 GiB
BO mapped as one span, as 263168 scattered spans and out of a 1536 MiB pool (`check-turnip-a830-host.py`'s macOS runs).

**The first desktop's address space (2026-11-12, run attend4).** The owner logged in on the A830 for the first time: Dock, the menu
bar, Finder, Control Center, WallpaperAerials and VTDecoderXPCService among 24 Metal clients, none refused a slot. After a few minutes
`gpu call failed: WindowServer[146] slot 0 BoMap -> 0xe00002be (NoResources)`, then loginwindow, Dock, Finder and SystemUIServer
went and WindowServer aborted (`exit: pid 146 WindowServer status 0x6`): back to the login window, again and again. Every boot also
had `Installer Progress[102] slot 5 BoMap -> BadArgument` and `MenuBarAgent[203] slot 5 BoMap -> BadArgument`. The last `MEM` row
before it: `pool 1024 used 936 imp 5316 coh 1 vm 1795 sc701 Window:1061+92` (imp: the VM's mapping records; vm: MiB mapped; sc: own
BOs outside the pool; WindowServer 1061 MiB of own BOs and 92 of imports). What the code says:
- **NoResources**: for the render server (no reserve) a BoMap can only run out of the shared VM's mapping records (5316 of 32768:
  not those) or of its table ranges, 262144 of them, one per physically contiguous run. A pooled BO is one range; a scattered BO or an
  import is about one per 4 KiB page: 701 MiB outside the pool plus the imports is about 200 000 ranges, and a 64 MiB Metal heap
  block is 16384 more. Fixed three ways: the table holds 524288 ranges (`NativeAdrenoVmMaxSpans`, 20 MiB of records), the pool is 2
  GiB (above), and the next run says which limit with its figures (below).
- **BadArgument**: the window check (`ovf 2` in the meter line). Turnip opens a probe connection for GetDeviceInfo, keeps its window
  and closes it; the device's own connection can get another slot (both failures were in slot 5) with another window, and every BoMap from the
  probe's window falls outside the device's. Fixed in Turnip (gpu-userspace.md, 0006): the device takes its own connection's window.
  On the host the old Turnip fails exactly so (`kernel BoMap failed: 0xe00002c2`, no device) and 0006 passes (the reslot run).
- **The windows**: WindowServer had 1153 MiB in its 1536 MiB window and iconservicesagent 490 MiB in its 512 MiB large one (Turnip
  refuses an address range on its own side when a window is full: VK_ERROR_OUT_OF_DEVICE_MEMORY, no kernel line), while no small client
  passed 77 MiB of its 448. macOS's 16 GiB table since: slot 0 0x20000000 + 3.5 GiB (up to 4 GiB), slots 1-3 768 MiB from 4 GiB,
  slots 4-31 320 MiB (5 up to 8 GiB, 12 from 8 GiB, 11 from 12 GiB, the last up to 0x3FFFFE000), none across a multiple of 4 GiB.
- **No unmap leak**: freeBo is the one unmap, and Turnip retries a Busy free from its deferred list; the objects followed the clients
  (6 at the login screen, 1950 with 9 clients, 5316 with 24). The new lines below show it per connection.

The new lines: after a refused BoMap's `call failed` line, why: `gpu BoMap refused by the VM: table ranges full, 16384 needed, 11200
free of 524288 (iova 0x..., 65536 KiB in 16384 ranges)`, `... mapping records full, N of 32768`, `... the render server's reserve,
...`, `gpu BoMap refused: iova 0x... + N KiB ends past this connection's window 0x...-0x...`, `... the request: permissions ...
writeback ... shareability ...`, `... handle 0x... is no live object`; and every 30 s while anything changed, and at the next tick
after a refusal, `gpu va/map: VM 5316/32768 records, 231002/524288 ranges (44.0%), 1795 MiB mapped; pool 936/2048 MiB, 701 MiB
outside it` with `gpu va/map: 0:WindowServer 1153/3584M pk1290 3120o 150kr 1:iconservicesag ...` (mapped MiB / window MiB, the
highest end reached in the window, mapping records, table ranges). Read the trend: ranges climbing toward the capacity, a window's
`pk` near its size, records near 32768.

**The first desktop sessions' wired memory (2026-11-12, desk-dev).** WindowServer aborted twice in five minutes on OutOfMemory(Device)
for small textures: the runtime needed new blocks of 16-49 MiB, and the kernel answered `gpu BoAlloc refused: 49 MiB: pool 168 MiB free,
largest 19; then no pages from XNU (0xe00002bd NoMemory)`: the pool (1024 MiB: the 2048 MiB is never granted, §8 "The BO pool") had room but no
extent that large, and XNU refuses a kernel allocation outright when its wired pages plus the free target would pass `max_mem`
(xnu `vm_page_alloc_list`; `vm_stat`: 5.8 GiB of 8 wired, of which about 1.6 GiB were phantom: the 2048 MiB pool request's
pages, given back gobbled and still counted as wired, `docs/bringup-debugging.md` §6). The GPU's share then: the pool 1024 MiB, 872 MiB of own BOs outside it, about
430 MiB of pinned imports: about 2.3 GiB. Since: a pooled BO may be cut from up to 64 free extents (`NativeAdrenoPoolMaxPieces`,
write-combined pool, not for a one-span request), a new process's failures are counted (and written) apart from an earlier process
of the same name, and Turnip 0009 gives idle caches back and asks every GPU process for its cache when a BoAlloc finds no memory.
Evidence, figures and what is still open: gpu-userspace.md, "Out of device memory on the first desktop sessions".

**The login screen's flicker and white bands (GPU side).** NativeGopDisplay copies WindowServer's frame into the framebuffer after
the GPU's fence of the newest job handed out when the swap was programmed, at most 50 ms; then it copies anyway. In attend4 its 10 s
lines show `6 gave up after 50 ms` in the first window of the login screen and 1-4 in many later ones (7-8 a run, in the 11-11 runs
without the idle levels as well): each such copy takes a frame the GPU has not finished, i.e. cleared but not yet drawn regions, white
bands in a sysmem render pass that draws top to bottom. The ring is in order, so the wait covers every client's earlier work (the
wallpaper's decoder, an app) and the frames run at 160-342 MHz (the annibale ceiling). From the GPU side the fix belongs to the copy:
never show a frame whose fence has not passed (keep the previous one and copy at the next tick, or wait longer), and hand a swap's
surface back to WindowServer only after its copy (a buffer re-rendered while it is being read gives the same bands). Faster frames
help too: GMEM rendering (`piano-tu-debug=none`, gpu-userspace.md) and a higher ceiling once thermals allow. Done on the copy side
(2026-11-12, native-gop-display.md §5a): a job is drawn only once its swap's fence passed (the hang guard is 1000 ms; a job still
unfinished then is left undrawn and the ticks retry: `the GPU had not finished a frame after 1000 ms ...`), and a swap completes only
once its own job is done (`native-gop-display-defer=2`), so a surface goes back to WindowServer only after the copy of the frame that
replaced it.

### 9. Fallback

`piano-gpu` absent: software compositing (soft-metal.md). After S9 the accelerator exists; a failed stage publishes nothing.

### 10. Open questions

1. Does Gunyah on piano keep only ACTLR `0x303` (13T)? (S3 trace + survey after S1.)
2. Does the SCM path (GPU_INIT_REGS, PAS 13 with piano's ZAP) work from XNU at EL1 on piano? (S2, S7.) Every SCM request and the
   ZAP's whole PAS sequence hold the kernel-wide secure-call lock, whose word PianoA830 owns (`../scm-lock.md`, 2026-11-11).
3. DRV-2 sharing: PianoPower (PianoAdsp's lcx/lmx), PianoWifi and PianoKeyboard (regulators) take `sm8750_rpmh_drv2_owner` around
   every vote now, as PianoA830 does (2026-11-11 tree); none of them votes cx/mx or the DDR BCMs. `piano-gpu-idle=2` sends at run
   time (a vote pair per idle period), so the lock matters more than at the boot's few votes; on the tablet, the TCS lines of each
   driver with `piano-gpu-idle=2` and `piano-power>=2` together are still to be seen.
4. Real Metal client count on macOS (32 slots); the 3200x2136 hang seen under virgl.
5. Whether the 50 ms fence wait is ever reached (NativeGopDisplay's 10 s line), and the real frame time on the panel.
6. What the boot chain leaves in the LLCC ISLAND1 slice, and whether the HLOS's stores to it stick under Gunyah (Linux programs it from
   the same VM; the read-only line of every GPU boot, then `piano-llcc-island=1`: power.md §6 L0, L1).
7. Whether the GPU's lowered votes show in the RPMh counters while suspended (G1-G3): the keepalive BCMs (SH0/MC0 at x = y = 1, CN0)
   persist without a SLEEP set, and UFS/USB/PCIe have no kOff yet, so `cxsd`/`ddr` may stay still until those land.

### 11. Licence note

Adreno830, ArmSmmu4K, AdrenoPM4: MIT (their LICENSE files in `package/PianoA830`). Board glue and tooling: BSD-2-Clause-Patent
(`package/PianoA830/LICENSE`). Linux/KGSL: specification only. Vendor firmware: never in this repository.

#### 607 MHz qualification (R3a)

The exact combination `piano-gpu-maxlevel=7 piano-gpu-dcvs-max=607` selects C5 qualification. It requires profile 1,
speedbin 0 (the 11 public levels), ACD off, HFI 0, host rails 1, boot/floor DDR 11, governor on, minimum 160 and idle 1.
S0 validates and prints every ARC/GX/dependency/CX/BCM row before any high-frequency permit. BX is conditional on a usable
cmd-db resource and uses the rounded GX corner in bits 25:20; absent/dummy BX retains the no-constraint bits.

The mode starts at 160 and stays under 342 until two fresh 5-second msm/quiet rounds and all eight GPU sensors are healthy.
`machdep.piano_gpu_qual607` reads enabled/ready/high/sticky in bits 0..3 and the first exit reason above bit 8. Write 1 once
to request the permit; write 2 once while the acknowledged level exceeds 342 to schedule at the 600-second boundary the discard of the matching ACK of a real queued
runtime id 30. Startup M9 and unrelated ACKs are never injected. The normal soak is 600 seconds, with at most 2 seconds for
the final injection; this absolute permit cannot be renewed. A 2.5-second heartbeat lease also constrains votes and wakes.

Before arming, a hot or invalid sample clears readiness without setting the armed-run fault reason. `R3a TEMP` separately
reports `inhibit`: bit 0 invalid GPU, bit 1 invalid/stale board, bit 2 GPU at70 C, bit 3 board at its limit, bit 4 awaiting
two advancing cool rounds. Board freshness allows at most10 seconds; it is independent of the2.5-second heartbeat lease.
Complete qualification records are available through read-only `machdep.piano_gpu_qual607_log` (`C5LOG-v1`), allocated only
for this mode. Its8192 bounded records include sequence/length framing and explicit overwrite/rejection information;
an overwritten or incomplete capture cannot establish qualification. Console and unified-log delivery are supplementary.

Any sampled GPU temperature at70 C, quiet at40 C, msm at65 C, invalid/stale sensor input, expired permit or runtime vote
failure closes submission and latches a boot ceiling of 342. The driver stops the GMU, verifies CM3 reset, both GX-off/clock
bits, CFG power-down and RSCC completion, restarts M9 at 160/bus2, and reopens only after CP/secure initialization succeeds.
Further errors still receive strict shutdown; exhausting the recovery budget does not skip power-off. Cooling below60 C
can restore 342, and thermal/unknown/external caps can still reduce to 160. The governor and 70/60 hysteresis are unchanged.
Unconfirmed shutdown or an expired 5-second failure deadline triggers independent native PSCI power-off, then reset if it
returns; that emergency deliberately bypasses filesystem/IOKit shutdown. Use only volatile qualification images.

Host negative tests cover conditional BX, 11/14 table layouts, applied-but-discarded/late/short/status ACKs, strict stop and
restart failures, repeat faults, stopped heartbeat, transient hot samples, and sticky thermal/external/park/wake paths.
`gpu-qualification-load.m` moves its own windows without Automation consent. A separate fresh Metal client clears and reads back 196608 pixels in each phase, including after recovery. The offline checker recomputes the actual
tables before permit and adjudicates normal/injected phases. Real high-frequency stability, benefit, temperatures and GUI
recovery remain tablet gates. These operator limits are not OEM skin-safety certification or permission for 734 MHz.

#### User BO fallback without a lifetime kernel mapping (experimental)

`piano-gpu-user-vm=1` selects a prepared, wired named VM object for non-contiguous user BOs that cannot use the shared pool.
Without it, the existing mapped fallback remains the control. Kernel ring, fence, firmware and SMMU objects, explicitly contiguous
requests and the pool keep their existing backing. The new path selects the VM object's CPU cache mode before prepare, uses VM
zero-fill and retains that descriptor for CPU views; CPU leases and GPU fences still block release. This removes fallback-sized
kernel VA use, but still wires physical pages while the BO is live. It is not yet tablet-qualified.

Every failed BoAlloc records its stage, byte request, returned status and pool/fallback totals under the connection lock, in both
modes. A descriptor factory returning null cannot expose its inner XNU status: `inner=not-exported` must not be read as evidence of
KERN_NO_SPACE. Periodic `gpu bo memory` and `gpu bo lifetime` lines separate mapped own bytes, unmapped own bytes and imports, with
allocation/free counters and mapped KVA accounting (pool included). Shared-range occupancy/largest hole remain unavailable.
Host ASan/UBSan coverage exercises zero-fill, descriptor retention/cache choice, GPU maps, CPU leases, pending fences, free,
double free, process-exit teardown, failure cleanup and quarantine. Actual VM/cache/DMA correctness and sustained desktop use
remain tablet gates.

The backing selection is announced on the direct startup IOLog channel, before the asynchronous GPU ring exists. The unchanged
576-byte `Adreno830Status` ABI now counts `retired` at offset 200 from A830Fence's single queue accountant: the wrap-safe number
of newly observed hardware fence seqnos, including completions whose latency stamps aged out, excluding recovery skips and forced
completions. Repeated waits, display queries and IRQ/DCVS observations do not count a completion twice. This counter starts when
the accountant starts and is separate from caller WaitFence timeouts (including polls) and display fence deadlines.

The explicit `piano-gpu-r3b=1` switch selects the bounded R3b-607 engineering thermal contract only with the existing
level-7/607 qualification configuration. One 100 ms eight-channel guard owns the 80 C soft / 75 C continuous-2 s up /
85 C hard policy, with a 250 ms snapshot lease; normal down steps are at least 500 ms apart and stop at a 342 MHz ceiling.
Board msm/quiet limits 62/37 C cap at 342; two fresh 60/35 C rounds release that cap. Hard 65/40 C board limits, invalid
or stale sensors trigger a fresh 160 MHz / bus 2 runtime ACK with submissions temporarily retried and existing work left
in place. An asleep GPU defers the low vote to its next M9. An unconfirmed low vote or a real fault uses checked strict-off
and a fresh 160 MHz M9. Both paths latch the 342 MHz ceiling for the boot. The opt-in `piano-gpu-r3b-exit-test=1`
holds the cool control at 342 MHz and disables high qualification. Root commands 3 and 4 on the existing sysctl
inject one board-hard predicate at low temperature and then drop one matching fresh 160 MHz runtime ACK.
105 C invokes the independent unsafe halt. R3b THERM/LIVE/WORK/EVENT records extend the read-only C5LOG export with guard
peaks, cap changes, cumulative acknowledged residency and queue/service costs. These are experimental parameters,
not a measured skin-temperature bound or daily qualification; other modes retain their existing thermal policy.
The guard sequence counts consecutive VALID TSENS register reads; the hardware exposes no conversion sequence here,
so this is not evidence of an independent ADC conversion per read. DISPLAY period records keep copy/composition costs
separate from WORK queue residence and service costs.

In R3b with exit-test mode off, `piano-gpu-dcvs-min=607` selects the sustained-residency qualification. The request
floor follows the effective guard ceiling, including the initial 342 MHz cap. Its absolute 625-second permit includes
time for the four guarded up-steps and at least 600 seconds of acknowledged level-7 residency when conditions allow.

#### Docked skin table, the binding limit and the Android-curve default (gpu/throttle1, 2026-11-24)

- **Android-curve preset** (`package/include/PianoGpuAndroidPreset.h`): with `piano-gpu` >= 2 and none of the 15 GPU qualification
  arguments on the command line (`piano-gpu-r3b`, `-daily`, `-fullopp`, `-governor`, `-profile`, `-speedbin`, `-dcvs`, `-maxlevel`,
  `-dcvs-max`, `-dcvs-min`, `-acd`, `-hfi`, `-rails`, `-ddr`, `-ddr-floor`) they read as the installed line gives them (R3b daily
  guard, bin-2 curve 222..1100 MHz, ACD, KGSL-style governor). One given argument turns the whole preset off (a test image is never a
  mix); `piano-gpu-android-curve=0` turns it off. PianoPolicy reads the same preset for the GPU maximum Power Saver's 342 MHz acts on.
- **Skin table** (`piano-gpu-skin-table`, default 1; root `machdep.piano_gpu_skin_table`, fullopp only): 1 = docked, one GMU level
  per 2 C band of the virtual skin: 1050 MHz from 35 C (clear < 33), 967 from 45 (< 43), 900 from 47 (< 45), 832 from 49 (< 47), 734
  from 51 (< 49), 607 from 53 (< 51), 525 from 55 (< 53); 0 = Android's normal scene (1050 from 25 C, 734 from 45 C). Both: no usable
  reading and XO >= 78 C cap 734, the die ladder (95 / 90 C), the guard exit (raw 100 C, XO 90 C) and the unsafe exit (105 C).
  **combined8**: while PianoThermal's `machdep.piano_cpufreq_skin_policy` reads 1 (default) the guard uses table 2, the hardware
  safety envelope (1100 MHz under 42 C, 1050 / 967 / 832 / 734 at 42 / 43 / 44 / 44.5 C, 607 at the 45 C touch ceiling, 342 at 47 C,
  each left 1 C under; no reading 607); this switch decides only with the policy 0 ([thermal.md](thermal.md) §16).
- **Power policy** (`PianoGpuCeiling.h`; PianoThermal reports the state through `piano-gpu-power-state`, read-only
  `machdep.piano_gpu_power_state`): **1 floor** on external power while performance is released (PianoThermal's `Perf.h` PowerState
  ac-strong, `acReleased`, the same computation as the CPU's floor: the battery-balance latch `BalanceGate`, released while the
  battery is not draining, never from a source under 5 W, always at 80 % or more; [thermal.md](thermal.md)), any Energy Mode but
  Low Power, or on battery
  with High Power: every submission holds
  `piano-gpu-ac-floor` MHz (default 607; root `machdep.piano_gpu_ac_floor`, 0 = off or 222..1100) or more for 80 ms, an idle GPU
  votes as before. **2 Low Power ceiling** in Low Power on any source: `piano-gpu-lpm-cap` MHz (default 342; root
  `machdep.piano_gpu_lpm_cap`, 0 = off or 160..1100) in ceiling slot 3. **0** otherwise (Automatic on battery, any mode on a weak
  source): the governor alone. **battery-strict**: on battery under `machdep.piano_gpu_battery_strict_pct` (default 30 %,
  0 = off; entered under it, left at +3 or on external power) the Low Power ceiling whatever the Energy Mode, and no floor.
  **Battery guard** (combined8; PianoThermal's `machdep.piano_cpufreq_battery_guard`, param4 of `piano-gpu-power-state`): pack 45 C
  no floor (reported as the governor), 48 C (left under 45) and 55 C the Low Power ceiling in every Energy Mode, at 342 MHz or lower
  even with `machdep.piano_gpu_lpm_cap` 0. Every other ceiling (thermal, skin table, knob, slots) wins in every state. The levels come from
  the compositor fence model 1.5 + 6.4 x 222 / MHz ms (7.4 ms heartbeat to flush measured at 222 MHz): 607 is the lowest level
  at 4 ms or less for 120 Hz; 342 is the lowest level that keeps a 60 /s cadence in every latch phase with 1 ms of margin
  (222 MHz: 7.9 of 8.33 ms). Log `power policy: state N (...)` on each change. Host tests: `test_a830dcvs` (`testAcFloor`),
  `test_gpu_ceiling`, PianoThermal `thermal_host`. Not yet run on the tablet.
- **Binding limit** (`adreno830/A830Bind.h`): the LV line ends with `bind=` (lpm, thermal, sweep, top, ladder, skin25, skin45, skinband,
  xo, skin-unknown, hard, startup, permit, knob, boostcap), `why=` (`demand` when the governor votes below the cap) and `tab=`; its
  `cap=` is `A830Dcvs::ceiling()` (it could not exceed 7 before). `machdep.piano_gpu_state` (read only, once a second): `at_us lvl mhz
  cap cap_mhz why bind want table band step ext skin_dC skin_ok raw_dC filt_dC xo_dC latched high`.
