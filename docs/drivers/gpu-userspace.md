# GPU userspace on the A830: the VM's Metal plugin, Turnip on Adreno830's ABI v2

## Daily status (2026-11-27)

The installed daily build is **v13.1y12q**. WindowServer and apps use the Adreno 830 Metal plug-in. The November 26
installed v13.1y12l check verified the plug-in through the App view and passed **30/30** graded ImageIO, Core Image on
Metal, MetalKit texture and Quick Look paths, including the 4032-pixel JPEG and HEIC cases. That build verified 64 client
windows of **4 GiB** in a 256 GiB GPU aperture, a 1 GiB per-object limit and **4 KiB paged GPU memory capped at 7168 MiB**,
with no GPU open refusals or page faults. [November 26 Metal results](../results-2026-11-26.md#core-image-and-metal) · [PianoA830 kernel driver](gpu.md)

- **Chrome on installed v13.1y12q, November 27.** With no GPU, WebGPU or sandbox flags, **6/6 WebGPU contexts** opened on
  `qualcomm` / `adreno-8xx` (`fallback_adapter = false`). Compute results were correct, offscreen and canvas `bgra8unorm`
  readbacks were exact, and context-provider, ring-buffer and transfer-buffer errors were zero. **WebGL 2 reached 37.89 fps**
  at 3200 × 1738 through ANGLE Metal (`Adreno (TM) 830`, `GraphiteDawnMetal`). Kernel patch **0075** supplied **47-bit user VA**
  (`machdep.virtual_address_size = 47`). All **17/17 Chrome processes** reported secure V8 sandbox mode (bucket 0,
  `ReservationSizeGB = 1152`). The run recorded zero crashes, PianoA830 failures or sandbox denies.
  [November 27 Chrome results](../results-2026-11-27.md#chrome)
- **Safari on installed v13.1y12o, November 26.** WebGPU and WebGL 2 passed. On the earlier v13.1y12m check the WebGPU
  page ran at about 52 fps with correct readback. [November 26 browser follow-up](../results-2026-11-26.md#v131y12o-installed)

The installed ten-minute Metal sustain run is complete. Chrome on RAM boots remains open.
[Installed Metal sustain results](../results-2026-11-27.md#sustained-metal-3d-installed-v131y12q) · [Support status](../STATUS.md) · [Hardware backlog](../BACKLOG-hardware.md) · [Metal sustain check](../tools/metal-sustain.md)

## Metal bridge host audit

The in-tree patch series lives under `tooling/metal/turnip-a830/`. Mesa 0016 carries the ABI reply-length, fence and CPU lease fixes.
Frontend 0012 leaves a failed command's drawable unpresented and lets the completion handler report the error. The optional GPU-private
allocation remains gated on the existing Query bit and limited to internal, GPU-only scratch. Import and map rollback preserve the
kernel's ownership until backing can safely be released.

The builder applies Mesa, frontend and plugin patches with zero fuzz and refuses reversed patches. It invalidates the Mesa stamp
before restaging. The generated ABI wrapper carries source-independent text. Plugin linking strips debug-map paths with `ld -S`
and only replaces the old executable after a successful link. The bundle check refuses checkout, home and per-user temporary paths
before staging. The relinked legacy Rust archive still contributes compile-time source paths. Supply a bridge built with Rust source
path remapping through `PIANO_METAL_BRIDGE`; the existing archive remains appropriate for local software-CP tests.

The offline host suite uses the real kernel-side BO, VM, ring and user-client code with software CP/SMMU peers. The focused
`--bridge-regressions` run needs binaries with both patches. It covers fence values in the upper 32-bit half and rollover, an empty
submit behind pending work, malformed reply and CPU-view lengths, an injected reset status in a wait-any call, and successful and
refused Metal command buffers with drawable handlers. [Host runner](../../tooling/metal/check-turnip-a830-host.py) · [Fix-image gate](gpu.md#fix-image-gate)

The RenderBox and Core Animation trace tool checks arguments and reports setup, completion and PNG export errors. It releases its
IOSurface, pixel-buffer and Core Graphics references on exit. [Render trace source](../../tooling/metal/turnip-a830/render_trace_host.mm)

## Historical GPU bring-up

These notes record the original ABI and plug-in work, login-window and desktop runs, and the limits and open items of
those builds. The [first desktop work](#desktop-readiness-2026-11-11) follows the November 11 login-window capture.

### 1. Purpose

WindowServer and every other Metal client get a real Metal device on piano's Adreno 830. The userspace is the one that drew the macOS 27
desktop in the VM (`NativeAdrenoMetal.bundle`: plugin, frontend, Rust bridge, metal2vulkan, Turnip). Only Turnip's transport changes.
In the VM, Turnip's darwin backend reached the host GPU through virtio-gpu (the `dwv` backend, accelerator open type 0x4149).
Natively it uses its NativeAdreno backend (open type 0x4147) on Adreno830's user client, as on the OnePlus 13T.

| Piece | Natively | Source |
|---|---|---|
| `Contents/MacOS/NativeAdrenoMetal` (plugin + frontend + bridge) | the VM's plugin and bridge, its frontend with one patch, plus an abort reporter, linked here (CDHash `3b48e955…` with frontend 0003, 2026-11-12; `9c42e844…` since the evening of 2026-11-11; the login run had the VM's binary, `ea549d13…`). The objects are compiled without objc_msgSend selector stubs, which makes the link reproducible | the repo-owned plugin adapter, UniXNU-turnip `drivers/AdrenoMetal` + `tooling/metal/turnip-a830/frontend/`, `tooling/metal/turnip-a830/abort_reporter.mm`, verified `PIANO_METAL_BRIDGE` archive |
| `Contents/MacOS/libvulkan_freedreno.dylib` (Turnip) | rebuilt: the VM's Mesa tree, `NativeAdrenoABI.h` v2, 8 patches (CDHash `33f6503b…` with 0008, 2026-11-12; `5efbe639…` with 0006; `205e665f…` with 0004/0005, `031df58a…` with 3, `eaa367a2…` with 2 in the login run; cold builds byte-identical) | Mesa `cecc0e9` + 23 VM-era patches (`tooling/metal/UPSTREAM`) + `tooling/metal/turnip-a830/mesa/` |
| `Contents/Info.plist` | the VM's (`org.droidvm.NativeAdrenoMetal`, a legacy bundle identifier kept as staged; principal class `NativeAdrenoMetalDevice`) | |

The Turnip patches (`tooling/metal/turnip-a830/mesa/`):
- `0001-turnip-darwin-native-a830.patch`:
  - The virtio-gpu backend runs only with `TU_DARWIN_VIRTGPU=1` (`=probe`: the VM's board probe). So no Metal process opens the
    accelerator with type 0x4149.
  - A `dsb sy` before every Submit and at the end of `vkEndCommandBuffer`. Command streams are CPU writes into write-combined BO
    views, possibly recorded on another core. This is the 13T's fix D1 on the same A830.
  - `gpu_id` 830 for chip `0x44050001`. The decode formula would give 6850.
- `0002-turnip-darwin-tu-debug-file.patch`: without `TU_DEBUG`, the first line of `/private/var/ngpu/debug/tu-debug` stands in for
  it. A system daemon's environment comes from a launchd job on the read-only system volume.
- `0003-turnip-darwin-failures-on-stderr.patch`: a release build's `vk_log` is silent, so nothing of a lost device or a refused
  allocation reached any log. A lost device's reason is now written once per device and queue (`MESA: error: device lost
  (tu_knl_darwin.cc:<line>): <what> failed: 0x…`), and every failing kernel method the first time per method and status, then at the
  10th, 100th, … (`TU: error: NativeAdreno: kernel BoAlloc failed: 0x… (1 time)`). The answers the backend expects are left out.
- `0004-turnip-darwin-max-bo-size-limits.patch`: the kernel refuses a BO or import past Query's `max_bo_bytes` (256 MiB) with
  BadArgument, while Turnip advertised 4 GiB: an 8192x8192 RGBA8 texture reached the kernel and its client saw out-of-memory. Now
  `maxMemoryAllocationSize`, `maxBufferSize` and images' `maxResourceSize` are capped at it, and a larger BO is refused before any
  kernel call (`NativeAdreno: a BO of N MiB is past the kernel's per-object limit of 256 MiB (maxMemoryAllocationSize); refused (1
  time)`). Metal follows: `MTLDevice.maxBufferLength` is 256 MiB (was 4095), a buffer of exactly that is made, one byte more and an
  8192x8192 RGBA8 texture are refused by the frontend without a kernel call (`check-turnip-a830-host.py`, plugin_host section 5).
  Since 2026-11-12 piano's kernel answers the connection's GPU window there (0008 and
  [Allocation limits and the video wallpaper](#allocation-limits-and-the-video-wallpaper-2026-11-12)).
- `0005-turnip-darwin-tu-debug-boot-arg.patch`: `piano-tu-debug=<flags>` on the boot line (read through `kern.piano_bootargs`, the whole merged line, k27 0071: the key is seen from the ADT tail too) stands in for
  `TU_DEBUG` and wins over the seed's `tu-debug` file; `piano-tu-debug=none` means none at all (Turnip picks GMEM or sysmem per
  render pass). WindowServer says which: `TU: info: TU_DEBUG=sysmem from /private/var/ngpu/debug/tu-debug` or `... from boot
  argument piano-tu-debug`. The sysmem/GMEM A/B is two boot lines over one seed (below).
- `0006-turnip-darwin-device-window.patch` (2026-11-12): the enumeration probe's connection reads GetDeviceInfo's GPU window and closes;
  the device's own connection can land in another slot with another window (the first desktop, run attend4: `Installer Progress` and
  `MenuBarAgent` in slot 5, every BoMap BadArgument, no Metal device). The device now takes its own connection's window before its
  address heap is seeded, and says so once: `TU: error: NativeAdreno: this device's GPU window is 0x... + 0x..., the enumeration
  probe's was 0x... + 0x... (another slot); the device takes its own` (not an error: a note that it happened). gpu.md §8, "The first
  desktop's address space".
- `0007-turnip-darwin-sysmem-feedback-flush.patch` (2026-11-12): in a sysmem pass, a draw whose fragment shader reads an input attachment
  of the subpass (Metal's framebuffer fetch: Core Animation's glass, backdrop and vibrancy draws, RenderBox's clips, blend modes and
  shadows) first cleans the CCU, invalidates UCHE and waits for the earlier draws' writes, under `CP_COND_REG_EXEC` on the render mode
  (GMEM and binning skip it). `TU_DEBUG=nofbflush` leaves it out, `fbflushall` puts it before every draw of the plugin's feedback-loop
  subpasses. Why: [The login window's rendering](#the-login-windows-rendering-2026-11-12).
- `0008-turnip-darwin-object-limit-window.patch` (2026-11-12): the per-object limit (0004's `max_bo_size`: `maxMemoryAllocationSize`,
  `maxBufferSize`, images' `maxResourceSize`, the refusal before the kernel) is Query's `max_bo_bytes` within the connection's GPU
  window, and the device's own connection takes its own when it differs from the probe's (`TU: error: NativeAdreno: this device's
  per-object limit is N MiB, the enumeration probe's was M MiB; the device takes its own`). A BO larger than its cache budget is asked
  at its own size, not its size class (a 16384x16384 texture would have asked 1.25 GiB for 1 GiB). Each BO of 256 MiB or more larger
  than all before it in the process: `TU: info: NativeAdreno: a BO of N MiB, the largest so far (per-object limit L MiB, GPU window W
  MiB)`. `tu_darwin_limits()` (exported) gives the frontend the limits it answers Metal with.
  [Allocation limits and the video wallpaper](#allocation-limits-and-the-video-wallpaper-2026-11-12).
- `0009-turnip-darwin-idle-trim-reclaim.patch` (2026-11-12): every BO is wired memory of the system, and the first desktop sessions ran
  out of it. A cached BO no allocation took within `TU_DARWIN_BO_CACHE_AGE_MS` (2000) goes back to the kernel, by a one-shot timer
  armed only while something is cached or a freed BO waits for its fence (an idle process with nothing cached is never woken), which
  also reaps the freed BOs of a process that went idle; the cache budgets follow the connection's window (render server 96 + 16 MiB as
  before, a large client 32 + 8, a small one 16 + 4); a BoAlloc that finds no memory asks every GPU process for its cache (the Darwin
  notification `org.unixnu.piano.gpu-reclaim`) and is tried again over about 120 ms (`TU: error: NativeAdreno: a BoAlloc found no
  memory; every GPU process was asked for its cached BOs; made after N waits`).
  [Out of device memory on the first desktop sessions](#out-of-device-memory-on-the-first-desktop-sessions-2026-11-12).

The frontend patches (`tooling/metal/turnip-a830/frontend/`, applied in order after `tooling/metal/turnip-a830/frontend/piano-frontend-patch.py`):
- `0001-…patch`: the stderr copy of its `NBLOG` lines is rate-limited per call site (8 lines, then the 16th, 32nd, … with the count);
  `no device answer` goes to the unified log only; `computeCommandEncoderWithDispatchType:` with a concurrent type returns the serial
  encoder instead of failing the command buffer.
- `0002-frontend-render-barrier-policy.patch` (2026-11-12): which render-pass memory barriers are kept, `piano-metal-barriers=all|small|none`
  on the boot line, else the first word of `/private/var/ngpu/debug/render-barriers`, else `none` with `com.droidvm.nmb-no-render-barrier`,
  else `small` (the VM's rule: none in a pass into an IOSurface of more than 4 Mpx, which every full-screen window's surface is natively).
  Each barrier left out in such a pass is an `NBLOG` line (`render memory barrier left out in a N-pixel surface pass (M so far; ...)`).
- `0003-frontend-surface-texture-sizes-limits.patch` (2026-11-12): no fixed cap on two-plane YCbCr surface textures (the VM's rule
  refused every one over 1 Mpx but 4:2:0 plane 0 in WindowServer, the login window's aerial frames among them); every refused or large
  texture, buffer and surface texture is on the console with its geometry and the memory it took; the device's texture dimensions,
  `recommendedMaxWorkingSetSize` and `currentAllocatedSize` answered from Turnip (`tu_darwin_limits`) and the runtime, and a `native-metal:
  limits: ...` line per process. [Allocation limits and the video wallpaper](#allocation-limits-and-the-video-wallpaper-2026-11-12).

The abort reporter (`abort_reporter.mm`, ours) is NativeSoftMetal's, see the desktop section.

ABI: `NativeAdrenoABI.h` from `package/PianoA830/` when the kernel side has it, else Adreno830 `1a13210`'s
(SHA-256 `20ac9298…70d2` by default for an explicit override). The backend also uses one name v2
lacks, `NativeAdrenoParamsOwnedCoherent` (Adreno740's v2 flag for IO-coherent BOs, value 2), added by
`tooling/metal/turnip-a830/NativeAdrenoABICompat.h`. Adreno830 never sets it, so CPU views of BOs stay write-combined.

Turnip uses selectors 1–16 with either setting of `piano-gpu-abi-ext`. The optional NativeMetal extension uses the same `0x4147`
client and NTNL tunnel. Check Query flags `0x08` and `0x10` for the fixed manifest and its tagged-entry/surface-generation support.
Each Method 19 request has room for 128 IBs. Split a larger workload and use the returned fences to chain requests. See the
[PianoA830 ABI](gpu.md#5-iokit-family--abi) for the wire records and the A830's FIFO and cache behavior.

NativeMetal's XNU backend at `b17c4b7` accepts A740 and A750 chip IDs. A830 needs its own chip support and Gen8 command emission.
The backend can fall back from variable-length Method 21 to fixed Method 19 and from the shared `STAT` page to fence calls.
PianoA830 uses its existing cache maintenance for both plain and manifest submissions. The type-0 OpenGL drawable broker is a
separate client contract.

### 2. Build, check, stage

Supply the verified Mesa, frontend, bind-helper and path-remapped bridge inputs before building the bundle.
Set `PIANO_A830_METAL=0` for an image that omits this staging step.
[Metal inputs](../../tooling/metal/UPSTREAM)

```sh
tooling/metal/build-turnip-a830.sh           # -> out/turnip-a830/NativeAdrenoMetal.bundle (about 50 s cold on the M1 Pro, seconds after)
python3 tooling/metal/check-turnip-a830-host.py   # the offline ABI handshake and the plugin checks (§3), about a minute
# staging alone (build-native-image.sh does it by itself when PianoA830 is linked):
python3 tooling/k27/stage-soft-metal.py --out out/turnip-a830/stage \
  --file out/turnip-a830/tu-debug:private/var/ngpu/debug/tu-debug out/turnip-a830/NativeAdrenoMetal.bundle
```

`tooling/k27/build-native-image.sh` builds and stages this whenever `PianoA830` is linked, either from the list or from
`PIANO_EXTRA_KEXTS`. `PIANO_A830_METAL=0|1` overrides that. The result goes to `out/turnip-a830/stage/{scratch-data.img,kernel.macho.trustcache}`,
and the image takes those files unless `PIANO_SEED` / `PIANO_TRUST` name others. The staging is redone only when the input seed, the
input trust cache, the stage script, the bundle's files or `PIANO_A830_TU_DEBUG` change (`out/turnip-a830/stage/stamp`).
For reproducibility, Mesa's generators run with `PYTHONHASHSEED=0`, and the plugin's objects are
compiled without objc_msgSend selector stubs (ld-1267 orders the stubs it makes differently from link to link; without them ten links
were identical). So the staged seed keeps its identity across rebuilds (the login run of 2026-11-11 had the VM's binary).
`PIANO_A830_TU_DEBUG` defaults to `sysmem` (no GMEM rendering, the plan's first bring-up setting); `PIANO_A830_TU_DEBUG=` stages none.
NativeSoftGpu and PianoA830 together are refused: Metal takes the first accelerator and SkyLight the first device's port.

Measured 2026-11-11: the staged seed is 124.6 MB packed (the input was 84.0 MB), so the macOS RAM image grows by about 40 MB to about 245 MB.
Check that ABL's `max-download-size` takes it before the first run.

### 3. The offline ABI handshake (`check-turnip-a830-host.py`)

The bundle's own arm64e Turnip runs on this Mac against Adreno830's host copy of its kernel stack. That is
`tests/hostsim/host_gpu_service.cpp` with `HOSTSIM_GPU=a830`: the real GPU-context bring-up, VM, ring, submit and user-client code
over software SMMU and CP peers, the A830's device facts and the render server's slot-0 window. The host copy is reached through its
IOKit shim (`DYLD_INSERT_LIBRARIES`). The shim answers as the tablet must: service `AGXAccelerator`, open type 0x4147 only, every
method through the NTNL tunnel of one admitted selector. PAC is active for arm64e processes on this Mac, so the pointer-authentication
ABI is exercised too. No GPU is used. The software CP retires every submission without executing it, so no pixel is checked.

Result 2026-11-11, all pass:
- `vulkan_smoke`, with 16 KiB pages and with 4 KiB pages (the tablet's): device `Adreno (TM) 830` (vendor 0x5143, device
  0x44050001), a 1 MiB BO mapped through the kernel's descriptor, a fill submitted and retired, 0 kernel objects left. Trace: two
  `IOServiceOpen(AGXAccelerator, 0x4147)` (the enumeration probe is closed again, then the device opens), no 0x4149, methods
  Query, GetDeviceInfo, BoAlloc, BoMap, BoCpuMap, Submit, WaitFence, GetStatus.
- `deferred_bo`: the normal mode and 6 error modes (busy, fence, free, lease, view, map cleanup). Two of the test's expectations
  are the 13T Turnip's policies, which this Turnip does not share:
  - the BO cache keeps a freed small BO, so mode `normal` runs with the cache off;
  - the deferred-free queue grows instead of waiting for the GPU at 256 entries; `pressure` is checked for exactly that.
- `plugin_smoke` (AdrenoMetal's `NativeTurnipSmoke.h`): a fill, a compute pipeline and a render pass, compiled by ir3 for the A830.
- `plugin_host` (`tooling/metal/turnip-a830/plugin_host.mm`), with both page sizes: the staged `NativeAdrenoMetal` itself. Its frontend
  opens the device on this Turnip. The bridge's AIR fixtures are translated (AIR → SPIR-V → NIR → ir3), then a compute dispatch, a
  render pass into an IOSurface and a blit run. All 3 command buffers complete, with 3 kernel submissions and 1 BoImport (the path of
  WindowServer's framebuffers).
- Added in the evening (all pass): `plugin_host` also runs a desktop session's extras (a heap with placed resources, a 4x MSAA pass
  with resolve, a concurrent compute encoder, a shared event signalled by a command buffer, 24 panel-sized 3200x2136 IOSurfaces
  rendered into and released one after another with no kernel object left behind, an 8192x4096 texture), also as a small-slot client
  (`plugin_host-slot4`: `HOSTSIM_SLOT=4`, a 124 MiB window, so every import's GPU range must come back), and since 2026-11-12 with
  the device's connection in another slot than the probe's (`plugin_host-reslot`: `HOSTSIM_SLOT=4 HOSTSIM_SLOT_REOPEN=5`; Turnip 0006
  passes it, the 0001-0005 Turnip fails it as the tablet did); `abort_reporter-abort`,
  `-exception` and `-fault` (`reporter_host.mm`): the plugin's abort reporter reports and the process still dies with SIGABRT, SIGABRT
  and SIGSEGV.

Kits: Adreno830 `1a13210` is written against ArmSmmu4K `e923329` and AdrenoPM4 `282606b`. The check fetches both as GitHub archives
into `out/turnip-a830/kits`. The standalone ArmSmmu4K checkout in `unixnu-research` is too new: its arena takes page callbacks, from
`48dbd6c` on.

### 4. What the kernel side (PianoA830) must provide

Read from Turnip's darwin backend, the plugin and the frontend. The hostsim already models items 1-5.

1. **Discovery.** An `IOAccelerator` subclass (IOGraphicsFamily, macOS) whose C++ class is named **`AGXAccelerator`**.
   - Turnip finds it with `IOServiceMatching("AGXAccelerator")`, because the plugin sets `TU_DARWIN_SERVICE=AGXAccelerator`.
   - Its personality carries `MetalPluginName = NativeAdrenoMetal` and `MetalPluginClassName = NativeAdrenoMetalDevice`, as the VM-era GPU
     kext's descriptor does (`IOMatchCategory IOAccelerator`, vtable check against IOAccelerator's 272 slots).
   - Beside the Metal pair it carries `IOGLBundleName = AppleMetalOpenGLRenderer` and `IOGLESBundleName = AppleMetalGLRenderer`
     (the 70dd32ea re-land, K15/K18): CGL's renderer discovery (libGFXShared) skips accelerators without `IOGLBundleName`, so
     without it there are zero GL renderers and VLC's `caopengllayer` / mpv's `vo=gpu` cannot make a context. `piano-gpu-gl=0`
     (default 1) is the A/B switch that removes the pair again in `AGXAccelerator::start`.
   - It is registered only when the GPU is up: before then, WindowServer must find no accelerator, or a software one.
   - Only one accelerator may be in the KC.
2. **Connections.** `newUserClient` with type **0x4147** gives one NativeAdreno client, whose user client class is
   `AGXDeviceUserClient` (the name the macOS sandbox profiles admit).
   - Every Metal process opens twice: Turnip's enumeration opens and closes, then the device opens. The slot must be free again
     when `IOServiceClose` returns. The VM-era native log's three `0xe00002d5` refusals were this.
   - Refuse any other type without taking a slot: 0x4149 only comes with `TU_DARWIN_VIRTGPU=1`, and the frontend's display-hold and
     surface-sync connections look for `IOAcceleratorES`, which macOS has not got.
   - Render server: **WindowServer** in place of backboardd, at all six sites in Adreno830's `NativeAdrenoPublish.cpp` (slot 0 and
     its window). The macOS client lists (Dock, Finder, loginwindow, SecurityAgent, ControlCenter, NotificationCenter,
     iconservicesagent, WebKit's GPU process) replace the iOS ones.
3. **Tunnel.** The struct method's input is {`0x4e544e4c` 'NTNL', ABI method, payload} on any admitted selector, and the output is the
   method's exact record. Method `0xffffffff` with no payload answers success. Turnip probes selectors 0..255 and keeps the first
   that answers.
4. **Methods (ABI v2).**
   - Query must answer `abi_version` **2** (else Turnip fails with `NativeAdreno query failed: 0xe00002c7`) and flag
     `NativeAdrenoParamsHostImport`. Without that flag no IOSurface can be imported, so WindowServer has no framebuffer.
   - GetDeviceInfo: chip `0x44050001`, GMEM 12 MiB at `0x4000000`, UCHE trap base `0x1FFFFFFFFF000`, the client window as
     `va_start`/`va_size`, highest bank bit 16, swizzle 6, macrotile 1, UBWC 5, flag `ClientIova`. These are the hostsim's values;
     the board's must match the hardware.
   - BoAlloc (4 KiB multiples) and BoMap (at the client's iova; permissions 1 or 3, writeback 0, shareability 2).
   - BoCpuMap gives a token for `IOConnectMapMemory64(..., kIOMapAnywhere | kIOMapWriteCombineCache)`, which must be honoured as WC.
     BoCpuUnmap releases it.
   - BoFree: `kIOReturnBusy` means try again later.
   - BoImport pins the caller's own 4 KiB-aligned pages, for IOSurfaces. The frontend cleans and invalidates each surface's
     range with `sys_dcache_flush` at commit and completion.
   - Submit takes at most 128 IBs on queue 0. `kIOReturnBusy` means the ring is full, and Turnip then waits for its oldest fence.
   - WaitFence takes slices of at most 100 ms and returns `kIOReturnTimeout`.
   - GetStatus reports faults and suspends; `kIOReturnUnsupported` is accepted as "no counters".
   - GetTimestamp reads the GPU always-on counter. Set/GetMetadata are also called.
   - Queues 11/12 are not used.
5. **Ordering.** Turnip does not CPU-wait for a sync already resolved to a ring fence, so jobs run in submission order on one ring.
   Each job's prologue flushes and invalidates the GPU caches and waits for idle (`NativeAdrenoRing::emitPrologue`).
6. **Display (later).** NativeGopDisplay's CPU copy of a GPU-written framebuffer must wait for the fence of the work that wrote it.
   Adreno740's `native_adreno_fences()` export, which Adreno830 lacks (plan §3), is the way to do that. The copy must also invalidate
   the CPU's lines of those pages, because GPU writes are not coherent.
7. **Not needed now:** virtio-gpu methods, display holds and surface-sync tickets (§6), and GPU-copy present (`fb-gpu`, `0x7000`–`0x7005`).

### 5. Test on the tablet (main session)

```sh
# PianoA830 linked (configs/k27-native-kexts.txt or PIANO_EXTRA_KEXTS), NativeSoftGpu not; the GPU's bring-up arguments are
# the kernel side's (gpu.md §6: piano-gpu=1, the stop=N ladder, trace and status)
PIANO_EXTRA_KEXTS="$PWD/out/k27/kext/PianoA830.json" PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 \
PIANO_EXTRA_ARGS="exec-log=1 stderr-log=1 panic_on_crash_disabled=1 piano-gpu=1" tooling/k27/build-native-image.sh
tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img
grep -E "NativeAdrenoMetal|NativeAdreno|native-metal|NativeGopDisplay: (thumb|first|[0-9]+ swaps)|crash message|exit: pid [0-9]+ WindowServer" \
  logs/native-runs/<ts>-loop/xnu-console.txt
```

The success lines, in order (`stderr-log=1` keeps the first 159 bytes of each write):
1. The kernel side's own publication line, and its log of WindowServer reading `MetalPluginName`.
2. `NativeAdrenoMetal: WindowServer: stubbed <frontend class> <selector>`: a survey of the IOGPU selectors clients ask for, harmless.
3. **`NativeAdrenoMetal: WindowServer: device Adreno (TM) 830 (raytracing disabled)`**: the plugin, the bridge and Turnip are up on
   the kernel client. The same line follows for loginwindow, SecurityAgent and the agents.
4. `NativeGopDisplay: first swap submitted`, `swap layers 0x…: 0: 3200x2136 BGRA`, `first frame (swap N)`.
5. **`NativeGopDisplay: thumb frame N: 3200x2136 'BGRA', P% non-black, mean #RRGGBB, centre #RRGGBB`** with P well above 0. The
   login window is the wallpaper with the user tile and password field: expect most cells non-blank and a non-black mean. The
   27-row character picture shows the field's bright band in the lower middle.
6. No `crash message (SkyLight)`, no CoreAnimation `Assertion failed`, and no repeated `exit: pid N WindowServer`. The software
   path's backdrop assertion and RenderBox abort ([soft-metal.md](soft-metal.md) §11-12) do not apply: Core Animation renders on Metal.

| Line | Reading |
|---|---|
| `NativeAdrenoMetal: <proc>: no device: … IOServiceOpen(AGXAccelerator, 0x4147) failed: 0x…` | the kernel refused the open: `0xe00002d5` busy (no slot, or the probe's not yet freed), `0xe00002e2` not permitted or `0xe00002c1` not privileged (the open type, or the sandbox) |
| `… no external-method selector is admitted for this process` | no selector answered the tunnel probe |
| `… NativeAdreno query failed: 0xe00002c7` | Query's `abi_version` is not 2 |
| `NativeAdreno: tu_physical_device_init failed` | GetDeviceInfo: a chip id or GMEM Turnip does not know |
| `TU: error: NativeAdreno: kernel BoAlloc failed: 0x… (N times)` (also BoMap, BoImport, …), with the kernel's `PianoA830: gpu call failed: <proc>[pid] slot N BoAlloc -> 0x…` | memory or a refused argument; BoImport refused means WindowServer cannot render into its framebuffers. Turnip 0003 and the kernel's event lines (2026-11-11); before them these were silent |
| `MESA: error: device lost (tu_knl_darwin.cc:N): submit failed: 0x…` / `wait fence failed: 0x…` / `GPU faulted or hung` | device lost for that process: the kernel's `gpu recovery` and `gpu hang snapshot` lines say why (Turnip 0003; silent before) |
| `NativeAdrenoMetal: <proc>: no Turnip beside the plugin` | the bundle is incomplete in the seed |

### 6. Performance to expect

- **GPU**: WindowServer composites on the A830. With the annibale bring-up profile the DCVS stays at or below 342 MHz (Adreno830
  README). A 3200x2136 login frame (wallpaper, blur, a few layers) is a few milliseconds of GPU time at that clock, and `TU_DEBUG=sysmem`
  costs bandwidth. For reference, the VM drew the desktop with this userspace on the same GPU, at Linux's clocks, at 60-96 frames a
  second for a heavy window drag (kc283/kc282 in the plugin's notes).
- **Present**: NativeGopDisplay's CPU copy measured 38 ms a frame at 3200x2136 (read 33.7 ms) in the software runs. It stays the
  limit, so expect about 25 frames a second shown, whatever the GPU does. GPU-copy present (plan step 7, `fb-gpu=1`) or DPU flips
  lift it.
- **First boot**: shader translation and compilation for every client (about 40 s cold in the VM). Caches go to
  `<user cache>/com.apple.metal/<bundle>/m2v` and persist with `data-persist=2`.
  A process that may write in none of the plugin's five candidates (Chrome's GPU helper: its `gpu.sb` allows only Apple's Metal cache
  names) opens its device without the disk cache since plugin 0012 (`tooling/metal/turnip-a830/plugin/0012-*.patch`, the runtime's
  `METAL2VULKAN_SHADER_CACHE_OPTIONAL`) and says `NativeAdrenoMetal: <prog>: no writable cache directory: opening without the m2v disk
  cache`; its translations are then kept in memory only. Host check: `tooling/metal/turnip-a830/test-cache-fallback-host.sh`.

### 7. CPU fallback (lavapipe): not built

The first version of this task asked for Mesa's CPU Vulkan driver behind the same plugin. It is not a near-free by-product of this
build, and it was set aside when the owner made the GPU route the priority:
- **LLVM.** llvmpipe needs it, and Homebrew's LLVM is arm64 only, while every image in an arm64e process must be arm64e. That means
  a from-source LLVM 22.1.8 (the newest major Mesa `cecc0e9` guards for) built `-arch arm64e`, AArch64 target only. The build
  time was estimated at 30–60 min on the development host.
- **Pointer authentication at the JIT boundary.** arm64e C code signs and authenticates function pointers, while llvmpipe's JIT code
  calls raw ones. Three places need patches in gallivm: symbols resolved for the JIT (`dlsym` answers signed pointers), constant
  function pointers (`lp_build_const_func_pointer`), and JIT functions handed to C callers (`gallivm_jit_function`), with JIT-to-JIT
  tables kept raw.
- **The loader name.** The runtime opens the ICD by path and looks up `vkGetInstanceProcAddr` (`ash::Entry::load_from`). Lavapipe
  exports only `vk_icdGetInstanceProcAddr`, so it needs the same `__APPLE__` export Turnip carries in `tu_device.cc`.
- **JIT memory.** WindowServer is signed with library validation, not the hardened runtime, so mprotect-to-RX JIT pages are allowed
  on macOS. Sandboxed clients (SecurityAgent) were not checked.
- **Speed.** About 1-2 Gpixel/s of bilinear composition on 8 cores gives 30-80 ms per 3200x2136 login frame with blur, before the
  38 ms present.

To switch the plugin's ICD for a CPU fallback:
- put the driver at `Contents/MacOS/libvulkan_freedreno.dylib`: the plugin's `turnipPath()` takes that fixed name, and the bundle's
  CDHashes go into the trust cache as now;
- the kernel side needs an accelerator named `AGXAccelerator` that publishes `MetalPluginName NativeAdrenoMetal` without a GPU (a
  NativeSoftGpu variant);
- the device then reports the accelerator's port, so SkyLight takes its Metal compositor.

### 8. Open items

1. `max-download-size` of piano's ABL against the 245 MB image (§2).
2. The real Metal client count under macOS against the 32 slots (plan risk R4): the login screen had 7 Metal processes and 6 live
   connections; after the login the kernel's `PianoA830: gpu clients N (peak P, …)` lines give it (desktop section).
3. Surface sync: not needed for the desktop, decided 2026-11-11 (desktop section). The frontend's surface tickets (op `0x7200+11`)
   need an `IOAcceleratorES` service and open type 0x4149, which macOS never had: the VM's desktop ran without them too. Their known
   user is WebKit's canvases (putImageData read back half-drawn). If canvas artifacts appear, the kernel side should serve them on its
   own connection type and the frontend should look for `AGXAccelerator`.
4. `TU_DEBUG=sysmem` first. Drop it (`PIANO_A830_TU_DEBUG=`) once frames are right, and compare frame times.

### 9. Licences

- Mesa: MIT.
- Adreno830, ArmSmmu4K, AdrenoPM4 and AdrenoMetal: MIT.
- The plugin (`NativeAdrenoMetalPlugin.mm`): GPL-2.0-or-later (the macOS-DroidVM-derived Metal plugin).
- The bridge: metal2vulkan, GPL-2.0-or-later OR LGPL-3.0-or-later. It is linked statically into the plugin. If the bundle is ever
  published, honour the LGPL's terms for static linking.
- Binaries are never committed. Provenance of every input: `tooling/metal/UPSTREAM`.

### Measured 2026-11-11 07:45: the login screen on the A830

PianoA830 (piano-gpu=2, piano-gpu-delay=20) brought the GPU up S1..S10 (an earlier full run: SMMU, FWMEM, GMU-HFI, CP, ZAP, fence
self-test, METAL publish, DCVS, "GPU RUN 160M", 44-53 C). With Turnip on ABI v2 staged (this file's build) and the ADT's
vmm-present 0 (8-bit framebuffers) plus panic_on_crash_disabled=1, WindowServer composited the macOS login screen (date and clock,
the user's avatar, the password field) on the GPU and NativeGopDisplay showed it on the panel (camera, ~3.5 min after fastboot
boot). Open: the console mailbox at 0x9cb00000 was overwritten in that run (no log); the display's present path has no GPU fence
yet; no input to log in (touch not done; the buttons only). Later the same day: the mailbox was decayed, not overwritten, and decodes
(gpu.md §8); NativeGopDisplay waits for the GPU's fence (gpu.md §8); a USB HID keyboard from the Mac and the keyboard cover give input.
The run's log, read for the desktop: next section.

### Desktop readiness, 2026-11-11

Offline work (no boot) so that the first desktop session after a login on the A830 works and can be read from the console. The
input of tonight's run is a login: a password typed from the Mac (`piano-usb-hid=1`) or the keyboard cover.

#### What the login run showed (07:44:43, 300 s)

The run's console mailbox decodes with the fixed reader (`tooling/native/xnu-log.py decode logs/native-runs/20261111-074440-loop/dump.bin`,
5653 lines, gpu.md §8). Bits are still wrong after the vote (threshold 3 of 11), so a word is sometimes garbled and the counts below
come from fuzzy matching (± a few lines). No USB console was recorded for it. The plugin's lines are there because the image had
`exec-log=1 stderr-log=1`.

| Line (on the console) | Count | Where / reading |
|---|---|---|
| `NativeAdrenoMetal: <proc>: device Adreno (TM) 830 (raytracing disabled)` | 6 + 1 | WindowServer, Installer Progress, loginwindow, SecurityAgent, iconservicesagent, VTDecoderXPCService, and MenuBarAgent (its line garbled). The meter says `conn 6/6`: 6 connections live at most, no slot refused (`nos 0`) |
| `native-metal: no device answer: the device has no answer for <selector>` | ~24 | 3-6 per client (maxVertexAmplificationCount, supportsComputeCompressedTextureWrite, supportsConditionalLoadStore, gpuCoreCount, maxComputeThreadgroupMemory, isLargeMRTSupported). Harmless (`harmlessProblem`); the frontend patch keeps them off the console now |
| `native-metal: heap N bytes type 0 options 0x220 -> N` | 11 | WindowServer and SecurityAgent; an information line per heap. Rate-limited now |
| `native-metal: surface texture refused: 4096x2160 YCbCr format 501/503 converts on the CPU` | 4 (the frontend's own cap) | WindowServer, from about the time the login screen appears: the wallpaper video's frames. Only formats 500/505 (4:2:0) have the planes-only path (`METAL2VULKAN_YCBCR_PLANES_ONLY`); these the frontend refuses (its own cap, not a hardware limit), and the wallpaper layer is then not drawn at all: corrected 2026-11-12, [The login window's rendering](#the-login-windows-rendering-2026-11-12) |
| `native-metal: binary archive refused: BinaryArchive(InvalidFile …RenderBox…)` | 1 | SecurityAgent: pipelines compile from source. Harmless, as in the VM |
| `NativeAdrenoMetal: SecurityAgent: stubbed NBTexture allocatedSize` | 1 | the stub survey; answers 0 |
| `setBackgroundGPUPriority:2` / `setGPUPriority:1` | 2 | iconservicesagent; kept, nothing schedules by them |
| `PianoA830: <proc> opens the accelerator, type 0x5: 0xe00002c7`, `type 0x4147: 0` | 1, 11 | IOGPU's type-5 open is refused without taking a slot; two 0x4147 opens per Metal process (enumeration, device) |
| `PianoA830: row3 IRQ 0 wait 3838 to 1850 late 1330 …` (at the end) | — | `to`: WaitFence calls that ended with kIOReturnTimeout, zero-timeout status polls included; `late`: completions seen after a poll slice (polled fences, annibale). Not errors |
| `PianoA830: row0 GPU RUN 160M/342M … f0 h0 … 42-57C` | ~2 a second | no fault and no hang for the whole run; DCVS residency 53 % at 160 MHz, 47 % at 342 MHz |
| `PianoA830: row2 MEM pool 512 used 488 imp 772 … vm 622 sc9 WindowServer:410+86` | — | the 512 MiB BO pool was 95 % used at the login screen. BOs past it come from contiguous or scattered pages (`sc9`: 9 MiB outside the pool), by design. WindowServer: 360-410 MiB own, 86 MiB imported |
| `PianoA830: t gpu meter rs 622 2.5/11.5ms … conn 6/6 nos 0 ovf 0 … pf 0/0/0/0` | 4 (a minute each) | steady state: about 10 render-server jobs a second, 2.5 ms mean and 11.5 ms longest GPU time; no slot refusal, no window overflow, no page fault |
| `NativeGopDisplay: N swaps submitted, …; copies mean 19.7 ms (read 17.4) …, N waits released`, `at most 9-10 frames in a second` | every ~10 s | WindowServer composited about 10 frames a second; every copy waited for its GPU fence and none ran into the 50 ms limit |
| `crash message`, `Assertion failed`, `exit: pid N WindowServer`, `device lost`, `GPU faulted or hung`, `Bo… failed`, `submit failed`, `noslot`, `LOST` | 0 | none. Turnip could not have printed its own failures anyway: a release build's `vk_log` is silent (fixed by Turnip 0003) |
| `AMFI: Denying core dump for pid N (watchdogd)` | ~8 | watchdogd's crash loop (no watchdog driver natively), not the GPU |
| `airportd: AssertMacros: !eachConnection.isLocal`, `VTDecoderXPCService: unrecognised property key` | a few | Wi-Fi and VideoToolbox, not the GPU path |

Timeline. Kernel time T counts from XNU's start, 20 s after the `fastboot boot` command (the loop's "XNU started"). Sources: the
bring-up trace's microsecond stamps, the meter line once a minute after S10, the display's line every ~10 s while swaps arrive, the
1970 calendar of launchd's own lines; ±10 s after T 60 s.

| T | What |
|---|---|
| -20 s | `fastboot boot` (241960 KB, 5.6 s download), ABL, our UEFI, DarwinBoot |
| 0 | XNU starts |
| ~7 s | PianoA830 starts and waits 20 s (`piano-gpu-delay=20`) |
| 27.3-28.4 s | S0..S10 in 1.07 s (S3's 512 MiB pool reservation 1.02 s); AGXAccelerator published |
| ~48 s | launchd (`1970-01-01 07:30:48`) |
| ~65 s | WindowServer (pid 102): MetalPluginName, two 0x4147 opens, `device Adreno (TM) 830`, then GPU jobs (2 in the first meter minute) |
| ~90-100 s | first swaps; frames black (WindowServer up, no login window yet) |
| ~100-145 s | the seed's boot job (settime, bind mounts), Installer Progress, then loginwindow, SecurityAgent, iconservicesagent and VTDecoderXPCService get devices |
| ~150-160 s | the first non-black frame: the login screen (`100.0% non-black, mean #9f9f9f`), ~10 frames a second from then on |
| 300 s | `piano-reset-after` |

What the ~3 min go to, and what to cut: the GPU path is not on the critical path. The accelerator is published 37 s before WindowServer
starts, so `piano-gpu-delay=20` costs nothing here (0 would save nothing either; gpu.md §8 wants one try of it before it becomes the
default). The GPU does 2.5 ms a frame, so `TU_DEBUG=sysmem` is no limit and stays for tonight (GMEM is untested natively). The time goes
to macOS's own boot until WindowServer (~65 s), then ~85 s until loginwindow has its window (boot tasks, the seed's boot job, first-use
shader translation in every process with a cold m2v cache), then the camera. At the login screen the frame rate (~10 a second) is
WindowServer's CPU: the 4096x2160 wallpaper video, decoded in software by VTDecoderXPCService, whose frames (formats 501/503 above) the
frontend refuses, so none of them reaches the screen (2026-11-12: the flat grey login wallpaper). Nothing is cut tonight.

#### After the login: what changes

Metal clients. At the login screen 7 processes had a device. After it, expect the Dock (a large slot), Finder, SystemUIServer, Control
Centre, Notification Centre and its widget renderer (chronod), WindowManager, Spotlight, WallpaperAgent (large), TextInput and
accessibility agents, screencaptureui on a screenshot, Safari's `com.apple.WebKit.GPU` when Safari opens, and background daemons that
use Metal for Core ML and video (media and photo analysis, more VTDecoderXPCService instances): 15-25 live connections. The kernel has
32 slots in the 16 GiB table (`va=16`): slot 0 WindowServer's 1.5 GiB window (446 MiB used at the login screen), slots 1-3 large
(512 MiB: Dock, WallpaperAgent, iconservicesagent), 28 small (448 MiB) for everyone else; a process on neither list gets a small slot
only while more than 4 are free. Each connection holds up to 4096 objects (16384 for WindowServer, 8192 for a large client). Memory
beyond the 512 MiB pool comes from contiguous or scattered pages; one BO is at most 256 MiB (Query's `max_bo_bytes`, which Turnip does
not take as its allocation limit: an 8192x8192 RGBA8 texture is refused with BadArgument, found by the host check). Since 2026-11-12:
the connection's window, see [Allocation limits and the video wallpaper](#allocation-limits-and-the-video-wallpaper-2026-11-12).

Metal features the login screen did not use, and where each stands:

| Feature | Natively |
|---|---|
| Blur, backdrop layers (Dock, menu bar, Control Centre) | the login screen already blurs its wallpaper. The desktop's window effects go through MPS: the plugin's fixes from the VM (userDictionary, gpuCoreCount, protocol conformances) are in this plugin |
| IOSurface sharing across processes (window backing stores) | 976 imports at the login screen, read-only imports coherent (`coh 1`); the host check churns 24 panel-sized surfaces with no import left behind, also in a 124 MiB window |
| Argument buffers, heaps | the VM's frontend and bridge, unchanged; SecurityAgent made heaps at the login screen; heaps checked offline |
| MTLSharedEvent | checked offline (signalled by a command buffer, read back) |
| MSAA | 4x with resolve checked offline |
| Compute | MPS's serial encoders as in the VM; a concurrent compute encoder (Core ML, MPSGraph) failed its whole command buffer, now it runs serially (frontend patch) |
| Large textures | 3200x2136 and 4096x2160 at the login screen; 8192x4096 checked offline; above 256 MiB per BO refused (since 2026-11-12: up to the connection's window, 16384x16384 checked offline) |

Surface sync (§8.3): not needed for the desktop. The frontend's tickets need `IOAcceleratorES` and open type 0x4149, which macOS never
had, so the VM's desktop (Dock, Finder, Safari, Settings) ran without them. Their known user is WebKit's canvases (putImageData read
back half-drawn); a CPU reader in the same process already waits for the GPU (`waitForResource`). Not implemented.

The VM's unexplained hang. At 3200x2136 the VM hung about a minute after every login (3 of 3 runs), and its login transition had passes
that ran several seconds at 1.1 GHz, past Linux's 2 s hang check. Here the A830 runs at 160-342 MHz and both watchdogs call 2 s
without progress a hang. A long full-panel pass can therefore be taken for a hang during the transition: the recovery fails that job,
WindowServer loses its device and the session falls back to the login window. Hence `piano-gpu-hang-ms=10000` tonight (the VM's
setting that let the login through). A genuine hang then freezes the panel 10 s before the recovery; two recoveries a minute are
allowed, the third gives the GPU up for the boot.

#### What changed

- Kernel (PianoA830, `ADRENO830_MACOS` only): the session's GPU events as `PianoA830: gpu …` lines whatever `piano-gpu-trace` says,
  the first time and then every 10th, 100th, …: `call failed: <proc>[pid] slot N <method> -> 0x… (<IOReturn>)` for every failed call
  but the answers Turnip expects; `open refused: <proc>[pid] -> 0x…: <why>`; `recovery: culprit slot N <proc>; jobs in flight fail: …`,
  `hang snapshot 1/3..3/3` (cause, fences, RBBM, RPTR/WPTR, BR IB1/IB2, the pipes' fault and protect status, the GPU bank's FSR/FAR),
  `recovery done`, `DEVICE LOST`; `page fault at 0x…: <proc>'s window (slot N)`; `clients N (peak P, refused …): 0:WindowServer 446M
  1:Dock 60M …` when the set changes, at most every 10 s. The status rows: at most every 10 s once the GPU runs, at once when row 0's
  state, fault or hang count changes (they were two lines a second). The first 160 opens and 96 MetalPluginName reads are logged.
  `piano-gpu-hang-ms` (gpu.md §6).
- Turnip `0003-turnip-darwin-failures-on-stderr.patch` (§1): device lost and failed kernel calls on stderr.
- Frontend patch (§1): `NBLOG` rate-limited per call site on stderr, `no device answer` off the console, concurrent compute serial.
- Abort reporter (`tooling/metal/turnip-a830/abort_reporter.mm`, ours: NativeSoftMetal's): in WindowServer, Dock, Finder,
  SystemUIServer, ControlCenter, NotificationCenter, WindowManager, Spotlight, loginwindow, SecurityAgent and the other desktop system
  processes, an abort, an uncaught exception, a C++ terminate or a fatal signal prints `NativeAdrenoMetal: <proc>: SIGABRT`, the
  `crash message (<image>)` lines (SkyLight's and assert()'s text), `uncaught <name>`/`reason: …` and the stack as `#N <image>+0x…`,
  then the process ends as it would have (its own handlers chained). `piano-metal-report=0` leaves it out, `=2` puts it in every
  process that loads the plugin. Without it a WindowServer that dies after the login left only `exit: pid N WindowServer status 0x6`.
- `PIANO_A830_LOG=PREDICATE` (build-native-image.sh): the seed's boot job also prints those processes' os_log errors and faults
  (`stage-soft-metal.py --log-errors`), for SkyLight's and Core Animation's reasons that never reach stderr. Off by default.
- Host checks (§3): the desktop extras and the reporter; `run-a830-host-tests.py` adds `macos_events`.

Built (offline, 2026-11-11 evening): Turnip CDHash `031df58ae7cacc6ccb317155eb293afe55b8f632`, plugin `9c42e84423bb5be3ad7f76b4451b6c2f6226a325`
(both twice from scratch, the same); bundle files sha256 `cead9f7c…5222` (Turnip), `d4ffaf27…d4d6` (plugin), `9595a4d2…f86b`
(Info.plist). Staged with `tu-debug` sysmem into the morning's input seed: `scratch-data.img` 124657792 bytes packed, identity
`262446fdd2ce3d8e` (the login run's was `aced5bf9794b42f3`), trust cache sha256 `5768d31c…e291`. A new seed identity: `data-persist=2`'s
store starts over at the first boot of the new image (the Data changes of earlier native boots are dropped; the account is in the seed).
Checks: `check-turnip-a830-host.py` all PASS (17 runs), `run-a830-host-tests.py` upstream 43 and macOS 42 pass with the known
exceptions as before, `macos_lists` and `macos_events` PASS, `check-a830-abi-host.py` PASS, the kext links (20 weak symbols coalesced,
0 unresolved imports). Since then Turnip 0004/0005 (§1): CDHash `205e665f594c6b33c13369cdee1fc4863ce00f68`, the plugin unchanged
(`9c42e844…`); the next `build-native-image.sh` restages the seed (a new identity again).

#### Tonight's run

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 \
PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 exec-log=1 stderr-log=1 piano-gpu-hang-ms=10000" \
  tooling/k27/build-native-image.sh
tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img     # with the USB console recording (piano-usb=2)
```

New against the given command: `exec-log=1 stderr-log=1` (without `stderr-log=1` no line of the plugin, the frontend, Turnip or the
reporter reaches the console; the login run had both) and `piano-gpu-hang-ms=10000`. The command line is 846 characters (DarwinBoot
takes 1023). Optional: `PIANO_A830_LOG='process == "WindowServer" OR process == "Dock" OR process == "Finder" OR process == "loginwindow"'`
in front of it, for the os_log errors of those processes (a new seed again). The installed ESP (`tooling/persist/build-esp.py --profile
daily`) has none of this until it is rebuilt from this tree with `--arg exec-log=1 --arg stderr-log=1 --arg piano-gpu-hang-ms=10000`.
stderr-log costs console lines: about 760 in the login run's 5 minutes (2.5 a second, most of them not the GPU's).

What the run must show, in order:
1. `PianoA830: bring-up done: the GPU runs`, then `fd2: pid N WindowServer: NativeAdrenoMetal: WindowServer: abort reporter installed …`
   and `… device Adreno (TM) 830 (raytracing disabled)`, then `PianoA830: gpu clients 1 (…): 0:WindowServer …M`.
2. The login screen as in the morning: `NativeGopDisplay: thumb frame N: 3200x2136 'BGRA', 100.0% non-black …`, `gpu clients 6 …`.
3. After the password: `loginwindow` stays, new `… device Adreno (TM) 830` lines for Dock, Finder, SystemUIServer, ControlCenter,
   NotificationCenter and the rest, and `gpu clients N (peak P, refused for want of a slot 0): …` lines with 15-25 of them.
4. A desktop thumbnail: a bright menu-bar band in row 00, the Dock's band in the bottom rows, the wallpaper in between; swaps keep
   coming (`N swaps submitted`), `waits released` close to the copies.
5. None of: `gpu call failed`, `gpu open refused`, `gpu recovery`, `gpu hang snapshot`, `gpu DEVICE LOST`, `gpu page fault`,
   `MESA: error: device lost`, `TU: error: NativeAdreno: kernel`, `NativeAdrenoMetal: <proc>: SIGABRT` / `crash message` / `uncaught`,
   `exit: pid N WindowServer`, a growing `f`/`h` count in `row0`.
6. `row0 … NNC`: the temperature with a desktop at 342 MHz (the login run reached 57 C; the DCVS holds 160 MHz from 70 C).

Reading a failure: `exit: pid N <proc> status 0x6` (SIGABRT) or `0xb` (SIGSEGV) comes right after the reporter's lines of that
process, which name the framework; a `gpu call failed` names the process, the ABI method and the IOReturn, and Turnip's `TU: error:
NativeAdreno: kernel <method> failed` / `MESA: error: device lost (…): <reason>` and the frontend's `<proc>: native-metal: <what>
refused: <why>` come from the same process just before or after; a `gpu recovery` line with its three `hang snapshot` lines places a
hang (culprit, where BR's IB1/IB2 stood); `gpu open refused … no free slot, N connections live` is the slot table. A WindowServer
restart puts the session back at the login window; after a third recovery within a minute (`DEVICE LOST`) the GPU is gone until the
next boot.

Open risks:
1. The VM's post-login hang at 3200x2136 (root cause never found) may come back natively; the snapshot lines are what to read then.
2. The wallpaper video costs CPU (software HEVC decode plus Core Animation's CPU conversion of formats 501/503) and held the login
   screen to ~10 frames a second; the same holds for the desktop if its wallpaper is a video: a still wallpaper (System Settings,
   Wallpaper) is the lever.
3. Memory: the BO pool was 95 % used at the login screen; the pool is 1536 MiB now (an eighth of the RAM, gpu.md §8 "The BO
   pool"), and what still does not fit lives on the fallback pages, which no native run has used in volume yet.
4. Thermal: no cooling or charging control (PianoPower read-only); watch `row0`'s temperature, keep the session within the 20 min
   reset.
5. No surface sync: WebKit canvases may show stale or half-drawn pixels.
6. stderr-log=1 puts every process's stderr on the console; a chatty daemon after the login can add lines (the GPU path's own are
   rate-limited).
7. A new seed identity: the store of earlier boots is dropped, and every shader cache is cold on the first boot (first-use stalls per
   client).

#### A/B: sysmem against GMEM rendering

The seed stages `tu-debug` = `sysmem` (`PIANO_A830_TU_DEBUG`'s default: no GMEM for the first bring-up). Turnip 0005 lets the boot
line override it, so both images share one seed (one seed identity: a `data-persist=2` store survives the switch):

```sh
A="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 exec-log=1 stderr-log=1 piano-gpu-hang-ms=10000"
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 PIANO_EXTRA_ARGS="$A" tooling/k27/build-native-image.sh &&
  rm -rf out/ram-sysmem && cp -R out/ram out/ram-sysmem
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 PIANO_EXTRA_ARGS="$A piano-tu-debug=none" tooling/k27/build-native-image.sh &&
  rm -rf out/ram-gmem && cp -R out/ram out/ram-gmem
tooling/native/native-loop.sh out/ram-sysmem/boot-piano-macos-ram-A-bundled.img   # then out/ram-gmem/...
```

`piano-tu-debug=gmem` instead of `none` forces GMEM on every pass (a stress run once `none` is clean). First check that the mode took:
WindowServer's `TU: info: TU_DEBUG=... from boot argument piano-tu-debug` (or `... (none: Turnip picks GMEM or sysmem per render
pass)`); a sandboxed client that cannot read `kern.piano_bootargs` falls back to the seed's file, i.e. sysmem, so only WindowServer's line
is proof. What GMEM trouble looks like here: GMEM is the GPU address window at 64 MiB (`A830_GMEM_BASE`, 0x4000000..0x4c00000 for
12 MiB; Query's `gmem_base`/`gmem_bytes`, which Turnip takes as they are), so a `gpu page fault at 0x04xxxxxx` names a GMEM address
gone to the SMMU (a wrong base or size); a `gpu recovery` whose `hang snapshot 3/3` has a non-zero BR `prot` word (a protected
register or range the pass touched; RB_GC_GMEM_PROTECT is 0x0C000000 after the secure exit) or BV's status words busy while BR waits
(the binning pipe stuck) is a GMEM pass the hardware refused; `MESA: error: device lost` follows either. Without any of those: tile-shaped garbage or stale tiles in the thumbnails
(`NativeGopDisplay: thumb frame N`: rectangles of a bin's size, typically 96 or 128 pixels, in otherwise sane rows) is a resolve or
load/store-op bug; and the DCVS row's busy share should drop with GMEM on a desktop of overlapping layers, since sysmem renders
every blend through DDR. Same order of checks as tonight's list; a GMEM failure is a reason to stay on sysmem,
not to stop the session.

#### The VM's post-login hang, natively

In the VM (virgl to the host's msm, 3200x2136, 2026-11-10/11), about one to two minutes after the login the GPU hung for real (the
host's hangcheck fired with no ring progress, also at 10 s), WindowServer lost its device and the session went back to the login
window; three of three runs at 3200x2136, none at 1600x1068. `TU_DEBUG=sysmem,nocb` did not change it; with the host's GPU
diagnostics or metal2vulkan's pipeline log on it did not happen in the runs tried (timing-sensitive), and the root cause was never
found. The login transition itself had multi-second single passes at 1.1 GHz, which a 2 s hangcheck called hangs: hence
`piano-gpu-hang-ms=10000` here, where the DCVS runs at most 342 MHz. Natively the same hang shows as, in this order: the status
row's `h` count rising, `PianoA830: gpu recovery: culprit slot N <proc>; jobs in flight fail: ...`, `gpu hang snapshot 1/3..3/3`
(cause, the fences, RBBM status, RPTR/WPTR, BR's IB1/IB2, the pipes' status and protect words, the GPU bank's FSR/FAR),
`gpu recovery done`, then in the culprit's process `MESA: error: device lost (tu_knl_darwin.cc:N): ...`; a third recovery within a
minute is `gpu DEVICE LOST` (the GPU stays off until the next boot). A WindowServer that loses its device restarts (`exit: pid N
WindowServer ...`, then the login window). What to keep from such a run: the three snapshot lines (where BR stood: the same IB1 in
every hang points at one pass), the culprit's process, the `clients` line before it, and whether it came with `piano-tu-debug=none`
or with sysmem. Not a hang: a long pass that ends before 10 s (no recovery line); a page fault (its own line, the process's window).

#### The next desktop run (2026-11-12)

What changed since attend4: the shared VM's 524288 table ranges, a 2048 MiB BO pool, macOS's window table (WindowServer 3.5 GiB),
Turnip 0006, and the address-space lines (gpu.md §8, "The first desktop's address space"). One image, attend4's boot line plus
`stderr-log=1` (Turnip's 0006 note and its errors reach the console only with it) and `piano-gpu-hang-ms=10000`:

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 \
PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 piano-keyboard=2 piano-keyboard-gestures=1 piano-backlight=2 piano-backlight-keys=1 exec-log=1 stderr-log=1 piano-gpu-hang-ms=10000" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-attend5 && cp -R out/ram out/ram-attend5
tooling/native/native-loop.sh out/ram-attend5/boot-piano-macos-ram-A-bundled.img
```

The new Turnip makes a new seed identity: a `data-persist=2` store of another seed is left alone (Data volatile for this run, as the
store guard does). What to look for: `board: BO pool 2048 MiB` (or `1024` if S3 had to halve it), no `gpu call failed: ... BoMap`;
if one comes, the `gpu BoMap refused ...` line after it names the limit or the argument; the `gpu va/map` lines' ranges and each
window's `pk` against its size, at the login screen and as apps open; in the processes that had slot 5, a `TU: error: NativeAdreno:
this device's GPU window ...` note at most, and a device. The display (native-gop-display.md §5a, since 2026-11-12): the pointer drawn
(`layer 1: 128x128 'BGRA' at ...: the cursor, blended ...`, `cursor: surface 128x128, glyph ..., hot spot ...`, and in the 10 s block
`cursor: N updates of its old and new rectangles ...`), no flicker or white bands while typing at the login, and the clicks landing
under the pointer's tip; `0 gave up after 1000 ms` in the fence line, and if a `jobs left undrawn` line comes, its count (each was a
frame the GPU had not finished: the previous one stayed). Fallbacks, added to `PIANO_EXTRA_ARGS`: `native-gop-display-cursor=2`
(the pointer drawn in part or with a frame around it), `native-gop-display-defer=1` (the desktop slow, about 10 frames a second).

### The login window's rendering, 2026-11-12

Three photos of the login window, from runs `logs/usb-console/20261112-073745-port0.txt` (`ram-pol-gpuslot`), `20261112-074855-port0.txt`
(`ram-pm-cancel0`) and `20261112-091642-port0.txt` (`au2`, built from main about 09:10). All three images had `data-persist=0`, so
every boot was a first boot with cold shader caches. The first two had the same seed (`f6176467…`: Turnip 0001-0006,
`TU_DEBUG=sysmem`). None had `stderr-log=1`, so no plugin line is in their logs. The display copies WindowServer's frame correctly,
so the defects are in what the GPU drew. What was seen:

| # | Defect | 073745 (no sleep) | 074855 (three test sleeps, the photo after them) | 091642 (no sleep) |
|---|---|---|---|---|
| 1 | Curves drawn as straight lines between their end points | avatar, "?" and the unfocused password capsule round, a lighter strip with a slanted end under the field | the avatar a diamond (the person icon cut by it), the focused password field a white hexagon with sharp left and right points | avatar and "?" round, the capsule with a white strip with a slanted right end |
| 2 | A thin bright line at 45° across the screen, about (421,2136) to (2545,0), hidden under the UI | yes | no | no |
| 3 | The translucent panels (date, clock, the user column, the message) as flat, lighter, opaque boxes | yes | no | yes |
| 4 | The wallpaper flat neutral grey (every thumbnail R=G=B, e.g. `mean #909090`) | yes | yes (`#a5a5a5`) | yes |

Two kinds of boot, then. In a boot that shows the login window as first drawn (073745, 091642), the materials are flat boxes and the
avatar is round. After the three sleeps and wakes of 074855, which drew the window again, the boxes were gone, so the materials
rendered live, and the glass shapes came out as polygons. The field's white fill has the pointed end in all three: in the boxed
boots its middle is hidden by the column's and the message's boxes, which leaves the slanted strip. So 3 looks like a state
the materials take when the window is first drawn and keep until a wake rebuilds them. 1 is in the glass shapes whenever they render.
A fourth sample, the Mac's webcam on run `20261112-093853` (`desk-diag`, 09:43, no sleep): boxes, a round avatar, and the clock keeps
changing inside its box every minute, so whatever the box is, it is drawn again with the clock, not merely left over. The run
`20261112-092748` (09:34, the lock state without the password prompt) showed no boxes. The same binaries gave both kinds, so this is
a race or a coherence problem, not a shader translation error. The VM drew the same
glass login with this plugin and Mesa round, at 1280x800 (the VM-era screenshot `vma2-login.png`, 2026-11-10).

#### How the login window's renderers use the device (host trace)

`tooling/metal/turnip-a830/render_trace_host.mm` (new) drives RenderBox and Core Animation on the build Mac through the staged
plugin over Adreno830's hostsim (no shader runs there), and through the Mac's own GPU for comparison. It prints every pass, pipeline,
binding, draw and barrier they ask for. The Objective-C runtime is used to reach the frameworks; only their behaviour is observed.

```sh
xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -std=c++17 -O1 -x objective-c++ tooling/metal/turnip-a830/render_trace_host.mm \
  -o /tmp/rth -framework Foundation -framework Metal -framework IOSurface -framework CoreGraphics -framework ImageIO -framework QuartzCore \
  -framework CoreVideo
O=out/turnip-a830; B=$O/NativeAdrenoMetal.bundle/Contents/MacOS; mkdir -p /tmp/rth-cache
DYLD_INSERT_LIBRARIES=$O/hostsim/libhostiokit.dylib HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 TU_DARWIN_SERVICE=AGXAccelerator \
  TU_DEBUG=sysmem CA_MODE=1 CA_GLASS=1 CA_BACKDROP=1 /tmp/rth plugin 3200 2136 $B/NativeAdrenoMetal $B/libvulkan_freedreno.dylib /tmp/rth-cache
```

(`$O/hostsim` is made by `check-turnip-a830-host.py`.) What it showed:

- **The device answers `MTLGPUFamilyApple1` to `Apple3`** to every caller but RenderBox (frontend `familyForCaller`), not `Apple4` and
  later, nor `Mac2`. Those families have programmable blending, so Core Animation reads the framebuffer in its shaders.
  Per-caller answers on top of that (the device's own answer stays what the system's code sees): `Mac2` to the browsers' GPU images
  (0011), `Apple7`/`Apple5`/`Apple4` to Apple's OpenGL-on-Metal renderer (0015), and since 0016 `Mac2` to an app's own image (code
  outside /System, /usr, /bin, /sbin, /Library/Apple and this plugin): on macOS every Metal device is in Mac2, and Mac apps take a
  device outside it as no GPU (Blender 5.3 then ran its no-GPU backend and crashed at launch). A/B: `NMB_APP_MAC2=0` in the app's
  environment or the file `/private/var/ngpu/debug/no-app-mac2`; log line `metal: family Mac2 answered for an app image (NAME)`.
  0016 also answers `supportsShaderBarycentricCoordinates` from the runtime's family rows (YES here) instead of the base class's
  unfilled NO. Host check: `tooling/metal/turnip-a830/test-family-host.sh`.
- **Extended-range 10-bit formats** (`supportsExtendedXR10Formats`; `BGRA10_XR`, `BGR10_XR` and their sRGB forms) are withheld
  from the render server only (WindowServer: it would pick a wide-gamut framebuffer the display chain cannot present) since
  frontend 0017; a client gets the runtime's answer (YES: the runtime makes the four formats, also over `w30r` / `w40a` surfaces).
  Until then every process but the `*Poster*` extensions was told NO, and `CAMetalLayer`, which asks the layer's device before it
  takes such a format, raised `CAMetalLayerInvalid: unsupported extended range format` in Weather's astronomy view (the app aborted
  at its first launch, 2026-12-01). A/B: `NMB_CLIENT_XR10=0` or the file `/private/var/ngpu/debug/no-client-xr10`. Host check:
  `tooling/metal/turnip-a830/test-xr10-host.sh`. Not yet seen on the tablet: how WindowServer composites a client's XR10 layer.
- **Core Animation's glass and backdrop** (a `CASDFLayer` with `CASDFElementLayer` circle and capsule elements, `CASDFGlassDisplacementEffect`,
  and a `CABackdropLayer` with a blur). The last pass into the target surface draws the elements' SDF pieces (`…S1…_Iscd`, `…_Irsd`)
  into a memoryless RGBA16F colour attachment 1, then the glass draw (`…Tdgd…_IsrcM1`) reads attachments 0 and 1 back in the same
  pass. The bridge translates that read to SPIR-V `SubpassData` input attachments (`InputAttachmentIndex 0` and `1`). The backdrop is
  copied out and blurred in passes of its own.
- **RenderBox** (SwiftUI) draws circles, capsules and rounded rects analytically: `primitive__vertex` with per-shape fragment
  variants, a 10-index strip per shape, an opaque pass with depth writes and then a translucent pass. Its pass has a memoryless
  `Depth32Float_Stencil8` and two memoryless colour attachments. It makes no barrier and no framebuffer read for plain shapes. It does
  read its attachments for a clip, a blend mode (`plusLighter`) and a shadow: 6 of 38 draws.
- **Every pass of the plugin** declares its colour attachments as input attachments of the subpass, and every pipeline carries the
  colour feedback-loop and rasterization-order flags. A pipeline with the feedback-loop flag disables GMEM in Turnip (`rp.disable_gmem`
  wins over `TU_DEBUG=gmem`). So these passes render in **sysmem whatever `TU_DEBUG` says**, the VM's included, and an A/B against
  GMEM cannot be made with `piano-tu-debug`.
- In sysmem, a draw that reads an attachment fetches the image through UCHE, while the earlier draws' pixels may still be in the CCU.
  Upstream Turnip relies on `SINGLE_PRIM_MODE = FLUSH_PER_OVERLAP_AND_OVERWRITE` (the a6xx blob's setting) to keep the two in step.
  Nothing has checked that on the A830 (gen8).

#### Causes (evidence against inference)

1. **Curves.** Evidence: the glass shapes are an SDF written into a memoryless attachment and read back by the next draw of the same
   pass (trace above), in sysmem. Inference, not yet measured on the tablet: in some boots that read gets stale pixels of the SDF
   pieces. Which pieces win depends on the cache, so the shape degenerates to the polygon through the arcs' end points: a diamond for
   a circle, a hexagon for a capsule. In the boxed boots the avatar's glass is not drawn (the image under it is round), but the
   field's white fill still has its pointed end. A second candidate, tested apart: CPU-written surface pages that the GPU reads stale. The kernel maps GPU-writable imports (every
   IOSurface Turnip imports: permissions 3) non-coherent at coherence level 1 and cleans them only when it maps them. The frontend's
   `sys_dcache_flush` at commit does no maintenance on Apple's arm64 (a barrier), which the frontend's own comment says of iPadOS 27.
2. **The 45° line.** Inference only. Two candidates. (a) The same read-back, within one draw: a full-screen draw that reads the
   framebuffer (the login's tint or vibrancy over the wallpaper) is two triangles. Along their shared edge, a UBWC block or a cache
   line holds pixels of both, and `SINGLE_PRIM_MODE` flushes only for a pixel that overlaps. (b) Guard-band clipping of a quad far
   larger than the panel. At 3200 wide the guard band is ±19.5 viewports, and the two triangles are clipped apart. 0007 cannot help
   within one draw; the `ubwc` image tests (a).
3. **The opaque panels.** Inference: the window as first drawn has the materials in a fallback, which they keep (redrawn with the
   clock every minute) until a wake rebuilds them (the photos above). Two candidates for the fallback. (a) The materials read the framebuffer behind them
   (backdrop, vibrancy) and composite over stale or cleared pixels: 0007 again. (b) A first-use state of a cold boot: every boot of
   these images starts with empty shader caches, and the backdrop's source (the wallpaper video) never has a picture. The images below
   take one test sleep to see the window drawn first and again, in one boot. Reduce transparency is not the cause: the A830 seeds do not stage it (no `com.apple.universalaccess`
   preference anywhere in seed `f6176467`, checked read-only 2026-11-12), and `build-native-image.sh` passes `--reduce-transparency` only
   for NativeSoftGpu.
4. **The grey wallpaper.** Evidence: the login window plays the default aerial wallpaper. The seed chooses no wallpaper
   (`/var/db/Wallpapers`, the wallpaper store and the loginwindow preferences are all absent), and SecurityAgent's LoginUIKit falls
   back to the aerial video. VTDecoderXPCService decodes it in software, and WindowServer wraps each 4096x2160 frame as a format-503
   texture (`YCBCR8_444_2P` in metal2vulkan's table). The frontend refuses every YCbCr surface texture over 1 Mpx except plane 0 of
   500/505 (`textureOnSurface`: `surface texture refused: 4096x2160 YCbCr format 503`). That is a policy against the conversion's memory,
   about 97 MB per surface, not a limit of the A830 (`maxImageDimension2D` 16384, 256 MiB per BO); lifted 2026-11-12, with the 97 MB
   explained ([Allocation limits and the video wallpaper](#allocation-limits-and-the-video-wallpaper-2026-11-12)). The layer then gets no picture,
   and what remains is the login's tint and material over nothing: flat grey, every thumbnail `screen unchanged`. Meanwhile
   VTDecoderXPCService keeps decoding about 9 frames a second. Earlier lines of this file said Core Animation converts these frames on
   the CPU; it does not, and they are corrected above.

#### Fixes in this tree

- **Turnip `0007-turnip-darwin-sysmem-feedback-flush.patch`** (§1). Before each draw whose fragment shader reads an input attachment of
  the subpass, it flushes. Such a shader is one with non-bindless texture slots (ir3's `num_samp`), because input attachments are the
  only descriptors Turnip gives them. The flush, in sysmem only: CCU clean (colour and depth), UCHE invalidate, blit cache clean, wait
  for memory writes, for idle and for ME. In the trace that is 1 draw in 30 of Core Animation's glass frame and 6 in 38 of RenderBox's
  clip, blend and shadow scene, so the cost is a few waits a frame. Each process says once `TU: info: draws that read the attachments
  they render to (first: input attachments of the subpass): in a sysmem pass each waits ...`. `TU_DEBUG=nofbflush` is the control;
  `fbflushall` puts the flush before every draw of those passes. Host checks: all 18 pass (`check-turnip-a830-host.py`). The trace
  shows the line for the glass and backdrop scene and for RenderBox's clip, blend and shadow scene, and none for plain shapes.
- **Frontend `0002-frontend-render-barrier-policy.patch`** (§1). `piano-metal-barriers=all` keeps RenderBox's render-pass barriers in
  panel-sized surface passes (SecurityAgent's full-screen window), and each barrier left out is now on the console. The default is
  unchanged (`small`). The VM's lock-up with them was a GMEM split of the whole surface, and these passes render in sysmem. None
  occurred in the traced scenes, so whether the login window asks for any is the run's question.
- **Wallpaper: a still picture, nothing built.** On the installed system, the owner chooses a still wallpaper once (System Settings,
  Wallpaper). `wallpaperexportd` then writes `/var/db/Wallpapers/<GeneratedUID>/`, and the login window shows it from the next login
  on. That also ends the software HEVC decode at the login window (battery). A RAM image cannot carry it without the account's
  GeneratedUID and the export's `Metadata.plist` format (not read; the seed's `dslocal` is root-only). The system layer (data-store.md
  §9) does not take files outside launchd's folders, `/usr/local` and the GPU bundle. Lifting the frontend's YCbCr cap for format 503
  would cost about 97 MB per surface and a conversion every frame; it is not done. Superseded the same day: the cap is lifted (the
  owner's call: a bug, not a policy) and the seeds carry a still wallpaper by default, see
  [Allocation limits and the video wallpaper](#allocation-limits-and-the-video-wallpaper-2026-11-12); the installed system gets it
  as the system layer's unit `piano-still-wallpaper` (its files under `/usr/local`).

Bundle built 2026-11-12 (this tree, from scratch twice with the same result): `libvulkan_freedreno.dylib` CDHash `6c23e546dcf62259c14d69a081cba0225519fcbf`,
`NativeAdrenoMetal` `21a1ded0176b1970a9934f49731b39e613d83a2f`. A new plugin is a new seed identity, so the installed store's seed keeps
the old one until the system layer (data-store.md §9: `stage.py --live DIR --gpu-bundle out/turnip-a830/NativeAdrenoMetal.bundle
--installed-trust <the base's trust cache>`, then `build-esp.py --layer DIR` and the owner's `apply-update.sh`) installs it.

#### Test images (unattended, 12 minutes each)

```sh
K27_KERNEL=<kernel-k27-0064-native.macho> PIANO_EXTRA_KEXTS=$(tooling/k27/build-native-piano-keyboard.sh | tail -1) \
  PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh     # the KC, as the queue's (the test sleep needs 0062 or later)
tooling/k27/build-gfx-test-images.sh                                    # out/ram-gfx-{fix,ctl,all,coh,bar}/ and out/ram-gfx-dump/
tooling/native/native-loop.sh out/ram-gfx-fix/boot-piano-macos-ram-A-bundled.img     # then ctl, all, coh, bar; ubwc by name
```

Every image has `piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-input=1 piano-power=1
piano-power-ps=1 piano-power-period=10 piano-thermal=1 piano-cpufreq=2 piano-keyboard=2 piano-backlight=2 exec-log=1 stderr-log=1
piano-gpu-hang-ms=10000`, one test sleep (`piano-sleep=1 piano-sleep-state=1 piano-sleep-test=240 piano-sleep-test-count=1
piano-sleep-max=30`: the window drawn first, then again after the wake; `GFX_SLEEP=0` leaves it out) and `piano-reset-after=720`.
Each seed's boot job prints the error and fault messages of
`process == "WindowServer" OR process == "SecurityAgent" OR process == "loginwindow"` (`GFX_LOG` sets another predicate, `GFX_LOG=`
none).

| Image | Seed `tu-debug` | Own arguments | Question |
|---|---|---|---|
| `ram-gfx-fix` | `sysmem` | | 0007 on: are the avatar and the field round, no line, no boxes? |
| `ram-gfx-ctl` | `sysmem,nofbflush` | | the same binaries without 0007 (the photos' behaviour) |
| `ram-gfx-all` | `sysmem,fbflushall` | | if fix is not enough: the flush before every draw of those passes |
| `ram-gfx-coh` | `sysmem` | `piano-gpu-cohtest=1` | the kernel's V9b/V9c; with level 2, GPU-written imports become IO-coherent: stale CPU-written pages |
| `ram-gfx-bar` | `sysmem`, `render-barriers` `all` | `piano-metal-barriers=all` | RenderBox's barriers kept in full-screen surfaces |
| `ram-gfx-ubwc` (by name) | `sysmem,noubwc` | | the 45° line, if a UBWC block is read half-written |
| `ram-gfx-video` (by name, 2026-11-12) | `sysmem`, no still wallpaper | | the aerial video drawn (frontend 0003): [the verification image](#the-verification-image) |

Console lines (`grep -E` on the USB console):
- `TU: info: TU_DEBUG=sysmem(,nofbflush|,fbflushall|,noubwc)? from /private/var/ngpu/debug/tu-debug`: WindowServer's mode.
- `TU: info: draws that read the attachments they render to (first: input attachments of the subpass)`: in WindowServer and SecurityAgent
  (and the agents with glass) in fix, all, coh, bar and ubwc; absent in ctl. Absent in fix as well would mean the login window reads no
  attachment, and the cause is elsewhere: then compare coh.
- `native-metal: render memory barrier left out in a 6835200-pixel surface pass (N so far ...)`: whether a client asks for barriers in
  a full-screen surface (fix, ctl); in bar instead `render-pass memory barriers: all (from boot argument piano-metal-barriers)` and no
  left-out line.
- coh: the S8 row `COH V4 p V9a p V9b <p/f> V9c <p/f>` and the MEM row's `coh 2` (`coh 1` if V9b or V9c failed: then coh equals fix).
- The cost: `PianoA830: t gpu meter rs N a/b ms` (mean and longest GPU time per render-server job), fix against ctl; `row0 ... NNC`.
- None of: `gpu recovery`, `gpu hang snapshot`, `gpu DEVICE LOST`, `MESA: error: device lost`, `TU: error: NativeAdreno: kernel`,
  `exit: pid N WindowServer`.
- `surface texture refused: 4096x2160 YCbCr format 503` and grey thumbnails stay in every image: the wallpaper is not part of this
  matrix. Since the images of [Allocation limits and the video wallpaper](#allocation-limits-and-the-video-wallpaper-2026-11-12) these
  images have the still picture (`DESK_WALLPAPER=still`, the default), and `ram-gfx-video` (by name) the aerial video, drawn.

The decisive reading is a picture of the login window per image, twice: before the test sleep (`piano-sleep: test sleep 1 of 1`) and
after its wake (`woke after 30.0 s by timer`). The thumbnails' 40x79-pixel cells cannot show a diamond or the boxes. The Mac's webcam
sees the panel: `imagesnap -d "HD Pro Webcam C920" -w 1.5 cam-$(date +%H%M%S).jpg`, then the time against the console's. The verdicts:
- fix right and ctl wrong: 0007 is the fix.
- Both right: the photos' runs were chance; repeat ctl.
- Both wrong and coh right: the cause is CPU-written pages, and the kernel's coherence level is the lever.
- All wrong: read `ram-gfx-all` and `ram-gfx-bar`.
- Boxes before the sleep and none after it, in fix as in ctl: the boxes are the first render's state, not 0007's business.

Built offline 2026-11-12 in an agent worktree: KC (the 0064 kernel, PianoKeyboard, 24 native kexts, every vtable check 0 problem
slots) `dd4e7b22c65db32a…`. Images (`verify-ram-images.py` PASS each; command lines 930-955 bytes): `ram-gfx-fix` `ed9447fcbddaef9e…`
(seed `e32722ed…`), `ram-gfx-ctl` `61fabf033b49bf59…` (seed `d8f330bc…`), `ram-gfx-all` `633ff36739d65269…` (seed `866ea0f5…`),
`ram-gfx-coh` `871c5cc94eeebc39…` (fix's seed), `ram-gfx-bar` `f0aad23b9507b487…` (seed `ce90a139…`), the dump `8df7b15ae95a3123…`.
Rebuild them in the main checkout before a run (the kernel's and the seeds' bytes depend on where they were built).

### Allocation limits and the video wallpaper, 2026-11-12

The owner's report: a fixed per-surface cap of about 97 MB is not acceptable for macOS, whose clients assume Apple's 16384x16384 textures
(1 GiB at 4 bytes a texel), and the login window's aerial video wallpaper is a bug to fix. Both are fixed in this tree: no fixed cap
remains, each layer's limit is a real resource, and each refusal says which one on the console.

#### The failing surface, and the 97 MB

- **The frame.** WindowServer's texture over each frame of the login window's aerial: 4096x2160, Metal pixel format 503 (`YCBCR8_444_2P`:
  YCbCr 8-bit 4:4:4 over two planes). Core Animation asks format 503 for a CoreVideo `'444v'` surface (host trace, `render_trace_host`
  `CA_VIDEO=444v`, on the Mac's own GPU and through the plugin). Its planes as CoreVideo lays them out: luma 4096x2160, 1 byte a
  texel, rows of 4096 bytes (8.4 MiB); chroma 4096x2160 Cb/Cr pairs, 2 bytes, rows of 8192 bytes (16.9 MiB); 25.3 MiB in all. The
  tablet's own fourcc, row alignment and offsets are on its console with frontend 0003 (lines below): it may be `'444f'` (full range).
- **Why it was refused.** Not by size: the VM's frontend refused every two-plane YCbCr surface texture of more than 1 Mpx (1024x1024
  pixels), whatever its bytes, but plane 0 of a 4:2:0 one (500/505) in WindowServer, whose planes the runtime reads in place
  (`METAL2VULKAN_YCBCR_PLANES_ONLY`). The frontend computed no size at all: no wrong bytes per texel, no plane sum, mip levels, UBWC
  factor or slice count. Its message ("converts on the CPU") was wrong for this runtime too.
- **The 97 MB.** The memory the runtime (metal2vulkan) makes such a texture with: an `R16G16B16A16_SFLOAT` image of the converted texels,
  8 bytes a texel (it holds every value of Metal's 1/2048 grid exactly): 4096x2160x8 = 67.5 MiB, plus a staging copy of both planes,
  25.3 MiB: 92.8 MiB = 97.3 MB per texture. Measured on the host: `native-metal: surface texture 4096x2160 fmt 503 YCbCr8 4:4:4 plane 0:
  made, 92.8M of device memory for it`; the kernel saw a BO of 80 MiB (the image in Turnip's size class) and one of 28 MiB (the staging),
  108 MiB. WindowServer keeps a texture of each surface of the decoder's pool (the VM-era note in the k27 tree's frontend patch script),
  so a pool of N surfaces holds about N x 108 MiB of BOs.
- **The conversion runs on the GPU**: a refresh dispatch compares the planes with the staging copy and a conversion dispatch writes the
  image only where they changed. On the host, a pass sampling the texture with new planes each time took 0.11 ms of CPU (a BGRA8
  surface texture's 0.07 ms), creating it 22 ms (the hostsim's zero fill of 108 MiB). The GPU's share on the A830 (about 25 MB read and
  70 MB written per new frame) is for the tablet's meter lines.
- VTDecoderXPCService's own textures over 4K frames (formats 501 and 543 in the attended runs) met the same rule and are made now too;
  it is a small client (320 MiB window).

#### The limits, end to end

| Layer | Limit | Refused with |
|---|---|---|
| Kernel, per object (PianoA830 macOS builds) | Query's `max_bo_bytes` = the connection's GPU window (the render server's 3.5 GiB, large 768 MiB, small 320 MiB; at most 4 GiB less a page, the largest size Turnip's fields describe; upstream 256 MiB) | `PianoA830: gpu call failed: <proc>[pid] slot N BoAlloc -> 0xe00002c2 (BadArgument)` then `gpu BoAlloc refused: N MiB is past this connection's per-object limit of W MiB (its GPU window)` (BoImport alike) |
| Kernel, memory | the BO pool (a quarter of the RAM up to 2 GiB; a 1 GiB BO is one extent when one is free), else scattered wired pages from XNU | `gpu BoAlloc refused: N MiB: pool F MiB free, largest L; then no pages from XNU (0xe00002bd NoMemory)` |
| Kernel, the shared VM | 524288 table ranges (a scattered 1 GiB BO takes 262144 of them), 32768 mapping records | `gpu BoMap refused by the VM: table ranges full, N needed, M free of 524288 (...)` |
| Kernel, the window | each mapping inside the connection's window | `gpu BoMap refused: iova ... + N KiB ends past this connection's window ...` |
| Turnip (0004, 0008) | `maxMemoryAllocationSize`, `maxBufferSize`, images' `maxResourceSize` = the per-object limit within the window; images 16384 (1D, 2D, cube), 2048 (3D), 2048 layers | `TU: error: NativeAdreno: a BO of N MiB is past the per-object limit of L MiB (maxMemoryAllocationSize: the kernel's K MiB, GPU window W MiB); refused`; a full window: `TU: error: darwin: no GPU address range of N bytes: U of W bytes in use, H holes` |
| Metal (frontend 0003) | `maxBufferLength` = Turnip's per-object limit; `maxTextureWidth2D`/`Height2D` 16384 (the runtime's), `maxTextureDimensionCube` 16384, `maxTextureWidth3D`/`Height3D`/`Depth3D` 2048, `maxTextureWidth1D` 16384, `maxTextureLayers` 2048, `maxTextureBufferWidth` Turnip's `maxTexelBufferElements` (all of these but the 2D ones answered 0 before); `recommendedMaxWorkingSetSize` Turnip's heap (the window, at most its share of the RAM) | `native-metal: texture (fmt F WxHxD, L levels, S slices, layout N, maxBufferLength M) refused: <the runtime's reason>`; `native-metal: buffer of N (options O, maxBufferLength M) refused: ...`; surface textures below |
| IOSurface | Apple's own maximum (16384x16384 on the build Mac); an import is one BO within the per-object limit | `native-metal: surface texture WxH fmt F plane P (at O, row R): refused (4): import: ...` |

Each Metal process says what its device reports once, at open: `native-metal: limits: 2D 16384, cube 16384, 3D 2048, layers 2048;
buffer 3584.0M (kernel object 3584.0M, window 3584.0M), heap 3584.0M; IOSurface 16384x16384` (WindowServer; a small client 320.0M).
Turnip names each BO of 256 MiB or more larger than any before it: `TU: info: NativeAdreno: a BO of 1028 MiB, the largest so far
(per-object limit 3584 MiB, GPU window 3584 MiB)`. The frontend's surface lines, two per texture (8 per call site, then the 16th, 32nd,
...): every refused one, every one that took 64 MiB or more or lies over a surface of 256 MiB or more, and every YCbCr one over 1 Mpx:
```
native-metal: surface texture 4096x2160 fmt 503 YCbCr8 4:4:4 plane 0: made, 92.8M of device memory for it
native-metal: surface '444v' 4096x2160 25.3M, p0 4096x2160 1B r4096/4096 @512 8.4M p1 4096x2160 2B r8192/4096 @8847872 16.9M
```
(the surface's code, size and allocation, then per plane its size, bytes per element, row bytes / their alignment, offset and rows x
height). Large plain textures and buffers: `native-metal: texture 16384x16384x1 fmt 80 L1 s1 a1: made, 1032.0M by the runtime's layout
(maxBufferLength 3584.0M)`.

#### Host checks (all pass, 22 of 22)

`check-turnip-a830-host.py` builds the hostsim twice: as upstream (256 MiB) and as piano's kext (`-DADRENO830_MACOS`, with the 16 GiB
aperture, `HOSTSIM_VA=16`). plugin_host's new sections, per run:

| Run | Per-object limit | 16384x16384 BGRA8 texture, and over a 16384x16384 IOSurface | 4096x2160 frames |
|---|---|---|---|
| `plugin_host-16k`, `-4k` (upstream, slot 0) | 256 MiB (window 1536) | refused before the kernel; a 256 MiB buffer made, one past it and 8192x8192 RGBA8 refused before the kernel | `'444v'` as 503 sampled (108 MiB of BOs), `'420v'` as 500 sampled in place |
| `-slot4`, `-reslot` (upstream, 124 MiB window) | 124 MiB | refused before the kernel | none (below 256 MiB) |
| `plugin_host-macos` | 3584 MiB | made and rendered into: a BO of 1028 MiB (one VM range), an import of 1024 MiB | both sampled |
| `-macos-scatter` (`HOSTSIM_SCATTER=1`, as outside the pool) | 3584 MiB | made: 263168 VM ranges for the BO | both sampled |
| `-macos-pool` (`HOSTSIM_POOL_MIB=1536`) | 3584 MiB | made: 1028 MiB of the pool, one range | both sampled |
| `-macos-slot4` (a small client) | 320 MiB | refused before the kernel (Turnip's line) | both sampled |

`run-a830-host-tests.py`: 46 passed in both passes (1 known), with the window limit, the refusal reasons and lines, a 288 MiB BO. The render
trace (`render_trace_host plugin 3200 2136 ...` with `CA_MODE=1 CA_VIDEO=444v`, build line in its header, now with `-framework CoreVideo`):
the old plugin refuses Core Animation's 503 texture at each frame (`surface texture refused: 4096x2160 YCbCr format 503 converts on the
CPU`, 8 draws), this one makes it (24 draws, as on the Mac's own GPU). The bundle of these checks: `NativeAdrenoMetal` CDHash
`3b48e955889824ef61d273680a777cde4da59eeb`, `libvulkan_freedreno.dylib` `33f6503bfd94aa7414663e10d19ed81ffdcb2e08`.

#### The wallpaper of the test images: still by default, the video on request

Before any login, macOS's login window (SecurityAgent's loginwindow plugin) reads the account's picture from
`/var/db/Wallpapers/<GeneratedUID>/Wallpaper.png` (what `wallpaperexportd` writes after a login) and plays the default aerial video only
without it: the tablet's console shows SecurityAgent's `[com.apple.wallpaper:access] Failed to load wallpaper image for user with UUID ...`
and ImageIO's `can't open '/var/db/Wallpapers/...'`, then VTDecoderXPCService's start and WindowServer's `Failed to allocate MTLTexture
from IOSurface 0x12` every 100 ms (runs `20261112-104004` and `-105345`: 14559 and 12286 of them, one surface each). The path and the
fallback are macOS 26's code (this Mac's, read for behaviour); macOS 27's binaries are not here, its console agrees.

`DESK_WALLPAPER=still` (the default of `tooling/k27/build-desktop-images.sh` and `tooling/k27/build-gfx-test-images.sh`) stages
`tooling/k27/still-wallpaper.sh` and its files (`tooling/k27/still-wallpaper.py`) into each staged seed, and the boot job runs the
script first after the clock, as root (SecurityAgent reads the picture about 7 s later). Since 2026-11-14 the `Metadata.plist` and
wallpaper-store `Index.plist` choose Apple's own `/System/Library/CoreServices/DefaultDesktop.heic` by file URL. Read-only inspection
of the tablet's macOS 27.3 confirmed that this is a symlink to `/System/Library/Wallpapers/.default/DefaultAerial.heic`, the still
picture of the default wallpaper: HEIC, 3840x2160, 8,365,830 bytes. No Apple picture or property list is copied into this repository
or staged; the picture is read from the tablet's own system volume at run time.

Once a boot the script uses macOS's `sips -s format png -z 2136 3200` to convert that stock picture to the panel's 3200x2136 PNG in a
temporary file. The generated one-colour `still.png` (`#5A4A2E`, dark ochre) is now only the fallback when the stock picture is absent
or conversion fails. For every local account (uid 501 or more, its GeneratedUID read from the local directory node at boot: only root
may read it, so it cannot be staged) and for root's and _securityagent's fallback ids it installs
`/var/db/Wallpapers/<id>/Wallpaper.png` and `Metadata.plist` (root's, 0644, as `wallpaperexportd` leaves them), and the account's
store for the desktop after the login. The choice files name the stock picture even when the login export has to use the fallback.

An absent choice is written. So is one that is ours: either the earlier ochre choice, recognised by `UniXNU Still` in the existing
binary `Metadata.plist` / `Index.plist`, or the current generated choice, recognised byte for byte. Anything else is the user's choice
and stays untouched; an existing partial export whose metadata cannot establish that it is ours is conservatively kept too. Console:
`still-wallpaper: uid 501: login picture replaced ours, store replaced ours`, with `written` for an absent choice and `kept the user's`
for another one. `tooling/k27/test-still-wallpaper.py` exercises those rules, the `sips` arguments, both fallbacks and cleanup against
a temporary fake root, with synthetic fixtures only. `DESK_WALLPAPER=video` stages none of it: the aerial video, the path this fix
makes drawable. `build-desktop-images.sh plain` keeps the stock seed (the video).

**The installed system** (2026-11-12): its seed is the store's base and is never restaged ([data-store.md](../data-store.md) §9), so the
same script and files come with the system layer as the unit `piano-still-wallpaper` (`configs/userland.toml`: the script as
`/usr/local/libexec/piano-still-wallpaper`, its files in `/usr/local/share/piano/wallpaper`, a LaunchDaemon that runs it once a boot,
log `/private/var/log/piano-still-wallpaper.log`). It runs at the layer's installation and at every boot after. On the owner's Data the
existing `UniXNU Still` login exports and account store are replaced by the stock choice; a wallpaper the owner has since chosen is kept.
The new stock-picture conversion and replacement behaviour have not yet run on the tablet. **Revisit the default video wallpaper when
hardware video decode (backlog B10, Iris) works.**

#### The verification image

```sh
K27_KERNEL=<k27 tree>/out/k27/kernel-k27-0064-native.macho PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh
tooling/k27/build-gfx-test-images.sh video fix     # out/ram-gfx-video (the aerial video kept), out/ram-gfx-fix (the still default)
tooling/native/native-loop.sh out/ram-gfx-video/boot-piano-macos-ram-A-bundled.img
```

`ram-gfx-video` is `ram-gfx-fix` (Turnip 0001-0008, frontend 0001-0003, `TU_DEBUG=sysmem`, the test sleep at 240 s,
`piano-reset-after=720`) with the default aerial video and VTDecoderXPCService's and the aerial extension's errors in the boot job's log.
Console lines, in order (`grep -a -E` on the USB console):
- `native-metal: limits: 2D 16384, cube 16384, 3D 2048, layers 2048; buffer 3584.0M (kernel object 3584.0M, window 3584.0M)` from
  WindowServer; 320.0M from the small clients, 768.0M from the large ones.
- **`WindowServer: native-metal: surface texture 4096x2160 fmt 503 YCbCr8 4:4:4 plane 0: made, 92.8M of device memory for it`**, then
  `native-metal: surface '444v' 4096x2160 ...` (or `'444f'`: the frame's code, its planes' rows, alignment and offsets): the frame's
  geometry on the tablet. One pair per surface of the decoder's pool (8, then the 16th, 32nd, ... on stderr).
- No `surface texture refused: 4096x2160 YCbCr format 503 converts on the CPU` (the old frontend's line) and no `Failed to allocate
  MTLTexture from IOSurface` from WindowServer (CoreAnimation's, in the boot job's error log).
- A refusal instead says which limit: `surface texture ... refused (5): <why>`, Turnip's `NativeAdreno: a BO of N MiB is past ...`
  or `darwin: no GPU address range ...`, the kernel's `gpu BoAlloc refused: ...`; and `PianoA830: gpu va/map: 0:WindowServer U/3584M`
  every 30 s while it changes: WindowServer's mapped MiB, about 108 MiB more per frame surface.
- VTDecoderXPCService: its own textures (formats 501/543 in earlier runs) made or refused with these lines, in its 320 MiB window.
- The cost: `PianoA830: t gpu meter rs N a/b ms` (the render server's mean and longest GPU time per job, the conversion included)
  and `row0 GPU RUN <MHz>`, against `ram-gfx-fix`'s still picture.
- None of `gpu recovery`, `gpu DEVICE LOST`, `MESA: error: device lost`, `exit: pid N WindowServer`.

The webcam (`imagesnap -d "HD Pro Webcam C920" -w 1.5 cam-$(date +%H%M%S).jpg`): `ram-gfx-video` shows the login window over a moving
aerial landscape (sky, sea, terrain: its colours change between two pictures a few seconds apart), where every run so far showed flat
grey (`mean #909090`); `NativeGopDisplay: thumb frame ...` lines then report a non-grey mean that changes from thumbnail to thumbnail.
`ram-gfx-fix` shows the login window over Apple's stock default still picture (the fallback is uniform dark ochre only if the stock
picture cannot be converted), with `still-wallpaper: ... login picture written` or `replaced ours` on the console and no
VTDecoderXPCService start before a login.

Built offline 2026-11-12 in an agent worktree (the 0064 kernel, 24 native kexts, every vtable check 0 problem slots, the native kext
rule passed): KC `a5706b5b5e5c76f0…`; `ram-gfx-video` `5cba0b63fdb287cb…` (seed `921b5d98…`), `ram-gfx-fix` `7f36b4eaaf6223bf…` (seed
`d10bc6d3…`), the dump `f07f312ad8e9116a…`; `verify-ram-images.py` PASS for each. Rebuild them in the main checkout before a run.

### Out of device memory on the first desktop sessions, 2026-11-12

The owner's first real desktop sessions (image desk-dev, built 17:20 from main; console `logs/usb-console/20261112-172703-port0`):
WindowServer aborted twice within five minutes (17:32:22, pid 98; 17:34:05, pid 1463) and the session fell back to the login window.
Both crash reports: SIGABRT in SkyLight's `MetalBacking::AbortWithTextureInfo` <- `MetalIOSurfaceBacking::PrepareForUse` <-
`CaptureSurfaceMetal::Populate` <- `_XHWCaptureWindowListToIOSurface` (a window capture; SkyLight aborts by design when the texture
over a window's surface cannot be made). WindowServer's log just before: `native-metal: texture (fmt 80 128x128x1 ...) refused:
texture: OutOfMemory(Device)` (also 436x24, 448x64, 102x102), `texture over buffer refused: texture over buffer: OutOfMemory(Device)`,
`surface texture 1720x998 fmt 80 plane 0 (at 0, row 6912): refused (5)`, SkyLight's `MTLTexture creation failed - Size=[1720 x 998]`.

#### Which limit: XNU's wired pages, behind a fragmented pool

- **A small texture asks for a block.** The runtime (metal2vulkan) places textures and buffers in pooled blocks of `VkDeviceMemory`
  and makes a new block when none has room (a request larger than half a block takes a dedicated one): a 128x128 texture refused
  with OutOfMemory(Device) is a block that could not be made. The kernel's refusals of those minutes are all block-sized: 16, 24, 28,
  34 and 49 MiB.
- **The kernel's answer** (17:31:22, 60 s before the first abort): `gpu call failed: WindowServer[98] slot 0 BoAlloc -> 0xe00002bd
  (NoMemory)`, `gpu BoAlloc refused: 49 MiB: pool 168 MiB free, largest 19; then no pages from XNU (0xe00002bd NoMemory)`; then 24
  MiB (127 free, largest 16), 28 MiB (79 free, largest 14), WindowServer's 10th, 100th, 1000th and 10000th failure within 38 s, and
  the same for Siri AI, iconservicesagent and Terminal (16 MiB each, `256 kept for the render server`). So: the BO pool (1024 MiB)
  had room in total but no extent as large as the block (a pooled BO was one extent), and outside the pool XNU gave no pages.
- **XNU's rule** (xnu `vm_page_alloc_list`, under `kernel_memory_allocate`, which IOBufferMemoryDescriptor's scattered allocation
  reaches): when no free page can be taken and `ptoa(vm_page_wire_count + vm_page_free_target) + size > max_mem` the allocation is
  refused at once (KERN_RESOURCE_SHORTAGE: the IOBufferMemoryDescriptor is null, NoMemory) instead of waiting for the pageout daemon.
  That is a limit on *wired* memory, not on free memory: `memory_pressure` said 22 % free, no process was under memory pressure, and
  `vm_stat` at 17:40 had 1,519,852 pages wired (5.8 GiB of the 8 GiB XNU sees), 40 MB free.
- **The second WindowServer** (pid 1463) failed the same way unseen: the console's failure lines were counted by process name, and
  pid 98's count was past 10000. Its neighbour's line at the time: `gpu BoAlloc refused: 34 MiB: pool 71 MiB free, largest 66, 256 kept
  for the render server; then no pages from XNU` (VTDecoderXPCService[1966]). A new process now starts its own count (below).
- **Not the limit**: the per-object limits and windows (WindowServer 1349 of 3584 MiB, VTDecoderXPCService 144 of 320, Siri AI 261 of
  320), the VM's table ranges (333350 of 524288 at the worst, 63.5 %) and records (3569 of 32768), Turnip's heap, the import count
  (`imp` 3507 then, back to 128 when WindowServer went: they follow the process; 1812 in the third session and flat).
- **Why the pool is 1024, not 2048**: the board asks a quarter of the RAM (`board: BO pool 2048 MiB (a quarter of the RAM, 512..2048;
  RAM 8192 MiB)`) and S3 halves the request until a physically contiguous reservation succeeds: 20 s into this boot there was no 2 GiB
  run, 1 GiB was had (`row2 MEM pool 1024`).

The GPU's share of the wired memory at the first abort (`gpu va/map: ... 2257 MiB mapped; pool 955/1024 MiB, 872 MiB outside it`):
the pool, 1024 MiB (wired for the boot from S3 on, used or not), own BOs outside it 872 MiB (scattered wired pages), imports pinned
about 430 MiB (the mapped total less the pool's use and the outside BOs), page tables and span records a few MiB: about 2.3 GiB. Beside
it the volatile Data disk held 1378 MiB (NativeRamBlock, `held in chunks`). Who held the GPU memory: WindowServer 1349 MiB (own BOs
about 1200, imports about 150), iconservicesagent 263 (its peak 766), Siri AI 261, VTDecoderXPCService 144 (peak 300), Dock 74,
WallpaperAgent 66, Terminal 56, ControlCenter 26, eleven more 1 MiB each.

#### The fixes in this tree

- **The pool's room is used (PianoA830).** A BO no single free extent holds is cut from several, the largest first and the last one
  best fit, at most 64 (`NativeAdrenoPoolMaxPieces`; one span and one GPU range each, no kernel mapping), for a write-combined pool and
  a BO that did not ask for one span (`NativeAdrenoMemory::allocatePooled`). The 49 MiB block of 17:31:22 would have been three or four
  extents of the 168 MiB free, and every 16 MiB block after it came out of the pool's 79-140 MiB. Extents are counted per piece, so the
  free list's bound holds; a BO's pieces all go back at its release. Host tests (`test_memory`, ADRENO830_MACOS): 12 MiB from three 4
  MiB gaps (three spans in order, zeroed by span, write-combined by flag, given back and merged), a one-span request not cut, more than
  is free refused with nothing taken, 65 pieces refused and 64 made from 200 single free pages, nothing lost.
- **Each process's failures are named (PianoA830).** The failure lines' counts (`gpu call failed: ... N times`) restart for a new
  process of the same name (the event key keeps the pid): a second WindowServer's first refused BoAlloc is on the console with its
  reason (`test_vamap`: 10000 failures of pid 98, then pid 1463's first written).
- **Idle processes give their memory back (Turnip 0009).** Cached BOs older than 2 s go back, by a one-shot timer that runs only while
  something is cached or a freed BO waits for its fence, and reaps a process's freed BOs whose fence passed after it went idle (before,
  both waited for the process's next allocation or free: an idle Siri AI or iconservicesagent kept its cache and its last frees for
  good). The cache budgets follow the window: 96 + 16 MiB for the render server as before, 32 + 8 for a large client, 16 + 4 for a
  small one (19 clients at 112 MiB each could have held 2 GiB).
- **A BoAlloc without memory gets the others' caches (Turnip 0009).** After its own cache went back, the process posts
  `org.unixnu.piano.gpu-reclaim`; every GPU process gives its whole cache back at once (its timer fires now), and the BoAlloc is tried
  again after 4, 8, 16, 32 and 64 ms, reaping its own freed BOs before each. A whole series that failed makes the next BoAlloc fail at
  once for a second (no allocation stalls 120 ms in a row). This is the transient refusal SkyLight's capture cannot survive: with it
  the capture's surface texture is expected to be made after the wait instead of WindowServer aborting (not yet seen on the tablet).

- **What a large client holds is on the console (PianoA830).** With the address-space lines, every 30 s while they change, each client
  of 128 MiB or more gets `gpu va/sizes: 0:WindowServer <1M n/MiB 1-16M n/MiB 16-64M n/MiB 64M+ n/MiB imp n/MiB` (own BOs by size,
  then imports): the runtime's blocks, large textures or conversions and imports told apart, for WindowServer's 1.2 GiB.

Checked on the host: `run-a830-host-tests.py` (the whole suite in both passes with the kext build; test_memory's pool pieces,
test_vamap's sizes line and per-process counts, test_userclient's size classes), `check-turnip-a830-host.py` 24 of 24, two of them
new: `deferred_bo-no-memory` (BoAlloc answered NoMemory twice: made after the waits, with its stderr line; seven times: refused after
the whole series, 124 ms at least; once more within the second: refused at once) and `deferred_bo-idle-trim` (a freed BO cached, then
given back to the kernel with no further call, `TU_DARWIN_BO_CACHE_AGE_MS=200`); the image build below.

#### Still open (what to read on the next run)

- Wired memory is the budget: every GPU byte is wired (the pool for the boot, a BO while it lives, an import while it is mapped).
  Apple's GPUs page resources in and out; here a pageable BO design (pages wired while a job uses them) would be the real fix.
  Until then: with XNU's 13 GiB window (being raised from 8 GiB) the pool's default stays a quarter of the RAM up to 2048 MiB, the
  volatile Data disk's budget 2048 MiB (`data-volatile-mib`), and the GPU's peak above the pool goes to scattered wired pages; with
  about 2.9 GiB wired by everything else (17:40: 5.8 GiB wired less the GPU's 1.47 and the disk's 1.44; about 1.6 GiB of it phantom,
  the pool's never-granted 2048 MiB request's pages counted as wired, `docs/bringup-debugging.md` §6), a GPU peak of 2.5-3 GiB and
  the disk's 2 GiB, about 5 GiB of the 13 stay pageable.
- The runtime keeps one empty block per memory pool for good (metal2vulkan's `KEPT_EMPTY_BLOCKS`, the prebuilt bridge): Turnip's
  timer cannot return memory the runtime still holds.
- WindowServer's own 1.2 GiB: what it is (the runtime's blocks, its surface textures, the 4:4:4 video conversion of 92.8 MiB a
  texture where the wallpaper is `'444v'`; the desktop's `'x420'` frames of the third session were sampled in place, `0.0M of device
  memory`) needs the frontend's per-process allocation lines; the kernel lines only show the total.
- Lines to read: `gpu BoAlloc refused: ...` per process; `gpu va/sizes: ...` (what WindowServer's own BOs are); `TU: error: NativeAdreno: a BoAlloc found no memory; ... made after N waits`
  (the reclaim worked) or `... still none ...` (real exhaustion); the `NativeAdreno BO cache:` third line (given back after the age,
  idle trims, reclaims asked and answered); `row2 MEM pool ... sc<MiB>` (own BOs outside the pool: should stay low while the pool has
  room); `vm_stat`'s wired pages.

Built offline 2026-11-12 in an agent worktree (the 0064 kernel, `PIANO_GPU=2 PIANO_VMM_PRESENT=0`): 25 native kexts, every vtable
check 0 problem slots, the native kext rule passed; KC `8ec1c9ae2b1bfa04…` (it has `va/sizes: %u:%s <1M`), Turnip
`libvulkan_freedreno.dylib` CDHash `7e41dda9bb1a8a9363f95c54e1f0b92d81cae6a0` (0001-0009), the plugin's `3b48e955…` unchanged, seed
`1ee2a4ed…`; `build-desktop-images.sh desk` from them: `ram-desk` `a58e8fd2239540c2…`, its checks PASS. The desktop images now
refuse a collection without the va/sizes line and a seed without 0009's message. In the main checkout, after this tree's commits:

```sh
K27_KERNEL=<k27 tree>/out/k27/kernel-k27-0064-native.macho PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh
DESK_RTC_OFFSET=1794397906 tooling/k27/build-desktop-images.sh desk-dev
```
