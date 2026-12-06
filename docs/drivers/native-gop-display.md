# NativeGopDisplay: macOS 27's display on the GOP framebuffer (k27 native kext)

> **Status 2026-11-11:** the native display is NativeGopDisplay alone. It carries its own `AppleParavirtGPU` nub, the default
> ADT has `/arm-io/gop-display` (`make-piano-adt.py --no-gop-display` leaves it out), and it is in the native kext list
> (`configs/k27-native-kexts.txt`). Build and run: `tooling/k27/build-native-image.sh`, then
> `tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img`. Measured: nub, display started on the boot
> framebuffer, root and Data unchanged.
>
> **2026-11-12 (built, host-tested, KC links; not run on the tablet yet):** the copy is a composition of the swap's layers (§5a):
> WindowServer's cursor (layer 1) is drawn over the frame, and a cursor-only swap redraws only its two rectangles. Against the
> flicker and white bands at the login of 2026-11-11: a frame the GPU has not finished is never copied (the previous one stays,
> the ticks retry), and a swap completes only once its own job is done, so a surface goes back to WindowServer only after the
> copy of the frame that replaced it. All on by default; `native-gop-display-cursor=0` and `native-gop-display-defer=0` give the
> old behaviour back (the fence rule stays).
>
> **2026-11-12 evening, damage copies (§5c; host-tested, built, not run on the tablet yet):** the idle desktop's kernel_task (38-60 %
> in `top`, desk-dev) is the copy: every frame read whole (27 MB, 20-27 ms) at 10-20 frames a second. The swap carries WindowServer's
> dirty region (the family keeps it at +417 of the request, found in its own code); a fence-covered frame now recomposes only that
> region and the cursor's rectangles, an audit of 32 panel points outside it after each such frame turns damage off for the boot at the
> first difference, and the whole panel is composed again every 10 s while frames come. The 60 Hz VBL tick stops while nothing moves.
> `native-gop-display-damage=0` gives the behaviour before back (every frame whole, the tick while the display is on).
>
> **2026-11-12, the bluish verbose boot (§5b; host-tested, built, not run yet):** `start()` no longer paints the panel blue-grey.
> Under `-v` it leaves the boot console's text alone (the console repaints only what changes, so the colour stayed around the text,
> crossed by lines); otherwise it clears to black. `native-gop-display-fill=0x203050` brings the old colour back.

First step of [display.md](display.md) (M2a, GOP adoption); no DPU register is written.

**2026-11-26 presentation-feedback audit:** [presented-time.md](presented-time.md) traces the 27.3 Metal/CA/SkyLight/IOMFB path and the supplied y12l all-zero `presentedTime` finding. The driver publishes `0x61a9/0x8750` in ProductAttributes, but CG can synthesize another identity depending on display type; those values are not an unconditional CG contract. Software VBL and job completion do not establish actual presentation timestamps. SupportedFrameInfo and absolute latch-time propagation are missing; the specific runtime cause remains open and the fix-image gate is HOLD.

## 1. Approach and why

The panel already scans a linear BGRA buffer: ABL's splash region (`0xfc800000`, 3200x2136, stride 12800, `dts/piano.dts`),
which SimpleFbDxe exposes as the GOP and DarwinBoot hands to XNU as the boot console (`PE_state.video`). XNU's console
draws there today. The display driver only has to give WindowServer an IOMobileFramebuffer and copy each swap's surface
into that buffer with the CPU.

The base is the VM-era display kext (provenance: `package/NativeGopDisplay/UPSTREAM`). macOS 27's WindowServer already drove
it on this same 27.0.1 collection, and its stage 1 is exactly this CPU copy into the boot framebuffer. GopFramebuffer (UniXNU,
d711e8c) was read but not used: its macOS display attributes follow the same kext, and it binds IOMFB through UniXNU's
XnuPrelink fixtures for the 27.3 collection, not ours. `UPSTREAM` lists what was taken and what changed. In short, the
virtio-gpu scanout and the GPU-work waits are gone, piano defaults are added (60 Hz, 239x163 mm, from the ADT or
`native-gop-display-*`), every init step logs, and the `AppleParavirtGPU` nub is this package's own. It publishes **one**
display, registry class `NativeGopDisplay`, and is the base for the later DPU flips. Its probe refuses in three cases: with
boot-arg `native-gop-display=0`, on a node without the `native-gop-display` marker, or with a `/arm-io/virtio-gpu` node
present (a VM's ADT); the nub then has no display.

A native run of 2026-11-11 with the VM-era GPU kext linked showed why a stub accelerator is worse than none: WindowServer
read its MetalPluginName and loaded the plugin, the plugin could not get a device (§6.1), and WindowServer exited; it was
relaunched 6 times in 240 s. Without it and without a display, WindowServer launched once and stayed up.

## 2. How WindowServer finds it

1. `tooling/adt/make-piano-adt.py` adds `/arm-io/gop-display` from `configs/k27-gop-display.toml` (unless `--no-gop-display`).
   Its `compatible` is exactly `paravirtualizedgraphics,gpu`, the string the framework looks for. It also carries the marker
   `native-gop-display`, `panel-width-mm`/`panel-height-mm`, `refresh-hz` and the `framebuffer-*` description. It has no
   `reg`, so the arm-io window does not change. Everything else is byte for byte the default ADT (checked with `adt-dump.py`).
2. ArmDTPlatform (in the kernel) creates an IOPlatformDevice nub for every arm-io child. NativeGopDisplay's own
   `AppleParavirtGPU` personality matches the nub by `IONameMatch`, sets `DisplayPortCount = 1` and registers.
3. IOKit matches the display on that `AppleParavirtGPU`: NativeGopDisplay (score 5000), unless its probe refuses (§1).
4. `IOMobileFramebufferLegacy::start` waits for IOSurfaceRoot, calls `start_hardware` (the display attributes, one
   3200x2136 timing, one 8-bit SDR colour element, power states, `hotPlug_notify(1)`), creates the default surface and registers.
5. WindowServer: IOMobileFramebuffer.framework (`iomfb_populate_all_display_infos`) walks `/arm-io`. For the child
   compatible with `paravirtualizedgraphics,gpu` it sums the `DisplayPortCount` of the `AppleParavirtGPU` services (1). It
   then waits for that many IOMobileFramebuffer services and opens ours. Swaps arrive through the family. On each VBL tick
   (an `IOTimerEventSource` at `refresh-hz`; there is no hardware vblank) the newest queued swap is programmed. Its layers go to
   the copy thread as a job (§5a), and the swap completes once that job is done (`native-gop-display-defer`).

## 3. Boot args

| Arg | Default | Effect |
|---|---|---|
| `native-gop-display=0` / `=1` | the ADT marker (1 in `configs/k27-gop-display.toml`) | 0: NativeGopDisplay leaves the nub (no display); 1: it takes it even on a node without the marker |
| `native-gop-display-hz=N` | ADT `refresh-hz`, else 60 | rate told to WindowServer and of the VBL timer (30..240). The panel stays at ABL's 120 Hz |
| `native-gop-display-120=1` | 0 | the fixed refresh contract (`GopRefresh.h`): the panel's own 120 Hz told through every interface WindowServer reads: the timing element at 120 (or `native-gop-display-hz`), `get_timing_attributes_gated` (27.3 slot 423; the family's answers 1/60 s whatever the mode) at one period as both minimum and maximum, the registry dictionary `IOMFBDisplayRefresh` published from it before the service registers (`setDisplayRefreshProperties`), the VBL tick on absolute deadlines. Logs `refresh contract: 120 Hz ...`; a refused publication falls back to the whole 60 Hz contract. Off: the family's slot and the relative tick, unchanged |
| `piano-dpu-dyn-refresh=0\|1` | 1 for built-in presentation, 0 for external | On ABI 2 after verified 120 Hz startup, the built-in panel offers 120 and 60 Hz presentation over 120 Hz lit scanout. An external presentation can opt into hardware switching. See [the M3 runtime contract](dpu-m3.md#runtime-60120-hz-pair). |
| `native-gop-display-color-log=1` | 0 | B1 milestone 1 (`GopColorLog.h`): Night Shift's two 27.3 entry points, `set_matrix` (slot 309: location, nine two's-complement S31.32 words, row-major) and `setBrightnessCorrection` (slot 314, 16.16), logged as they change (first 16, then every 100th); both answered `kIOReturnUnsupported` as the family's own do, with or without the argument, so nothing changes for WindowServer |
| `native-gop-display-shot=1` | 0 | Root-only still capture of the internal panel's scanout backing, via `machdep.native_gop_display_shot` (§9) |
| `native-gop-display-night-shift=1` | 0 | Routes location-9 `set_matrix` (nine row-major two's-complement S31.32 words) and `setBrightnessCorrection` (unsigned 16.16) to PianoDpu on the physical panel (`piano-dpu>=1`). Enables the call log and requests PCC replay on wake and mode set. See the [M4 test plan](dpu.md#84-m4-ram-boot-read-list). |
| `native-gop-display-mm=WxH` | ADT, else 239x163 | physical size, so the density and macOS's HiDPI ("looks like 1600x1068") modes |
| `native-gop-display-builtin=1` | 0 | the panel's IOMFB says `external` false (a Mac's internal panel): CGDisplayIsBuiltin and System Settings then call it built-in ("Built-in Display"). WindowServer treats a built-in display differently (CoreBrightness, [backlight.md](backlight.md) §5). Without it the driver publishes an external "Xiaomi Pad 8 Pro" with ProductAttributes ManufacturerID `XMI`, LegacyManufacturerID `0x61a9` and ProductID `0x8750`. These attributes do not guarantee the same CG numbers on every 27.3 display path; see [the identity trace](presented-time.md#panel-identity-driver-attributes-versus-coregraphics). The supplied y12l report does not record this boot arg or its actual CG identity. |
| `native-gop-display-bars=1` | off | 8 colour bars until the first frame (left to right: white, yellow, cyan, green, magenta, red, blue, black) to check channel order |
| `native-gop-display-fill=0xRRGGBB` | none | a solid colour until the first frame, to see that the mapping reaches the panel (`0x203050`, the blue-grey every boot had before 2026-11-12). Without it: a verbose boot's framebuffer is left to the boot console, any other is cleared to black (§5b). Under `-v` the colour stays around the text, crossed by lines (§5b) |
| `native-gop-display-refresh=0\|1\|2` | 1 | the refresh copies of the frame on screen on ticks 1, 2, 4, 8, 16 and 30 after a swap (for a GPU that finishes after the swap): 0 none; 1 all six after a frame no GPU fence covered (no PianoA830, or the wait gave up), only the last (tick 30) after one it did; 2 all six after every frame (the default before 2026-11-12) |
| `native-gop-display-cursor=0\|1\|2` | 1 | layer 1, WindowServer's cursor (§5a): 0 not drawn (before 2026-11-12: the pointer is invisible); 1 its glyph rectangle (IOSurface's origin and extents) blended at the layer's origin; 2 the whole cursor surface (should the extents ever be wrong) |
| `native-gop-display-defer=0\|1\|2` | 2 | when a swap completes (§5a): 0 at once (before 2026-11-12: the copy thread may still read a surface WindowServer draws into again); 1 at once unless the copy thread reads a surface the swap takes off the screen, then once that read is done; 2 once the swap's own job is done (flip mode always uses 2) |
| `native-gop-display-gpu-fence-ms=N` | 1000 | the hang guard of the fence wait (10..10000): a job whose swap's GPU fence has not passed by then is not drawn (the previous frame stays), its swap completes, and the ticks retry until the fence passes. Before 2026-11-12: 50 ms, then copied anyway |
| `machdep.native_gop_fence_deadline` | 0 | root runtime control on the verified M3 120 Hz flip path with GPU fences enabled. 1 requests a system-critical sleep of up to 1 ms with zero requested leeway between reads of the same fence. The period log reports polling time per setting. See [120 Hz throughput](m120-throughput.md). |
| `piano-dpu-pipeline=1` | 0 | internal panel, flip mode, GPU fences, no direct scanout, no dynamic refresh: a swap that is queued behind the current one waits for the GPU sequence read when it was queued, not for the one read when it is programmed (`GopSwapTickets.h`). One current swap, one flip per latch, completion at the latch and the hang guard are unchanged; a ticket that is missing, older than 250 ms or ahead of the ring falls back to today's read. Registers `machdep.piano_dpu_pipeline` (root writes 0/1: the off-control on the same boot) and adds a `pipeline:` line to the period log. Not yet run on the tablet. See [the swap pipeline](m120-throughput.md#swap-pipeline-2026-11-29). |
| `native-gop-display-late-boost=MHZ`, `machdep.native_gop_late_boost` | 0 | late frames told to the GPU governor (`GopLateBoost.h`, host test `tests/gop_late_boost_host.cpp`), on the fixed 120 Hz flip path with GPU fences only. A retired fence wait of 3000 us or more asks PianoA830's `piano-gpu-boost` for a floor of MHZ (222..1100) for 100 ms; while a request is in force a wait of 1000 us or more renews it, at most once per 50 ms. Needs `piano-gpu-boost=1` on the GPU side (unsupported ends the asking for the boot); every governor ceiling still wins. The sysctl (root) exists whenever the path is available, so one boot compares 0 and a frequency. Counters since boot in the period line `late boost: ...` (late waits are counted with the feature off too). Why: at the 222 MHz demand floor WindowServer's frame took 7-9 ms to retire and one swap is outstanding at a time, so it composed every second heartbeat (61.45 new frames/s measured); the half rate keeps the load under the governor's up rule. Not yet run on the tablet |
| `native-gop-display-frame-info=1\|2`, `machdep.native_gop_frame_info_phase_us` | 0 | frame info for CoreAnimation's heartbeat (`GopFrameInfo.h`, host test `tests/gop_frame_info_host.cpp`), on the internal panel's fixed 120 Hz flip path only. WindowServer's heartbeat timers align to `IOMFBDisplay::add_timing`, which is fed only by the frame-info callback; without a schema they free-run at the mode's 120.0000 Hz against the panel's 119.9984 Hz. With the arg `supported_frame_info` answers `Presentation_time`, `Presentation_delta`, and every new-surface flip reports the time the display worker saw its latch (1: continuous clock, 2: absolute clock) moved by the phase sysctl (root, -4000..4000 us, default 500; boot arg `native-gop-display-frame-info-phase-us`): at or before the latch for a phase <= 0, the same grid point one period back for a phase > 0 (a time in the future is refused by the consumer). Swaps that were not flipped report nothing. Counters in the period line `frame info: ...`. The drawable `presentedTime` becomes that reported time. Live switch `machdep.native_gop_frame_info_send` (root, 0|1; boot arg `native-gop-display-frame-info-send`, default 1): with 0 no time is sent (a flipped swap reports nothing, as an unflipped one does). Booted with 0 the heartbeat free-runs as without the arg, so one boot compares free-running and locked; set back to 0 after a lock the timers keep the last reference and drift only slowly. The period line counts latches held while 0. Not yet run on the tablet |
| `native-gop-display-vbl=0\|1\|2` | 2 (1 with `native-gop-display-damage=0`) | the VBL tick (60 Hz). 0: it runs always, as before 2026-11-12. 1: it stops while the display is off (`piano-display-power` false) once nothing is queued, waiting, refreshed or retried: a submitted swap starts it again, so does the display's power-on (line `display off: the VBL tick stopped, nothing queued or to refresh (stop N; ...)`). 2 (§5c): it also stops while the display is on and nothing moves (no refresh counting down, no undrawn frame to retry, the queue empty or behind a waiting swap), flip mode's rule: the family calls `swap_begin_gated` itself when a swap becomes ready. The `period N ms: N VBL ticks, N times the tick stopped ...` line counts it. `docs/power.md` "Idle wakeups by driver" |
| `native-gop-display-vblank-irq=0` | 1 (K11 #6, not yet run on the tablet) | the DPU's vsync (PianoDpu's MDSS SPI 83 line) as the tick instead of the software vblank timer, where its interrupt is live: the panel's instance arms INTF1's vsync bit through PianoDpu's `PianoDpuVblank` (`PianoDpuFlipClient.h`; PianoDpu keeps the bit on between its flips, its SPI 83 handler triggers this kext's provider-less `IOInterruptEventSource` per edge, and the tick runs at the true frame start with `fVBLDue` keeping the refresh grid's phase), the DP head's instance arms INTF0's and rides it for the head poll (a 250 ms leash; the unplugged 50 ms watch poll is unchanged). The timer stays as the bounded fallback: while the client is armed `fVBL` runs as a 2.5-frame leash and three leash fires without a vsync in between (or a refused arm, `piano-dpu-irq=0`, PianoDpu not serving) retire the client for the boot with the line `vblank: N ticks without a DPU vsync (SPI 83): the software timer ticks` (`... head polls without an INTF0 vsync ...`). 0 never arms: the timers exactly as before. Idle behaviour is unchanged (`vblStops`/`vblIdleStops` disarm with the tick stops). Not yet run on the tablet |
| `native-gop-display-flip=0\|1` | 1 with `piano-dpu=2 piano-dpu-flip=4` (or more), else 0 (2026-11-12) | flip mode (§5a, dpu.md §4.1): each frame without a cursor on the panel offered to PianoDpu's flip, the copy when refused; 0 keeps the copy where PianoDpu serves; 1 asks PianoDpu whatever its arguments (it answers `off` unless it serves) |
| `native-gop-display-damage=0\|1` | 1 | §5c: 1 a fence-covered frame whose swap names its dirty region recomposes only that region and the cursor's rectangles (an audit after each, damage off for the boot at the first difference); 0 every frame composed whole and the tick as before (`native-gop-display-vbl=1`): the behaviour before 2026-11-12's damage copies |
| `native-gop-display-copy-threads=1..6` | 6 | Total row-copy workers for a composition job, including the calling worker. Each worker reuses its scratch space across its assigned damage rectangles. `machdep.native_gop_display_copy_threads` changes the limit at runtime. |
| `native-gop-display-damage-full=S` | 10 | §5c: with damage copies, the whole panel is composed again when S seconds passed since the last whole composition and a frame comes (0: never, 1..3600) |
| `native-gop-display-thumb=N` | 30 | a thumbnail of the frame on the panel (see §5) on the first frame and then every N s; 0: none |
| `native-gop-display-copy=BITS` | 0 | the copy's cost (§6 risk 3): bit 0 skips the refresh copies of a frame whose copy waited for the GPU's fence and saw it retired (the last one, tick 30, still runs): since 2026-11-12 that is the default (`native-gop-display-refresh=1`), and bit 0 turns `=2` back into it; bit 1 maps surfaces cacheable and cleans/invalidates by VA exactly the rows (or row spans) each job reads, after its fence wait. Bit 1 not run on the tablet yet; the periodic `copy mode ...` line says what it cost |
| `native-gop-display-copy-ab=1` | 0 | (2026-11-14, `docs/boot-time.md` §11) the one-boot A/B of bit 1: surface reads uncached and cached by turns, one report period (~10 s) each, switched on the copy thread before a job (its surface maps let go, so the next jobs map them the new way); each period's `copy A/B: uncached N copies, read mean X us, copy mean Y us; cached ...` line counts every whole-frame copy by the mode it really used. Starts uncached (or as `native-gop-display-copy` says) |
| `piano-backlight=2` | off | (PianoBacklight's argument) each display power change is also handed to PianoBacklight ([backlight.md](backlight.md)) |
| `piano-gop-swapinfo-hold=0\|1` | 1 | On IOMFB ABI 1, hold the internal panel's swap-info notifications during display sleep and replay up to five on wake. Set 0 for the previous immediate dispatch. ABI 2 keeps immediate dispatch. See [display sleep verification](#display-sleep-verification). |
| `piano-dpu-pcc=1\|2` | off | (PianoDpu's, [dpu.md](dpu.md) §4.4) `swap_set_color_matrix` and `set_gamma_table` log each new matrix / table (raw words: B1d-0) and hand it to PianoDpu's PCC; without it both stay stubs. Since 2026-12-02 also ColorSync's ICC block transport (user client selector 0x4e, GopColorBlock.h): `set_block` 0x33 (the 0x40-byte ICC matrix, 3 scalars) decodes 16 s15Fixed16 and hands the top-left 3x3 to `PianoDpuColorMatrix` in its own slot 15, `set_block` 0x34 (the 0x290-byte TRC curve, 4 scalars) interpolates its 163 samples into the 771-word table and hands it to `PianoDpuGammaTable` (2 fits it, a real tone curve is refused there); `get_block` / `get_block_size` (slots 333 / 339) read them back. Off, an unknown block command and a malformed length answer the family stub's Unsupported |
| `piano-dpu-panel=1` | off | The copy worker drains the active job before M5a panel sleep, holds queued swaps and waits for PianoDpu before unblanking. See [DPU §4.5](dpu.md). |
| `piano-dpu-refresh=auto` | off | (PianoDpu's, §4.3) each frame shown is reported to PianoDpu (`PianoDpuSwap`: its 60/120 Hz policy) |
| `piano-dp=1` + `piano-dp-fake=S` / `piano-dp-fake-boot=1` | off | (PianoDp's D6, [displayport.md](displayport.md) §8.1) the nub reports 2 display ports and a second instance (`NativeGopDisplayExternal`, lines `NativeGopDisplay-ext:`) with a RAM surface, hot-plugged S s after its start (or connected from it); `-unplug`, `-cycles`, `-mode`, `-mm`, `-primary` shape it. No hardware, no `piano-display-power` of its own; the panel's instance is unchanged. Drivers that find this display by class may find the second one: D6 runs without them |

**The display power for other drivers.** The work loop publishes `piano-display-power` and sends `kIOMessageServicePropertyChange`
with the property name when it changes. PianoPolicy and PianoKeyboard's `piano-keyboard-blank=1` consume this message. With
`piano-dpu-panel=1`, publishing on waits for the panel wake to finish. The backlight callout requires `piano-backlight=2`.
Clients record the property change while running under the framebuffer's work-loop gate.
Since 2026-11-12 the panel's instance also publishes `piano-display-power-messages` = true at its start, before it registers: the
capability its readers check (PianoPolicy listens to the messages and drops its 5 s display tick when it is there; an older
NativeGopDisplay without it is polled as before, `docs/policy.md` §4). D6's second instance publishes neither property.

No boot arg is needed for the display. Everything else is the native set as it is (`K27_ARGS` in
`tooling/bootimg/build-ram-images.py`). For a log of the WindowServer stage, give the run more than the default 45 s
(`PIANO_RESET_AFTER=150` or more). The extra boot args above go in `PIANO_EXTRA_ARGS`.

### Display sleep verification

On an ABI 1 panel, the gated power edge sets or clears the 16-bit swap-info hold word at offset 7634.
While held, the six-slot ring retains its latest five eligible completions. The sixth slot lets the read and
write indices distinguish empty from full. Wake sends the retained records oldest first after the family
power-on notification and before the backlight-only VBL restart. WindowServer receives recent timing samples
even if no new swap arrives to start dispatch. Swap completion and `swap_wait` follow the existing family
path, and the backlight-only mode keeps its scan-out. ABI 2 owns a different field at offset 7634. It logs
once that the requested hold is unavailable.

Use `sysctl -n machdep.piano_dark_idle_state` to read the panel's `swapinfo_abi`, effective `swapinfo_hold`
and current `swapinfo_holding` flags. The cumulative `swapinfo_held`, `swapinfo_dropped`, `swapinfo_flushed` and
`swapinfo_dispatched` fields count buffered records, evicted records, replay attempts and all dispatch attempts.
The counters are independently sampled. Read them at stable points before, during and after the transition.

1. Capture the baseline in backlight-only mode with `piano-dpu-panel=0`, direct scan-out off and hold disabled.
   Use `ioreg -p IOService -l -n NativeGopDisplay` for `piano-display-power` and the user-client display state.
   During `pmset displaysleepnow`, confirm dispatch still advances and the VBL tick keeps running under the
   Electron workload. Inspect the driver's period and dark-stop logs. Check WindowServer's sleep log for
   `WillSleep`, `WillPowerOffWithImages` and `no sleep images`, and record any refusal.
2. Repeat on ABI 1 with the default hold. While dark, expect `swapinfo_holding=1` and flat dispatch and flush counters.
   Held and dropped counters may rise until the workload settles. Expect `machdep.piano_dpu_idle_state` to stay
   off when idle refresh is disabled and bit 0 of `machdep.piano_dark_idle` to stay clear. The VBL tick can
   idle once the queue and pending refresh copies drain. Wake should clear the hold, replay zero to five records,
   then resume normal dispatch.
3. Run a CVDisplayLink probe such as `/tmp/cvdl/cvdl 10` in the active GUI session while asleep. Expect the
   panel to be online and asleep, zero active displays for a single-panel setup, around 120 software callbacks
   per second and an actual refresh period of zero. The existing probe prints the reciprocal of the actual
   period as `inf`. Sample the Electron app's GPU and renderer processes and `kernel_task` over the same interval.
   The GPU process should approach idle from the roughly 55% baseline. Record package watts under matched
   conditions and compare against the earlier 5.9 W running and 2.7 W app-quit readings.
4. Repeat from the locked screen, waking via touch, power key and keyboard where each input can already wake the
   control. Check that the first visible frame arrives without a grey flash or waiting for another input event.
   Separately check M5 panel sleep and M2 system sleep on their supported profiles, including their
   existing panel/backlight sequencing and first-frame wake. If screen recording or AirPlay is in scope for
   the run, check that it recovers promptly after wake.

## 4. Build

NativeGopDisplay is in the native kext list, so `tooling/k27/build-native-image.sh` builds and links it (and the default ADT
has its node). The objects alone: `tooling/k27/build-native-gop-display.sh` (-> `out/native-kexts/NativeGopDisplay`; it
generates `IOMobileFramebufferABI.h` from the pinned vma2 KC base (`KC_BASE` in the direct wrapper), cached in
`out/k27/iomfb-abi/`). The command line is under DarwinBoot's 1023 bytes (`build-ram-images.py` checks it).

First built 2026-11-11 (offline) on kernel `kernel-k27-0058-native.macho` (sha256 a5204d95…) in a display-test KC (sha256
ce373b20…, vtable check 0 problem slots) with its ADT (c2a0ee63…); since then it is part of every native KC.

## 5. Progress in the pstore console mailbox

The lines below are in order (`tooling/native/xnu-log.py`, or `xnu-console.txt` of a run). `NativeGopDisplay: AppleParavirtGPU nub on gop-display, 1 display port`
comes first, from the nub. Then:

```
NativeGopDisplay: probe on AppleParavirtGPU (ADT gop-display): taking it         | "...: off (boot-arg native-gop-display=0)..." -> no display
NativeGopDisplay: start on AppleParavirtGPU (ADT gop-display)
NativeGopDisplay: boot framebuffer 0xfc800000 3200x2136 row 12800 depth 32       | "no boot framebuffer" / "unusable framebuffer"
NativeGopDisplay: framebuffer mapped write-combined at 0x... (27340800 bytes)
NativeGopDisplay: framebuffer cleared to black                                     | a verbose boot: "framebuffer left to the boot console's
                  text (-v) until WindowServer's first frame"; "framebuffer filled with #RRGGBB (native-gop-display-fill)..."; "...shows the colour bars"
NativeGopDisplay: copy thread started
NativeGopDisplay: display attributes published (one 3200x2136@60 timing, 8-bit SDR sRGB)
NativeGopDisplay: hardware started (VBL timer 60 Hz, power states registered, hot plug 1)
NativeGopDisplay: composition: layer 0 the frame, layer 1 the cursor blended (its glyph rectangle, premultiplied alpha); a swap
                  completes once its frame or cursor is on the panel; refresh copies after frames no GPU fence covered (the last
                  only after covered ones); a frame is copied only once the GPU retired its fence (hang guard 1000 ms)
NativeGopDisplay: started, display 3200x2136 at 60 Hz, 239x163 mm, with refresh copies
NativeGopDisplay: display on                                                      <- system and API power states both on
NativeGopDisplay: first swap submitted
NativeGopDisplay: swap layers 0x7 first seen (swap 1)                             (each new combination once)
NativeGopDisplay: layer 0: 3200x2136 'BGRA' (swap 1): the frame, composed at (0, 0)   (each new kind of layer once: 'BGRA', 'RGhA', 'b3a8')
NativeGopDisplay: layer 1 off (swap 1): the cursor hidden
NativeGopDisplay: layer 2 off (swap 1)
NativeGopDisplay: first frame (swap N); boot console released from the screen
NativeGopDisplay: surface 3200x2136 row ... offset ... format ... memory ...
NativeGopDisplay: first copy 3200x2136 format ... into the framebuffer in N us
NativeGopDisplay: N swaps submitted, N shown, ..., last frame P% non-black mean #RRGGBB centre #RRGGBB; N copies mean N us (... convert N write N) ...
                                                                                  (every ~10 s while swaps arrive)
NativeGopDisplay: thumb frame N: 3200x2136 'BGRA', P% non-black, mean #RRGGBB, centre #RRGGBB, 80x27 cells of 40x79 px, ramp " .:-=+*#%@"
NativeGopDisplay: thumb 00 |....80 characters, one per cell: its mean luma, dark to bright, as " .:-=+*#%@"....|   (27 rows)
                                                                                  (on the first frame, then every native-gop-display-thumb s)
NativeGopDisplay: layer 1: 128x128 'BGRA' at (X, Y) (swap N): the cursor, blended over the frame at that origin (premultiplied alpha)
NativeGopDisplay: cursor: surface 128x128, glyph X,Y WxH, hot spot (HX, HY) (origin-and-extents words ...); its pixel (0, 0) at
                  (X, Y) on the panel                                              (the first few cursor shapes)
NativeGopDisplay: cursor: N updates of its old and new rectangles, mean N us max N us, last at (X, Y)       (in the 10 s block)
NativeGopDisplay: N swaps completed once the copy thread was done (native-gop-display-defer=2), mean N us max N us after they were
                  programmed; N times a newer swap was queued behind the one waiting (not stalls)
NativeGopDisplay: N refresh copies not needed (their frame's fence wait saw the GPU done)
NativeGopDisplay: N jobs left undrawn (the GPU had not finished their frame within 1000 ms: the previous one stayed), N tick
                  retries, N refresh copies cut short by a swap                   (only when any)
NativeGopDisplay: the GPU had not finished a frame after 1000 ms (fence N): not copied, the previous frame stays; retried at the
                  next ticks (N so far)                                           (the first 8, then every 100th)
```

`ticks stalled` counts the times the work loop left a swap queued with none current: nothing in progress would program it (0 in
every log so far, a stuck queue otherwise). A swap queued behind one that waits for its copy (`native-gop-display-defer=2`, flip
mode) is not a stall but the back-pressure of the deferred completion: WindowServer swapping faster than the copies go (the clock's
minute animation at about 44 frames a second, the GPU's slow first frames); it is the deferred line's `times a newer swap was queued
behind`. Until 2026-11-12 one counter was both, so with the deferred completions `ticks stalled` climbed in every animation (114-400
a boot in queue6's images, `logs/usb-console/20261112-0542*` to `-0637*`) while nothing stalled: in those logs the deferred
completions take one copy (mean ~23 ms) at the login, 0 fence waits hit the 1000 ms guard and no job was left undrawn. Read the
latency from `swaps from submit to programmed` and the deferred line's mean/max.

The "last frame" figures and the thumbnail come from every 4th pixel of every 4th row as written to the panel, after conversion, in
any source format. "Non-black" means a channel above 8 of 255. Before 2026-11-11 the line said `last frame N lit centre X`, and that
was counted only for converted formats ('RGhA', 'b3a8'): on a 'BGRA' display it always read 0, meaning "not measured", not black.
Before 2026-11-12 the thumbnail and the panel showed only the main layer (a cursor layer, `swap layers 0x3: ... 1: 128x128`, was
not copied); since then both show the composition, cursor included.

Reading a run: up to `started, display ...` is the kernel side alone. `first swap submitted` means WindowServer composited
a frame. A WindowServer that exits about 30 s after `started` with no swap is the Metal wait (§6.1).

Failure lines: `IOMobileFramebufferLegacy::start failed`, `createDisplayAttributes failed (...)`, `swap_wait(...) = 0x...`
(the first 20), `a frame|a cursor surface WxH format 0x... row ... is not read` (the first 8), `no work-loop source for the deferred
completions: every swap completes at once, flip mode off`. The probe's refusal texts still end in "...'s display takes the nub" (the
VM-era display kext's name, kept in the binary); natively no other display is linked, so the nub then has none.

## 5a. Layers, the cursor and the copy race (2026-11-12)

**What the logs of 2026-11-11 showed** (`logs/usb-console/20261111-232732`, `-234057`, `20261112-000758`, `-003828`, grep
`NativeGopDisplay`): WindowServer on the A830 swaps the cursor as a layer of its own. `swap layers 0x2: 1: 128x128 0x42475241`
(cursor-only swaps, one per pointer move, hundreds a minute), `0x3: 0: 3200x2136 ... 1: 128x128` (a frame with the cursor),
`0x3`/`0x2` with layer 1 empty (the cursor hidden, as while typing), `0x7` with layers 1 and 2 empty (its first swap) and `0x5` with
layers 0 and 2 empty (right before `display off`). The driver copied only the largest surface, so the pointer never reached the panel.
At the same time every swap completed at once while the copy thread (about 20 ms a copy, plus up to six refresh copies after each
frame) could still be reading the surface the swap had just taken off the screen; the family hands such a surface back to WindowServer
at the completion, and WindowServer draws its next frame into it: the copy then reads a frame being drawn (horizontal bands, white
where the GPU had not drawn yet in sysmem mode) until the next copy. Typing at the login is the worst case: a few swaps a second, each
followed by refresh copies, so a keystroke's swap often lands while a refresh copy reads the previous frame. Fence waits that gave up
after 50 ms (`6 gave up after 50 ms` at the login, more during the desktop's first heavy frames) copied frames still being drawn: the
garbled phase.

**The approach: compose the layers in the driver** (not "advertise no hardware cursor"). The capability WindowServer would read lives
in user space (SkyLight, IOMobileFramebuffer.framework), which this repository does not reverse-engineer; the VM-era note that a
missing `CursorPlane` property makes WindowServer draw the cursor into the frame is contradicted by these logs (the cursor layer
came without one). AppleParavirtDisplay, the reference of every offset here, has a host cursor too: the family's swap carries the
cursor layer whatever the driver says. Composing is in this driver's hands, host-testable, and works the same for the copy and as
the fallback of flip mode.

**The ABI, derived the documented way.** The existing offsets (`kSwap*`) are AppleParavirtDisplay's reads in the k27 collection. For
the cursor's place the same function was read again (`kc27.bin`, 27.0.1 26A434, the k27 tree's `scripts/kc-disasm.py`; the
addresses are kc27's): `AppleParavirtDisplay::program_hardware_gated(bool)` (0xfffffe000869d4f8) tests bit 1 of +984, then
`ldur w2, [x8, #97]` and `ldur w3, [x8, #101]` (+0x28, +0x2c) and calls `program_hardware_cursor_gated(IOSurface *, int, int)` with
layer 1's surface (+2952) and those two words. That function calls `IOSurface::getImageOriginAndExtents()` (24 bytes through x8:
the glyph's rectangle x, y, width, height in the surface and the hot spot x, y, checked to lie inside it), stores the hot spot, and
hands hot spot + words to `program_hardware_cursor_position_gated(bool, unsigned short, unsigned short)`, the host cursor's hot-spot
position; a null layer-1 surface calls it with false (hidden). So +97/+101 (unaligned s32) are where the cursor surface's pixel
(0, 0) goes on the panel, and the glyph rectangle is the part to draw. `kSwapLayer1X/Y` and the `getImageOriginAndExtents` import
record this in `NativeGopDisplay.cpp`. No position is known for layers 2 and 3 (AppleParavirtDisplay reads none; none was seen with
a surface): they are logged, not composed.

**The composition** (`GopCompose.h`, used by the kernel and by the host tests alike):

- A swap's mask says which layers it changes; a set bit with a surface shows it, a set bit without one turns the layer off, a clear
  bit leaves the layer as it is (so a cursor-only swap keeps the frame). Layer 0 is the frame at (0, 0) (converted from 'BGRA',
  'RGhA' or 'b3a8' as before; black where it has no pixel or is off: the `0x5` swap before display sleep shows black); layer 1, a
  'BGRA' surface, is blended over it with premultiplied alpha (`src + dst * (255 - a) / 255`, saturated), its glyph rectangle at the
  layer's origin, clipped at the panel's edges (the origin may be negative or past the edge).
- A job is a snapshot of the layers (references held). A frame's job composes the whole panel row by row (each source row read once
  in one run, converted, the cursor's span blended, the row written at once). A cursor-only job redraws only the rectangle where the
  cursor was drawn and the one where it is now (one box when they overlap or are close, else the two): about 2 x 128 rows of 128
  pixels instead of 27 MB. The copy thread keeps what the panel shows (flipped or not, where the cursor was drawn), so a merged job
  still erases the old cursor.
- The copy thread holds one waiting job: the newest state wins (jobs it had no time for are merged into the next, the larger kind
  kept), and a refresh never displaces a swap's job.

**The race, closed** (`native-gop-display-defer=2`, the default): a swap completes only once its own job is done (from the work
loop, `jobDoneAction`), so the surface it replaces goes back to WindowServer only after the copy of the frame that replaced it: every
read of the old surface (its own copy, its refresh copies, a cursor move over it) came before. A refresh copy in the way of a swap's
job stops at its next row (it re-reads the frame on screen, and the swap's job draws a newer state), so a keystroke's swap does not
wait for a whole refresh copy. With `=1` a swap completes at once unless the job the copy thread is drawing reads a surface the swap
takes off the screen (the old frame, the old cursor image); the check and the offer are one step under the lock, so the copy thread
cannot pick up a waiting job that reads the released surface in between (the offer merges it into this swap's job, which reads only
what stays on screen). Refresh copies read only the frame on layer 0, which the family keeps on screen until a later swap replaces
it, and none is asked for while a swap waits. Flip mode has always used `=2` (the surface it replaces is free once the new one latched).
The cost: a swap completes one copy (about 20 ms) after it is programmed, instead of at once; WindowServer draws at most as fast as
the copies go (every frame it draws is shown; none is skipped).

**Fences: never a frame the GPU has not finished.** A job waits for its swap's GPU fence (the newest fence the GPU had handed out
when the swap was programmed) and is drawn only once the GPU retired it. Up to the hang guard (`native-gop-display-gpu-fence-ms`,
1000 ms): a job still unfinished then is not drawn at all (the previous frame stays on the panel; `the GPU had not finished a frame
...`), its swap completes so WindowServer is not held longer, and every tick asks for the whole panel again, drawn once the fence
has passed (a non-blocking check). Before 2026-11-12 the wait gave up after 50 ms and copied the frame as it was: the white bands. A
GPU that does not answer (no PianoA830, or `NotReady` after a device loss) gives no fence to go by: drawn as without fences, as
before. A frame whose fence wait saw the GPU done needs only the last refresh copy (tick 30, a safety net); a frame drawn without a
fence gets all six. Refresh copies are fence-checked too. The cached-read option (`native-gop-display-copy` bit 1) invalidates
exactly the rows a job reads, after its fence wait.

**Flip mode** (`native-gop-display-flip=1`, on by itself since 2026-11-12 where PianoDpu serves: `piano-dpu=2 piano-dpu-flip=4`): the DPU has no cursor pipe yet, so a frame is offered to the DPU only while no
cursor is on the panel; with one, the frame is composed into the boot framebuffer and the boot framebuffer put back on the panel
(logged once: `flip mode: a cursor is on the panel: ...`), and cursor moves then redraw their rectangles there. When the cursor hides,
the next frame flips again. A cursor showing up over a flipped frame composes the whole panel first. A second DPU pipe for the cursor
(dpu.md §4.2.6) is later.

**Host tests** (`package/NativeGopDisplay/tests/gop_host.cpp`, run by `tooling/k27/build-native-gop-display.sh` before the build,
1109 checks: 52 of them §5b's start fill, 297 §5c's damage): rectangles and clamping, the cursor's damage; `round(a*b/255)` exhaustively, the blend against a reference over 200,000
pixels, saturation; all 65536 half floats, the extended-range table, every base format; the glyph rectangle from the six words
(missing, empty, outside, cut, hot spot outside); the cursor off each edge, far away, partly on; 600 random scenes of composed rows and
damage rectangles against a per-pixel reference (every base format, narrow bases, no base, cursor sub-rectangles); the layer rules;
the slot, merges, the completion rule in each mode and the refresh abort; the panel plans in copy and flip mode; the refresh ticks
and policies; the fence verdict (a frame or a refresh never drawn before its fence passed); and a
simulation of WindowServer (two or three framebuffers, the least recently used free one drawn, a GPU that finishes after the swap, a
moving, hiding, image-changing cursor crossing the panel's edges), the family (queue, current swap, completion handing surfaces back),
the VBL timer, the fences and the copy thread (20 ms frames, 0.5 ms cursor rectangles, refresh copies that a swap cuts short after
the rows they got to). With `defer=1` and `=2`, with either refresh policy, no copy ever reads a surface while WindowServer draws it,
none reads a frame the GPU is drawing, with `=2` no swap completes before its job, and the panel equals the reference composition at
every idle moment and at the end; with `defer=0` (before) the same workload with two framebuffers tears (8 torn reads in the first
seed): the race of 2026-11-11 reproduced. A slow GPU (frames of 30-90 ms against a 50 ms guard) leaves jobs undrawn, the ticks retry,
no frame in progress is ever read, and the finished frame ends on the panel. Flip mode never leaves a flipped frame on the panel while a
cursor is on it. In every mode the family's queue never stalls (a swap queued with none current); with `=2` and in flip mode swaps
queue behind the one that waits (hundreds of times a run: queue6's climbing `ticks stalled` reproduced and told apart), with `=0` never.
Damage (§5c): the region's decoding (bit, sane words, clipping), the audit points (never in an excluded rectangle), the jobs' damage
and its merges, the plans (first frame, flips, the cursor moved or not, a refresh's box, nothing to draw), the idle tick's rule; and the
simulation with a scene WindowServer changes in parts and names in each swap: with damage copies the panel equals the reference at
every idle moment and at the end in copy and flip mode, frames cost about a sixth of the pixels of whole copies, never a read of a
frame in progress; a region that leaves a quarter of each change out trips the audit once (damage off) and the run still ends right; a
slow GPU's frames (fence waits that gave up) are never composed from their damage; a family that drops queued frames leaves no
change out with the swap numbers' gap rule (without it the audit trips: the rule is what keeps damage on).

**The next attended run** (the desktop run of gpu-userspace.md, "The next desktop run (2026-11-12)": no argument of this
section is needed, all is default):

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 \
PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 piano-keyboard=2 piano-keyboard-gestures=1 piano-backlight=2 piano-backlight-keys=1 exec-log=1 stderr-log=1 piano-gpu-hang-ms=10000" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-attend5 && cp -R out/ram out/ram-attend5
tooling/native/native-loop.sh out/ram-attend5/boot-piano-macos-ram-A-bundled.img
```

What the owner should see: the pointer at the login screen (an arrow over the wallpaper; it follows the cover's touchpad and
the click lands under its tip, so the password field can be clicked); typing the password without the screen flickering and
without white bands; the login transition without a garbled phase (a frame the GPU has not finished stays off the panel, so a
slow frame shows as a short pause, not as bands). The console: `composition: ...` once, `layer 1: 128x128 'BGRA' at (X, Y) ...:
the cursor, blended ...`, `cursor: surface 128x128, glyph ..., hot spot (HX, HY) ...` (record the hot spot and whether clicks
land under the tip), in each 10 s block `cursor: N updates ... mean N us` (expected well under 1 ms), `N swaps completed once the
copy thread was done ..., mean N us` (about one copy, ~20-40 ms), the fence line's `0 gave up after 1000 ms`, and `jobs left undrawn` only
if the GPU stalled. If the pointer is off by a fixed offset, its hot spot is the likely amount (risk 9); drawn only in part:
`native-gop-display-cursor=2`; the desktop at about 10 frames a second: `native-gop-display-defer=1`, then `=0` (risk 10), each
added to `PIANO_EXTRA_ARGS`.

## 5b. The panel before WindowServer's first frame: the bluish verbose boot (2026-11-12)

**What was seen.** The owner, at the tablet, during a `-v` boot (run `chg-l1`, `logs/usb-console/20261112-092748`): the scrolling
kernel text is correctly landscape, but the background is clearly bluish instead of black, with horizontal and vertical lines. The
Mac's webcam at 09:29:31, about 80 s after XNU started, shows the same thing: the text in the left part of the panel, the rest dark
blue, and fine vertical stripes over the whole width the long log lines once reached. Its log puts that frame between
`framebuffer cleared` (09:28:23, 12 s after XNU started) and WindowServer's `first frame` (09:30:22). Where the blue starts, from
the webcam every 2 s through the next `-v` run (`au3`, `20261112-115443`): ABL's FASTBOOT on black (11:54:46), the UEFI logo on
black with DarwinBoot's text at the top left (11:54:58), the UniXNU menu on near-black (11:55:06), XNU's verbose text white on
**black** (11:55:08, 11:55:10), the same console on **blue** with the lattice of lines from 11:55:12 on, until the login window
(11:57:57; `first frame` 11:57:19). The USB console's first burst (its lines arrive from 11:55:18) has `NativeGopDisplay: start`
and `framebuffer cleared` as its lines 105-108: the one write to the whole panel in that window is the driver's fill. Non-verbose
runs show the same fill without text: `desk-diag` (`20261112-093853`, every 15 s): dark at 09:39:37, the whole panel a uniform
dark blue at 09:39:56 and 09:40:10, dark again at 09:40:27 (WindowServer's first frame, `thumb frame 1 ... mean #000000`), then
the login window; `gfx-ctl` (10:54, every 2 s): the UEFI logo on black, then 40 s of uniform blue with only XNU's small progress
mark at the bottom centre (drawn over the fill), black, the login window. The login window's frame data is neutral grey
(`desk-diag`'s `thumb frame 189 ... mean #909090`, the lock screen's `#a6a5a5` in `chg-l1`), so nothing tints WindowServer's frames:
the light boxes behind the clock and the avatar are WindowServer's own drawing ([gpu-userspace.md](gpu-userspace.md), the login
window's materials), not the display path. No one logged in during these runs, so the desktop was not seen; its frames take
the same copy (inference: no tint and no lines there either, since the fill is gone at WindowServer's first frame).

**The cause (evidence).** `start()` filled the whole boot framebuffer with `0xff203050` (R 0x20, G 0x30, B 0x50: dark blue-grey),
a bring-up aid that showed the mapping reaches the panel, while the boot console keeps drawing until WindowServer's first frame
(risk 8). XNU's text console (`osfmk/console/video_console.c` of the k27 tree) clears the panel to black once, when it starts
(`gc_enable`: `vc_clear_screen`), and from then on writes only what changes. A new character is painted whole, but a line feed on
the last row repaints only the cells whose character changed (`gc_scroll_up` compares its character buffer row by row), and in
those only the pixels where the new glyph differs from the old one (`vc_paint_char_32`, `val != *theCharPrevious`). So the fill
stays wherever no glyph pixel ever changed (all of the panel right of the text, and the blank part of every glyph cell), and every
stroke that scrolls away writes a black pixel into it. Glyphs share their stems and bars, so those black pixels line up into
vertical lines every 8 pixels and horizontal lines every 16: the lines the owner saw. Replaying the `chg-l1` console log through
these rules on a 3200x2136 buffer reproduces the photo (dark blue, text, a lattice of fine black lines over the columns the long
lines reached); without the fill the same replay is white text on black. Non-verbose boots had no lines, only the blue screen
between the driver's start and WindowServer's first frame (under a minute in `desk-diag`; `chg-l1`'s text phase on blue lasted two).

Ruled out on the way: the pixel format and stride (SimpleFbDxe reports `PixelBlueGreenRedReserved8BitPerColor` with
`PixelsPerScanLine` = 3200, DarwinBoot accepts only that format and passes `row 12800 depth 32 display 1`, XNU's
`v_pixelFormat` is `BBBBBBBBGGGGGGGGRRRRRRRR`, and the console's black cells are black on the panel); a DPU layer or border colour
(no image of these runs set a `piano-dpu*` argument, so no DPU register is written); the UniXNU menu (its background is `#0B0C0F`,
and the text console clears the panel at its start anyway); DarwinBoot (console text and a green bar over the top 1/16 before XNU,
no blue).

**The fix** (`GopCompose.h` `startPlan`, host-tested): with XNU's text console (`-v`, `vc-text`, or a boot framebuffer without a
graphics mode: `PE_create_console`'s own rule, `textConsole`), `start()` leaves the framebuffer as the console drew it (log line
`framebuffer left to the boot console's text (-v) until WindowServer's first frame`). Otherwise it clears it to black
(`framebuffer cleared to black`): the graphics boot then goes from DarwinBoot's last picture to black to the login window, with no
blue phase. A black fill under `-v` would be wrong too: it erases the text on the screen, and the console, which redraws only what
changes, leaves strokes missing until their cells change. `native-gop-display-fill=0xRRGGBB` paints a colour on purpose (`0x203050`
for the old check that the mapping reaches the panel); `native-gop-display-bars=1` still wins over everything. The host tests
(`testStartFill`) check the rule's table and run a model of the console's painting rules (synthetic font, twenty screens of log):
the kept framebuffer equals the console's text at every point; the old fill leaves about 60% of the panel blue with about 30% black
stroke pixels (the bug, reproduced); a black fill leaves missing strokes just after it.

**To verify** (webcam, nothing else needed): a `-v` image with this driver shows white text on black during the whole text phase
(no blue, no lines) and then the login window; the console has `framebuffer left to the boot console's text (-v) ...` in place of
`framebuffer cleared`. A `PIANO_FAST_BOOT=1` image (no `-v`) shows no blue screen before the login; its line is
`framebuffer cleared to black`. The two images of 2026-11-12 (`gop-v`, `gop-quiet`; the A830 seed of `out/turnip-a830/stage`):

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 \
PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-power=1" tooling/k27/build-native-image.sh   # gop-v
PIANO_FAST_BOOT=1 PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 \
PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-power=1" tooling/k27/build-native-image.sh   # gop-quiet
```

## 5c. Damage copies and the idle tick (2026-11-12 evening)

**What was measured.** In the desk-dev runs of 2026-11-12 (logged in, the desktop still, the still wallpaper) `top` over ssh had
kernel_task at 38-60 % of a core. NativeGopDisplay's 10 s lines account for it: every frame was composed whole, and WindowServer
swapped 10-20 frames a second with nothing visibly moving. `logs/usb-console/20261112-185044`: 99-212 copies a block at a mean of
21.6-28.9 ms (read 17-18 ms of it: uncached loads of the 27 MB surface), 21-61 % of a core in copies alone; `20261112-204330`: about
71 a block at 21.8 ms (15 %), 7-9 frames a second. Plus 60 VBL ticks a second while the display is on.

**The ABI fact** (corrects risk 3 below, which said nothing in this ABI carries a dirty region). The family keeps the client's dirty
region in the swap request: `IOMobileFramebufferLegacy::swap_submit(IOMFBSwapRec *, ...)` copies 16 bytes of the record (+664) to the
request's +417 and the low bit of rec +716 to +552, and `getCurrentDirtyRegion_gated()` hands +417 out when that bit is set (kc27.bin,
read with the k27 tree's `scripts/kc-disasm.py`, as the earlier offsets; `kSwapDirtyRegion` in the source has the addresses). The 16
bytes are an `IOMFBRect`, the type of the layers' rectangles beside it (source +17 + 16 i, destination +81 + 16 i; layer 1's
destination is the cursor's origin +97 that AppleParavirtDisplay passes as ints): x, y, width, height. Taken as panel pixels of what
differs from the frame swapped before (a panel's partial update). Whether macOS 27's WindowServer fills it for this display, and in
which units, is what the first run's `dirty region of swap N` lines say; the audit below guards the meaning.

**The design** (`GopCompose.h`, host-tested; `NativeGopDisplay.cpp`):
- `program_hardware_gated` reads the region with each new frame (`dirtyRegion`: only with the bit, words past 2^16, a float or a flag
  word, are no region; clipped to the panel; an empty one means nothing of layer 0 changed) and logs the first ones with layer 0's own
  rectangles.
- A frame's job carries its damage, or needs the whole panel (no region, layer 0 off, damage off). Jobs merged in the copy thread's
  slot keep the union: the frames merged were never drawn.
- A swap that never reaches the driver takes its change along: the family drops queued swaps in `clean_queue_gated`
  (`dropObsoleteSwaps_gated` aborts swaps marked droppable when presentation times say so; no-op, aborted and dummy swaps), the driver
  drops those with drop reasons, and a cancelled swap never comes. The family numbers the swaps it starts (+980, one after the other,
  cursor swaps included), so a programmed swap whose number does not follow the last one makes the next frame whole (`SwapSequence`;
  line `damage: swap N does not follow the last one programmed (N such gaps): its frame is composed whole`). A cancelled swap's gap
  only costs a whole composition. Also whole: the first frame after layer 0 was off (the `0x5` swap before display sleep leaves the
  panel black, not the frame the region is about), and a frame whose surface has another size, format or row length than the one
  before (a display mode change; `damage: swap N's frame is a WxH surface of another shape ...`).
- The copy thread composes a frame from its damage only when damage is on and no audit failed, the frame's GPU fence covered it (a frame
  without fences, or whose wait gave up, is composed whole with its refresh copies, as before), the boot framebuffer is on the panel
  and holds the composition (not the first frame, not after a flip or an undrawn frame), and the whole composition is not due
  (`native-gop-display-damage-full`, every 10 s while frames come). The plan is the frame's damage plus, when the cursor moved or
  changed, its old and new rectangles (an unchanged cursor stays drawn; where the damage meets it the row blends it again). A frame
  with an empty region draws nothing. The last refresh (tick 30) of a covered frame recomposes the box of what was drawn since the last
  whole composition.
- The audit: after each damage frame 32 panel pixels outside the plan's rectangles and the cursor's (a small generator, other points
  each time) are read from the new frame, converted as the composition does, and compared with the boot framebuffer (one uncached load
  each way, ~20 us). One that differs means the region left a change out: damage goes off for the boot, the whole panel is composed at
  once, and the line `damage: a frame's dirty region ... left out a change: panel (X, Y) showed #..., the frame has #...` says where.
  The periodic whole composition mends what a region misses between audits within 10 s.
- The VBL tick stops while nothing moves (`native-gop-display-vbl=2`, flip mode's rule: no refresh counting down, no undrawn frame,
  the queue empty or behind a waiting swap). Nothing depends on it: the family calls `swap_begin_gated` when a swap becomes ready
  (`swap_queue_finalize_gated` calls `on_swap_queued`, then `swap_begin_gated`), a deferred completion calls it, so does the power-on.
  The 10 s lines are timed by the clock now (they counted calls) and say how long their period was.
- A surface's memory is prepared once, when it is mapped, and completed when its map is dropped (before: around every job, the ~300 us
  `prepare` of each copy, most of a small damage copy's cost).

**What it costs, expected** (inference from the measured rates, not measured yet): a damage frame reads only its region (uncached at
~1.6 GB/s: a 400x40 clock or menu bar item, 64 KB, ~40 us; a 128x128 cursor box 64 KB) plus the audit's ~20 us; the 10-20 frames a
second of the still desktop then cost well under 1 % of a core instead of 15-60 %, if those frames' regions are small. A frame whose
region is the whole panel (a video wallpaper, a full-screen animation, scrolling) costs what it did: flips are the answer there (dpu.md
§4.2). The whole composition every 10 s is ~22 ms in 10 s (0.2 %). With the tick stopped the display adds no wakeups while nothing
moves.

**Console lines** (in the 10 s block, besides §5's):
```
NativeGopDisplay: damage: a fence-covered frame whose swap names its dirty region recomposes only that region ... (once, at start)
NativeGopDisplay: dirty region of swap N: valid 1 words X Y W H -> rect X,Y WxH; layer 0 source 0,0 3200x2136 dest 0,0 3200x2136   (the first 12)
NativeGopDisplay: period 10016 ms: N VBL ticks, N times the tick stopped while nothing moved
NativeGopDisplay: damage: N of N frames from their dirty regions, mean P% of the panel, N us mean, N us max (N with nothing of the
                  frame to draw, N refreshes of what was drawn); whole: N without a region, N not fence-covered, N periodic, N other
                  (first, after a flip or an undrawn frame, damage off); N of N new frames named a region; audit N points, 0 differed
```
Reading them: `valid 0` in every `dirty region` line and `damage: none of WindowServer's first 100 frames named a dirty region`
mean this WindowServer does not send one: every frame is whole as before (the tick still stops). `words` that look like 1600x1068
coordinates (points, not pixels) trip the audit at once; the line names the point. `whole: N not fence-covered` large means the GPU's
fence wait gives up (gpu.md). `copies mean` in the old line now counts only whole compositions.

**The image** (2026-11-12, desk-dev's arguments; built from this worktree's KC; `piano-wifi=6 piano-wifi-iova=1` dropped, nothing of
this needs them): see the commit's report for the path and digest. The owner logs in, leaves the desktop still for two minutes, moves
the pointer, types in a text field, drags a window, then over ssh:
```sh
top -l 3 -s 5 -n 8 -o cpu -stats pid,command,cpu,time   # kernel_task, WindowServer
```
and the console's `damage:` and `period` lines. A/B: the same image with `DESK_EXTRA="native-gop-display-damage=0"` is the behaviour
before (every frame whole, the tick while on). Proof: kernel_task's %CPU on the still desktop against the 38-60 % of the desk-dev runs,
the `damage:` line's frames from their regions and their mean area, the `period` line's ticks near 0 while still.

## 6. Risks

1. **WindowServer needs a Metal device. Natively there is none, and this blocks the desktop, not the display.** In the
   VM, a display without Metal meant WindowServer aborting every ~30 s ("No suitable Metal devices present after 30
   seconds", the VM-era GPU notes). Natively, with the VM-era GPU kext and no display, the discovery works but ends the same
   way: WindowServer exits after its opens and is relaunched, 6 times in 240 s. Without it WindowServer stays up, but there
   was no display in that run either. That kext's `AGXAccelerator` is found and the plugin opens it, but the opens cannot
   become a device:
   - `0xe00002d5` is `kIOReturnBusy` from `native_adreno_new_user_client`, at `if(!connection->mount(kernel))` in its
     NativeAdreno 805c7e4 sources (`NativeAdrenoPublish.cpp:703`). `NativeAdrenoMaxClients` is 3 (:112), and slot 0 is kept
     for the process named `backboardd`, the iOS render server (:231). So WindowServer can only get slots 1 and 2. Its first
     two type-0x4147 connections hold them, and the third open finds no slot. The per-name cap (8 opens) was not reached.
   - A third slot would not help. The type-0x4147 core sits on that kext's never-attached NativeAdrenoVm, Ring and Timer,
     so every map or submit answers NotReady or Unsupported. Its `gDeviceInfo` is all zeros.
   - Type 0x4149 (virtgpu) opens with 0, but every 0x72xx call then returns `kIOReturnNotReady`: its virtio-gpu transport
     only starts from `/arm-io/virtio-gpu`.
   - What WindowServer needs is an MTLDevice from the plugin that can allocate and render. There are three options:
     (a) the real A830 driver ([gpu.md](gpu.md), M5);
     (b) a software Vulkan device under metal2vulkan in place of Turnip, for example Mesa's lavapipe. This is user-space
     work: an arm64e build, LLVM, and JIT in WindowServer under AMFI;
     (c) a plugin device without an accelerator port, per the plugin's own note (`overlay/metal/NativeAdrenoMetalPlugin.mm`):
     SkyLight then composites in software (CompositorSW, `WSGetDefaultMetalAccelerator`). This is the path being taken:
     `package/NativeSoftGpu` + `package/NativeSoftMetal`, **[soft-metal.md](soft-metal.md)**, which has the evidence, the boot
     arguments and the test recipe. Measured 2026-11-11: WindowServer opened this display (`display on`) and took the device,
     then aborted with no swap submitted; the plugin now answers every device selector and reports the abort.
   No kernel change in this package addresses this.
2. **'RGhA' frames.** The native ADT keeps `vmm-present = 1`, so Core Animation keeps a half-float framebuffer: 54.7 MB a
   frame, converted per pixel. The periodic line's `convert` time shows the cost. `vmm-present = 0` gives 'BGRA' (as in
   the VM) but changes MobileGestalt's IsVirtualDevice.
3. **CPU cost and tearing.** A 3200x2136 BGRA copy is 27 MB. Nothing syncs to the panel's scan (no vblank, 120 Hz
   panel vs a 60 Hz timer), so motion can tear. Measured on the tablet (2026-11-11 runs, A830 path, BGRA): a copy takes
   ~39 ms, of which ~34 ms read the surface (~0.8 GB/s: single uncached loads), ~1.4 ms write the framebuffer (write-combined)
   and ~2.5 ms prepare/map. Each swap is followed by up to six refresh copies (ticks 1, 2, 4, 8, 16, 30), so even a blinking
   text cursor (about two swaps a second) can cost 12-14 copies a second, roughly half a CPU core. Evaluation (2026-11-11), for battery life:
   - *Damage regions:* (2026-11-11) "nothing in the IOMFB ABI this kext uses carries a dirty region" was wrong: the swap request
     has WindowServer's dirty region at +417 (§5c, 2026-11-12, damage copies on by default). Comparing against the previous frame per
     tile would still need the whole source read, which is the cost; the region avoids the read.
   - *Zero-copy scanout* (the DPU's source address at the swap's surface, `display.md` §4 "Direct flip"): needs the DPU pipe
     readout (M2b, not run), the display SMMU stream's context under Gunyah (unknown) and page tables for surfaces that are not
     physically contiguous. The facts are not solid: not done. Design and the read-only survey that settles the facts (B1a,
     `piano-dpu=1`): [dpu.md](dpu.md) §4.2.
   - *What is done, opt-in (`native-gop-display-copy`):* bit 0 drops the refresh copies a GPU fence already covers (the fence
     wait guarantees the GPU finished the frame before the copy read it; the last refresh, tick 30, stays as a safety net):
     up to five of the seven copies per swap. Bit 1 reads through a cacheable mapping after a by-VA clean+invalidate (DC CIVAC)
     of exactly the rows read: expected several times faster reads, at the cost of the invalidation pass, measured by the
     `copy mode ...` line (`cache invalidations mean N us`) against the read time of the periodic line. Test both on the tablet
     before any default changes (`PIANO_EXTRA_ARGS="... native-gop-display-copy=1"`, then `=3`; compare `copies mean ... read
     ...` and the `copy mode` line with a run without it, and look for stale tiles on the panel with `=3`).
   - *Since 2026-11-12, default:* bit 0's rule (`native-gop-display-refresh=1`; the 10 s block's `N refresh copies not needed`
     line counts what it saves), and a pointer move costs only its two rectangles (§5a; the `cursor: N updates ... mean N us`
     line), not a frame copy.
   - Left (until 2026-11-12): the 60 Hz VBL timer ran while nothing was shown (60 wakeups a second at idle); since §5c it stops while
     nothing moves (`native-gop-display-vbl=2`).
4. **The display is not `AppleParavirtDisplay`.** WindowServer's paravirt handling (`SLCADisplay::read_pv_preferences`,
   naming the display by `IOMFBUUID`) does not apply to it. The display UUID is then WindowServer's own, kept in the Data
   volume, and a touch driver cannot name the display by `IOMFBUUID` the way the VM-era HID kext did.
5. **The nub** (resolved 2026-11-11): NativeGopDisplay carries its own `AppleParavirtGPU` class and personality on the ADT
   node, so the native KC needs no other display kext.
6. **Framebuffer mapping.** The splash region lies outside XNU's DRAM window (`memory@8c0000000`). It is mapped as I/O,
   write-combined, as the console maps it. The base comes from `PE_state.video`. The ADT's `framebuffer-*` values only
   cross-check it, or stand in when there is no console info.
7. **No power control.** "display off" stops nothing on the panel. There is no DPMS (display.md, later); with `piano-backlight=2` the
   display power goes to PianoBacklight, which turns the backlight off and on (backlight.md); with `piano-dpu-panel=1` also to
   PianoDpu, which puts the panel to sleep and stops the DPU's timing engines (dpu.md §4.5, not run yet).
8. The boot console keeps drawing until WindowServer's first frame (`PE_initialize_console(kPEDisableScreen)`). Since 2026-11-12
   nothing is painted under a verbose boot's console (§5b).
9. **The cursor's place** (§5a). The origin words come from AppleParavirtDisplay's code, and their meaning (where the surface's pixel
   (0, 0) goes) from the arithmetic there (hot spot + words = the host's hot-spot position). Should the pointer be drawn off from
   where clicks land by its hot spot, the `cursor: ... hot spot (HX, HY) ...` line gives the offset to correct; should it be drawn
   only in part or with a frame of garbage, `native-gop-display-cursor=2` draws the whole surface. Panel pixels are assumed (the
   cursor surface is 128x128 at the 2x scale, and the swap carries no scale for it).
10. **Deferred completions.** A swap completes one copy (about 20 ms, plus its fence wait) after it is programmed. WindowServer's
    behaviour with such a swap (it asks `swap_wait` without blocking) has not been seen on the tablet; flip mode has always worked this
    way but has not run either. If the desktop drops to about 10 frames a second, `native-gop-display-defer=1` (waits only while a
    read is in the way) and then `=0` tell whether this is the cause (`=0` brings the race back). A pointer move waits behind a
    running frame copy (up to ~20 ms) and behind its fence wait (the newest GPU work at the swap, whoever submitted it).
11. **Layers 2 and 3** are not composed (no position is known). None was seen with a surface; one would be logged once
    (`layer N: ... not composed ...`).
12. **A GPU that hangs.** A frame is then held back for the hang guard (1000 ms) per swap, and the panel keeps the last finished
    frame until the GPU's recovery retires the fences; the pointer stops with it.

## 7. Files

- `package/NativeGopDisplay/{NativeGopDisplay.cpp,UPSTREAM,LICENSE}` (BSD-2-Clause-Patent; provenance in `UPSTREAM`)
- `package/NativeGopDisplay/GopCompose.h` (the composition and the swap pipeline, portable) and `tests/gop_host.cpp` (its host tests)
- `tooling/k27/kext/NativeGopDisplay.json`: personality `IOClass NativeGopDisplay`, `IOProviderClass AppleParavirtGPU`,
  `IOProbeScore 5000`; D6's second personality `NativeGopDisplayExternal` (its own `IOMatchCategory`, `NativeGopDisplayRole`
  "piano-dp-fake"; refused without `piano-dp-fake`); vtable check of all 483 IOMobileFramebufferLegacy slots
- `package/PianoDp/DpFake.h` (included): D6's arguments and plug schedule, host-tested in PianoDp's `tests/dp_host.cpp`
- `tooling/k27/build-native-gop-display.sh`
- `tooling/adt/make-piano-adt.py` (`--no-gop-display` leaves the node out), `configs/k27-gop-display.toml`
- `tooling/bootimg/build-ram-images.py`: `PIANO_EXTRA_ARGS`

## 8. Licence note

The VM-era display kext (`UPSTREAM`) and GopFramebuffer are BSD-2-Clause-Patent. Code was taken from the former only. No GPL
code, and no Linux code, was read into this package. The IOMFB declarations are generated from the collection's symbols
at build time, not copied. The composition (2026-11-12) is new code; the two layer-1 offsets and the extents getter were read
from AppleParavirtDisplay's code in the collection the same way as the earlier offsets (§5a).

### Layer contract and the cursor layer (pending tablet qualification)

QuartzCore 27.3 reads `IOMFBNumLayers.MaxNumLayers` once, in `CA::WindowServer::AppleDisplay::update_display_limits`, and only
as "greater than 1". That comparison sets the display's supports-detaching bit (`reset_supports_detaching`). Its users include
`IOMFBDisplay::set_cursor_surface` and `finish_update`, which give the pointer its own swap layer. With `MaxNumLayers=1` (since
17415d1a) WindowServer never sent a layer-1 swap (r4/r5 `plane_swaps=0`) and redrew the desktop for every pointer move. The
count is otherwise unused, so 2 behaves like an absent dictionary.

The built-in panel on 27.3 with flip mode, a cursor mode and the DMA4 cursor plane enabled at startup therefore publishes a
32-bit `MaxNumLayers=2`, and then `IOMFBRGBSupportsCursorOnSCLregionKey=true`. Both are published before the family registers
the service. Every other display publishes 1, as does a start that loses flip mode after the attributes. A publication failure
fails hardware start. Startup IOLog prints the count, and `gpuoom-plane1` stays in the same line.

With detaching on, CA picks the slots. Swap 1952 of 20261117-flash2242 cleared slot 0, put the fullscreen `&BGA` desktop on
slot 1 and `420v` video on slot 2. `GopLayerRoles.h` maps every swap back to roles before the pipeline sees it:

- Slot 0, when it holds a surface, is the desktop (layer 0). Otherwise the first slot holding a panel-sized RGB surface
  (`BGRA`, `&BGA`, `RGhA`, `b3a8`) is the desktop, composed whole.
- Slot 1 is the cursor only while it holds a `BGRA` glyph. Any other surface there (detached video) is not drawn.
- Slots 2 and 3 pass through and are not composited. Detached video in them is not shown.
- If the desktop moves to a slot that the swap did not touch, the last frame stays on the panel. Layer 0 turns off only when
  its slot is cleared and no slot holds a desktop.

Direct scanout judges the same role view: its slot masks, ready bits and sources name layer 0 and layer 1, so a detached
layout is composed instead of being refused and dropped. A desktop from another slot, or one with a detached video in slot 2
or 3, is never handed off directly. The tablet check pairs the registry
values with increasing `plane_moves` during pointer movement. It also needs a visible desktop and the video during fullscreen
playback.

## 9. Native still capture for the Showcase

`native-gop-display-shot=1` registers `machdep.native_gop_display_shot` once the internal display starts. Only effective UID 0
can read it. It is read-only and absent by default. The CLI reads the driver's scanout backing directly, so the path requires no
Screen Recording grant or changes to TCC or SIP.

The DPU records the address and stride once the hardware latches a flip. Under the flip lock, the readout takes a reference to
that window's IOSurface, prepared descriptor and any CPU alias as a unit. It drops the lock before copying, releases the
reference on return and checks for a presentation race. With the boot framebuffer selected, NativeGopDisplay reads its existing
GOP mapping. No readable backing gives `ENXIO`. A changing scanout gives `EBUSY` and the CLI retries a bounded number of times.
The binary sysctl reply is a version 1 header followed by 3200×2136 pixels. The header carries the FourCC of the pinned
IOSurface for a flip and `BGRA` for the GOP fallback. Copyout uses at most 64 KiB at a time and skips any row padding.
Capture reads the backing pixels before the DPU's colour-processing stages.

The Showcase uses `gop-shot` with its default format detection. `BGRA` and the linear plane 0 of `&BGA` both decode as
8-bit BGRA. CoreVideo's `CVPixelBuffer.h` defines `&BGA` as lossless 32BGRA, and the DPU flip path scans its plane 0 as
linear BGRA. Previous version 1 replies use the same FourCCs and decode with the updated CLI.

The CLI also accepts `l10r` (full-range little-endian ARGB2101010). It takes B from bits 0–9, G from 10–19 and R from
20–29, and rounds each code to 8 bits. The current DPU flip path admits only linear BGRA, so it produces `BGRA` and `&BGA`
replies. Both decoders write opaque sRGB PNGs. For diagnostics, pass `--bga8` or `--10bit` to the CLI or wrapper to override
the decoder while retaining the reported source FourCC. The CLI rejects unsupported FourCCs and malformed replies.

| Reference path | Native path | Comparison |
|---|---|---|
| Ubuntu v1.4.0 `device/boot/README.md:27` and Linux `arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano.dts:91`, firmware `simple-framebuffer` | `NativeGopDisplay.cpp`, `readFramebuffer` and `shotRead` | Same firmware backing and 8-bit B, G, R bytes. The fourth byte is ignored in the still. |
| Linux `drivers/gpu/drm/msm/disp/dpu1/dpu_plane.c:60` and `include/uapi/drm/drm_fourcc.h:180`, `ARGB8888` and `XRGB2101010` | `DpuFlip.h`, `checkSurface` and `flushTo`, and `DpuFlip.cpp`, `scanoutRead` | Linux KMS supports distinct format IDs. Native flip uses the existing BGRA pipe and reads back the pinned IOSurface at its latched SMMU address. |
| Android display `formats.json:420`, `RGBA_1010102` | `tooling/native/gop-shot/Pixels.h`, `gop_shot_rgbx` | Android's RGBA entry puts red in the low bits. CoreVideo's `l10r` puts blue there. |

### Build and capture

```sh
make -C tooling/native/gop-shot all test
tooling/native/gop-shot/capture-ssh.sh /path/to/gop-shot /path/to/tablet-still.png /path/to/mac-still.png
```

Stage `out/gop-shot/gop-shot` as an executable on the tablet using the RAM harness. Direct invocation on the tablet is
`sudo /path/to/gop-shot /path/to/tablet-still.png`. The Mac wrapper uses the harness's `/tmp/tsudo --raw`
(`GOP_SHOT_TSUDO` can name a different harness installation), then fetches and verifies the file with
`tooling/persist/fetch-chunks.py`. Choose fresh output paths in private directories on both systems. The files have mode
`0600`, and both programs refuse to overwrite an existing destination. The wrapper leaves the requested tablet PNG in
place. Capture output reports the source and layout. Transfer output reports sizes and digests.

### RAM-boot read list

1. Use a volatile Data boot with the regular DPU flip profile and add `native-gop-display-shot=1`,
   `native-gop-display-flip-lossless=1`, `native-gop-display-cursor=0` and `native-gop-display-thumb=0`. Confirm
   `piano-dpu=2 piano-dpu-flip=4` and a `PianoDpu` latch on the internal panel. On a control boot with the switch absent,
   root should receive the CLI's “shot sysctl absent” error. On the enabled boot the unprivileged CLI should report
   “root required”. Both refusals should leave the requested path absent.
2. After the graphical session settles, show this local test page in browser fullscreen at 100% zoom with neutral SDR settings.
   Keep the page still and wait for fullscreen controls to disappear.

   ```html
   <!doctype html>
   <meta name="color-scheme" content="light">
   <style>
   body { margin: 0; display: grid; width: 100vw; height: 100vh;
          grid-template: 1fr 1fr / 1fr 1fr; }
   </style>
   <div style="background:#e02030"></div><div style="background:#2060e0"></div>
   <div style="background:#10c040"></div><div style="background:#808080"></div>
   ```

3. Capture one still through the wrapper with no layout flag. Require `source=flip format=&BGA layout=8-bit` and all three
   transport digests to match.
   On the Mac, compare the four quadrant centers in the fetched PNG against the sRGB values. This example uses Pillow.

   ```sh
   python3 - /path/to/mac-still.png <<'PY'
   from PIL import Image
   import sys

   with Image.open(sys.argv[1]) as png:
       assert png.format == "PNG" and png.size == (3200, 2136)
       rgb = png.convert("RGB")
       for point, expected in {
           (800, 534): (224, 32, 48), (2400, 534): (32, 96, 224),
           (800, 1602): (16, 192, 64), (2400, 1602): (128, 128, 128),
       }.items():
           assert all(abs(a - b) <= 2 for a, b in zip(rgb.getpixel(point), expected)), point
   print("known still matches all four expected pixels")
   PY
   ```

   Record the reported format and layout alongside the four-color check. The Showcase uses the same default invocation.
