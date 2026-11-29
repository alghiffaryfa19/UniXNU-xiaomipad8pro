# Cameras (B11): PianoCamera, the level ladder

## Daily status (2026-11-27)

Installed **v13.1y12u** retains the **v13.1y12q** camera userland and daily **640×480 `420v` at 15 fps** profile. The
November 26 checks on **v13.1y12l** showed live front preview and the effects grid in Photo Booth. AVFoundation
recorded **10 s H.264 movies** from both the front **OV32D40** and rear **S5KJN1** using the QuickTime High preset
and software encoding. [Installed v13.1y12u](../results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) ·
[November 26 installed checks](../results-2026-11-26.md#install) · [Support status](../STATUS.md)

Both cameras are listed, and FaceTime has Camera and Microphone access. Hands-on FaceTime self-view and saving and
playing back a QuickTime New Movie Recording are pending. [Camera app check](../tools/cam-apps-check.md)

Iris H.264 encode **E1** is host-ready. The host check still needs to be recorded, and the self-test awaits
tablet qualification. [Hardware backlog, B10 and B11](../BACKLOG-hardware.md#2-backlog-b1b15) · [Iris video driver](video.md)

## Host audit of RAW10 geometry and teardown

The driver selects front 3264×1836 and rear 4080×3072. The daily app profile uses 640×480 `420v` at 15 fps. The other
register tables are available for host sizing and ISP tests. [Sensor tables](../../data/camera/README.md)

| Sensor mode | 16-byte-aligned stride | RAW payload | DMA allocation with guard | Fits current 16 MiB buffers |
|---|---:|---:|---:|---|
| Front OV32D40 3264×1836 | 4,080 B | 7,490,880 B | 8 MiB | Yes, selected |
| Front OV32D40 3264×2448 | 4,080 B | 9,987,840 B | 10 MiB | Yes, table only |
| Front OV32D40 6528×4896 | 8,160 B | 39,951,360 B | 40 MiB | No |
| Rear S5KJN1 4080×3072 | 5,104 B | 15,679,488 B | 16 MiB | Yes, selected |
| Rear S5KJN1 8160×6144 | 10,208 B | 62,717,952 B | 62 MiB | No |

The DMA allocation includes at least 256 KiB of guard and rounds up to 2 MiB. All five allocations fit the SMMU window's
512 MiB at IOVA `0x20000000`. The driver also checks the physical range against the write master's address width and the
SMMU's reported output width. Frame mode queues an address for each target and programs `FRAME_INCR` in 256-byte units.
Allocation and guard sizing use the full padded payload, including the front 3264×1836 mode's final 64 bytes past the last
full increment unit. The software ISP checks RAW10 grouping, row stride, input length, black level, scaling and both output
capacities before accessing buffers.

Live cancellation drains a submitted DMA target to completion before stopping. Teardown disables the write master and RDI,
sends sensor stream-off, then resets the CSIPHY and CSID before releasing the translation while the camera NoC is still
clocked. If the sensor's off table fails, the driver asserts the sensor reset line. An unconfirmed DMA stop or receiver reset
faults the stream and retains the DMA lease. A failed SMMU release also retains the lease. Sleep blocks new hardware work
and waits for the active sequence to unwind.

Host tests cover those paths and exercise the CMIO stream's malformed frame checks and overlapping start and stop callbacks.
Camera CI runs the provider with local CoreVideo buffers. The full provider runner also tests retained IOSurface samples
and movie files on a host with the corresponding macOS services. The default selector keeps existing real-camera preferences
during automatic login and checks QuickTime's own saved choice before AVFoundation history. Synthetic approval tests verify
malformed records and seed write ordering. Tablet timing and stock application behavior still require hardware verification.

### B11 offline switch and client teardown suite

Run the standalone ASan/UBSan test through the repository self-test runner.

```sh
python3 scripts/ci/self-tests.py --only package/PianoCamera/tests/cam_switch_privacy_host.cpp
```

The model uses the ABI 2 frame lifecycle and the driver’s front OV32D40 and rear S5KJN1 identities. It tests front-first
discovery, overlapping starts, and handoff only after the old receiver and write master quiesce and the SMMU release
completes. It uses the production SMMU, ISP layout, and output geometry helpers. The model exercises client loss with
a DMA write and a RAW reader in flight, independent retention of delivered frames, and reopening with fresh clients.
A simulated TLB sync failure keeps the DMA lease and excludes both sensors. The modeled privacy LED covers the powered
interval, including drain and unmap, and clears after clean power-down.

### CMIO and ISP host verification

The November 28 FaceTime and QuickTime audit traced both sensors from MIPI RAW10 through CSIPHY, CSID-lite0 and RDI0 to
the TFE-lite write master. The worker checks completion, invalidates the private DMA target's cache and copies complete
frames into a three-slot CPU ring at about 15 fps. ABI 2 leases the oldest ready slot from a read-only, per-connection
mapping. The provider validates the descriptor and extent, runs the software ISP, then releases the RAW lease before
handing the immutable source image to its output queue. The
output queue copies into independent CoreVideo buffers. A client can retain a delivered sample across stop and reopen.
[ABI 2](../../package/PianoCamera/PianoCameraABI.h) · [Provider](../../tooling/camera/extension/PianoCameraExtension.m)

The provider publishes two devices with stable IDs and a host-clock source stream each. The mirrored 27.3 CoreMediaIO
implementation starts the source on the first subscriber and stops it on the last subscriber's explicit stop or connection
loss. On disconnect it checks each stream's subscriptions and invokes the last subscriber's stop before the provider's
disconnect callback. The provider therefore uses CMIO's stream callbacks for app lifetime. One app leaving a shared stream
can leave the other app capturing. Loss of the provider's IOKit connection is a separate boundary.
[CoreMediaIO camera extension API](https://developer.apple.com/documentation/coremediaio/creating-a-camera-extension-with-core-media-i-o)

```sh
python3 scripts/ci/self-tests.py --only package/PianoCamera/
python3 scripts/ci/self-tests.py --only tooling/camera/ --only piano-cam-apps-check
bash tooling/camera/extension/tests/run-host.sh
```

| Area | Audit and host evidence |
|---|---|
| Front/rear handoff | One live session at a time: both sensors share the CSID/TFE path, the SMMU window, the DMA lease and the worker. A Start from another connection while a session runs (or its `LiveStop` callers are still leaving) ends that session the way `LiveStop` does, waits at most 4.5 s for its worker to finish the ordered stop and power-down, then starts: newest client wins, as an `AVCaptureSession` is interrupted when another client takes its device and Android's CameraService evicts an older conflicting client (`CameraLiveArbiter.h`). Chrome opens the new camera before it stops the old track, and the provider serializes every client call on one queue, so the old busy answer left the new camera dead (pad1 2026-12-01: five `abi2-start result=0xe00002d5`). The old connection's Wait and later calls answer `kIOReturnNotOpen`; the extension's reader then stops that stream through its terminal-error teardown. Busy remains for an ABI 1 capture, sleep, the unsafe latch, a second Start on one connection, a session that replaced the one waited for, and a teardown past the deadline. The completed status stays reserved until sleeping `LiveStop` calls copy it; the last one leaving wakes the waiting Start. Previously a competing start could replace the old token and status before its stop waiter reacquired the service lock. Tests cover front → rear → front, the busy path closing its connection, a late RAW lease returned before unmap, a fresh first sample after each reopen, and scripted and threaded handovers (`camera_live_handover_host.cpp`). |
| Client loss | XNU calls `clientClose` on IOKit client death. It cancels the matching owner and wakes the waiter while the worker retains its ring through teardown. On a terminal RAW wait or release error the extension now disables delivery and uses the normal teardown to cancel the timer, drain the reader, unmap and close. The previous reader could exit while the output repeated its last frame and retained the dead connection. Deferred cleanup is scoped to the failed run. Host tests inject both errors, hold the last sample across cleanup, and reopen the source. The switch model covers both last-client loss and a surviving same-camera client. |
| Formats and orientation | Native BGRA is 15 fps (front 816×459, rear 1020×768). Compatibility NV12 (`420v`) is 640×480 video range at 15–30 fps, with daily capture at 15 fps. The advertised formats and delivered buffers carry BT.709 primaries and an sRGB transfer function. `420v` adds the BT.709 matrix and now explicitly declares centered chroma to match its 2×2 average. Host tests check propagating attachments and format-description matching. The rear rotates 180° in pixels. The front preserves left/right, and no public device-facing property tells FaceTime how to mirror its self-view. Asymmetric RAW fixtures exercise both formats. |
| PTS and cadence | The ABI frame carries sensor SOF ticks. The provider timestamps each software-paced output, including repeats, from one `mach_absolute_time()` reading converted to Core Media PTS and CMIO host nanoseconds. Each ready image sample has the negotiated duration and an invalid decode timestamp. The test checks monotonic PTS across handoff, a fractional rate change, repeats and agreement with a synthetic 48 kHz timeline. A ceiling-only update leaves cadence continuous if the actual duration and format stay fixed. Source stall and active duration or format changes can signal a discontinuity. Sensor readout, ISP latency and real mic offset still need an A/V check. |
| Buffer bounds and DMA | Tests reject zero-length or short RAW, invalid geometry and map extents, wrong or duplicate leases and oversized ISP geometry. A writing or held ring slot cannot be recycled until its owner returns it. The SMMU fault model exercises an unconfirmed TLB sync with the write master off. The route faults, the DMA reservation stays busy and the front lease is refused. |

[Provider regression](../../tooling/camera/extension/tests/provider_host.m) ·
[ABI 2 ring](../../package/PianoCamera/CameraRing.h) ·
[Kernel model](../../package/PianoCamera/tests/camera_host.cpp) ·
[Switch and client-loss model](../../package/PianoCamera/tests/cam_switch_privacy_host.cpp) ·
[XNU client close](https://github.com/apple-oss-distributions/xnu/blob/main/iokit/Kernel/IOUserClient.cpp) ·
[CMIO sample clock](https://developer.apple.com/documentation/coremediaio/cmioextensionstream/send%28_%3Adiscontinuity%3Ahosttimeinnanoseconds%3A%29?language=objc) ·
[CoreVideo chroma center](https://developer.apple.com/documentation/corevideo/kcvimagebufferchromalocation_center) ·
[RAW10 and ISP analysis](camera-raw-isp.md)

All 12 camera driver and tooling self-test entries passed on arm64 macOS 27.2.1. The native regression builds use
`-Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all`. The full provider suite passed with
IOSurface buffers, retained `420v` samples and local movie fixtures. The movie probe accepted continuous H.264 and
refused short, HEVC, split, incomplete and missing recordings. Both arm64e PianoCamera objects built. The import check
against `kernel-k273-0077-opt-s0001-native.macho` found 381 kernel imports, five library imports and zero unresolved.
The privacy scan against `main` and the doc-link check passed.

The B11 host regression also checks exposure reset across front/rear starts after dark and bright saturation,
and live re-acquisition after converged → dark → bright scene steps. The [ISP contract suite](../../package/PianoCamera/tests/run-camera-host.sh)
checks stateless AWB limits, the p99 highlight boundary, short RAW rejection before output writes, and BT.709 video-range
conversion against independent equations. At an on-target mean, 5–25% saturation currently returns `steps` with unchanged
exposure. The characterization test records this exposure policy gap.

## Fix-image gate

**HOLD (OWNER-1037).** Host verification covers the kext and extension changes. App discovery, Photo Booth and the earlier
AVFoundation video-only recordings cover the installed build. Stock FaceTime self-view, QuickTime save and playback, real A/V
sync and physical teardown require a separately authorized 27.3 run with the rebuilt kext and extension. The extension's
signature and trust-cache entry must correspond to that image.

1. Open FaceTime and select **Front Camera** from **Video**. Check moving, nonblack, upright self-view with an
   asymmetric target, then select **Rear Camera** and switch back to front. Confirm each view updates and that
   mirroring matches the app's self-view behavior. Quit FaceTime after checking self-view. No call is needed.
   [FaceTime camera selection](https://support.apple.com/guide/facetime/fctm26739220/mac)
2. In QuickTime Player choose **File → New Movie Recording**. In the recording options select **High** and the
   built-in microphone. Switch **Front Camera → Rear Camera → Front Camera** and confirm moving preview after each
   selection. Record about ten seconds and clap in view near the beginning and end. Stop, save, reopen and play the file.
   Check upright motion video and audible claps that coincide with the pictured claps. Repeat the recording with **Rear Camera**.
   [QuickTime movie recording](https://support.apple.com/en-gb/guide/quicktime-player/qtp356b55534/mac)
3. Repeat the switch with both apps attached to one sensor. Verify that quitting or force-quitting one app leaves the other
   app's preview moving. End the last subscription during capture, verify the camera and privacy indicator turn off and
   check for a clean worker stop, intact DMA guard and no SMMU fault. With two apps requesting different sensors, verify
   that only one can stream at a time and that the other reopens after release. Restore the original selections.
   [App and teardown evidence](../tools/cam-apps-check.md)

## Historical camera bring-up

The notes below record early sensor, RAW capture, CoreMediaIO and app compatibility work and its test state at the time.

2026-11-19, compatibility output (host verified; tablet preview pending): index 1 now advertises and delivers
640×480 `420v` at 15–30 fps. The provider synchronously converts its complete BGRA working frame into BT.709 video-range
Y and interleaved CbCr planes, using each plane's reported stride, before sending the retained sample. Native index 0
remains BGRA. This removes the automatic BGRA-to-420v conversion from Photo Booth's input path. The earlier diagnostic
capture already had damaged luma before its Core Image replay; its chroma bars were intact. Retained provider frames 1
and 32 pass the diagnostic CPU plane, color-bar, counter and sweep checks on the host. Stock-app previews require the
new tablet test; distortion-effect graph compatibility remains a separate issue.

2026-11-18, stock applications: the baked-approval image delivered 77 valid front and 73 valid rear colour frames through the
AVFoundation client, with clean stops and no reported guard/SMMU fault. Photo Booth subsequently aborted during fish-eye effect
initialization: its CIKernel array was empty. Static tracing and a host reproduction identify the Metal frontend's omitted
additional compiler arguments. The same trace finds separate Photo Booth format gates: max frame rate at least 24 fps and a
normal-quality BGRA format at least 640×480. The original 15 fps modes and front's 459-line image miss those gates.

The combined fix selects the existing legacy CIKL backend and adds a 640×480 BGRA compatibility format with 15–30 fps
software-paced output. Physical sensor acquisition remains 15 fps; extra output frames repeat the latest source, with explicit counters and a
stale-source cutoff. Native modes remain available. The signed client has a discovery-only `--inventory` mode; its ordinary
capture still selects the first native mode. QuickTime's traced preview path adds no known source-rate/FourCC requirement.
A complete host Core Image replay also exposes missing Metal function return/argument reflection after source compilation.
The selected legacy path bypasses both missing contracts with the existing seed GPU; no GPU replacement is required.
The userland compatibility agent therefore selects Core Image's existing legacy CIKL metadata path for UID 501 through its
`com.apple.coreimage` preference suite and the GUI session environment before apps launch. This affects custom CIKL kernels in that user's apps; it leaves ordinary Metal rendering
available. The helper saves the prior typed preference and GUI environment value and restores them with `piano-coreimage-compat --remove`. The normal
Metal CIKL path can return when the frontend supplies full function reflection. No Apple app binary or resource is modified.
Actual stock-app preview, switching and recording are still unqualified; the combined test runs QuickTime first, polls app
processes and windows, then tests Photo Booth independently and retains user/system crash reports from each phase.

2026-11-18, avf5: the early reservation worked on the tablet. The live front path published its first RAW frame and completed
151 hardware frames in 5.49 seconds. After cancellation, the final guard check failed at step 331. The tablet reset before
the fault registers, completed teardown, rear capture or AVFoundation PNGs were captured. The guard write and reset causes
remain open.

The host-tested live path requires a translating buffer-plus-guard aperture, drains an outstanding frame on cancellation,
and immediately disables the write master when it detects guard damage or a translation fault. It retains unsafe DMA,
tables and clocks and refuses further hardware starts. With `piano-camera-live-diagnostics=1`, the first front request
captures 30 private frames and must return its DMA lease cleanly before the same request starts sending frames to the app.
The context bank must read back in terminate mode with fault reporting. The worker polls context faults, including during
stop, and logs write-master and RDI0 registers for the first 20 completions of each stream. Tablet measurements are pending.

Earlier on 2026-11-18: the B-TC CoreMediaIO extension, Camera consent and AVFoundation discovery passed on 27.3; its pattern stream delivered
31 valid moving frames. After correcting the CPU ring's alignment, `cmio-real-avf4` reached both chip IDs and the hardware worker's
step 307. Both late private DMA allocations failed: VM found no contiguous 8/16 MiB run. No real frame reached AVFoundation.
Level 5 now reserves the largest private DMA buffer and table pages on the early camera thread, then reuses bounded sensor views
after safe teardown. Its physical alignment, SMMU geometry and guards are unchanged; an unsafe stop retains the lease. Completed
steps log register readbacks, with bounded first-frame/timeout status snapshots. Reservation efficacy and real app frames remain
unverified on the tablet. The CPU ring and ABI1 copy buffer retain runtime page alignment.

Status, 2026-11-13: **both sensors' first RAW10 frames on the tablet** (cplan, §8.4: the rear's colour bars exact at 4080x3072,
30 fps through our SMMU window; the front's 3264x1836 frames; every power-down complete), the scenes still black (fixed since: the
exposure loop, §4.3 "After cplan"; image `cae`); level 2 takes level 3's path for either sensor (§4.2 "After c2fx"). Earlier,
2026-11-12 (evening): **levels 1-3 built and host-tested** (`package/PianoCamera`, in the kext list, inert without
`piano-camera`). On the tablet (§8.4): level 1 passed (c1); level 2 read the **rear's chip ID 0x38e1** over CCI0 at 19.2 and 24 MHz
with a clean power-down (c2r, c2r24); the **front failed at its MCLK4** (c2f), fixed since (§4.2 "After c2f"); level 3 (c3rp, c3r)
ran the whole rear path to stream-on and, by its timing, two frames, then **aborted in its power-down** at the SMMU window's release
(an S2CR value the hypervisor-mediated SMMU refuses; the report, printed only after the power-down, was lost): fixed since (§4.3
"After c3"), the next images in §8.1. Levels 4-5 designed (§4.4-4.5). The sensors' register tables and the CSIPHY's lane table are in the repository as data (`data/camera`,
§11); the multimedia votes are shared with PianoVideo (`package/include/PianoMmVotes.h`, §4.3.1). Backlog item B11
(`../BACKLOG-hardware.md`). Template: `README.md`.

### 1. Purpose and gate

Ubuntu v0.3.0 brought both cameras up (rear S5KJN1SQ03, fixed focus; front OV32D40), v0.10.0 fixed auto-exposure; its daemon
publishes 1920×1440 NV12 at 30 fps to every app through v4l2loopback, and takes photos with the rear torch. Natively: FaceTime,
Photo Booth, QuickTime and browsers should see "Rear Camera" and "Front Camera". No login milestone depends on it; the owner made it
a high priority on 2026-11-12. Every level is inert below its boot argument `piano-camera=N`.

### 2. Hardware facts

Sources: the boot DT ("DT", `out/inputs/piano-boot.dtb`); the Ubuntu piano kernel piano/dev 7f8d6bed (GPL, facts only; fetched
with pinned hashes by `tooling/camera/fetch-ubuntu-camera-sources.sh`): `sm8750-xiaomi-piano-camera.dtsi` ("KDTS"), `camss*.c`,
`s5kjn1.c`, `ov32d40.c`, `i2c-qcom-cci.c`, `camcc-sm8750.c`, `cambistmclkcc-sm8750.c`, `gcc-sm8750.c`, `clk-alpha-pll.c`, `gdsc.c`,
`pinctrl-sm8750.c` ("msm"); the Ubuntu device repo `device/camera` (MIT, behaviour). `package/PianoCamera/CameraHw.h` has the same
facts as code, each with its source.

| Item | Value | Source | State |
|---|---|---|---|
| CAMSS | `isp@ad27000`: CSID0/1/2 `ad27000/ad2a000/ad2d000` (0x2b00), CSID-lite0/1 `ad6d000/ad72000` (0xa00), CSIPHY0..5 `ada9000` + 0x2000·n, TFE0/1/2 `ac86000/ac96000/aca6000` (0x10000), TFE-lite0/1 `ad6e000/ad73000` (0x3000); SPIs CSID0 601, CSID1 603, CSID-lite0 605, CSIPHY1 478, CSIPHY4 122, TFE0 433, TFE-lite0 606 (edge); HW_VERSION at +0 of CSID and TFE (31:28 generation, 27:16 revision, 15:0 step) | DT, msm | verified (source); values: needs-boot (L1) |
| Clock controllers | CAMCC `ade0000` (0x20000; domains MMCX + MXC at low_svs; GCC's camera AHB `0x26004`), cambistmclkcc `1760000` (0x6000; MMCX + MX; GCC `0xa0004`). Linux keeps GCC `0x26004`, `0x26034` (camera XO), `0xa0004` on from GCC's probe (CLK_ENABLE only), and CAMCC's DRV AHB/XO, GDSC clock and sleep clock (`0x113c4/0x113c0/0x1137c/0x11398`) on from CAMCC's. **At XNU (c1)**: GCC `0x26004` = 0x88000002, `0x26034` = 0x88000000, `0xa0004` = 0x88000002: all three off (CLK_ENABLE clear), both AHBs with HW_CTL (hardware gating: CLK_OFF reads set while idle even when enabled, as the display's 0x88000003); HF/SF AXI 0x8a200000 off; neither controller readable at level 1 | DT, msm; tablet | verified (source); GCC state verified (c1); CAMCC/MCLK-CC: needs-boot (L2) |
| GDSCs | TITAN_TOP `+0x1134c` (parent of all; CFG completion bits, RETAIN_FF), TFE0/1/2 `+0x11004/0x11084/0x110ec`; Linux's set-up: wait values 2/8/2, HW control and SW override off; on: un-collapse, POWER_UP_COMPLETE within 2 ms, 1 µs, RETAIN_FF | msm (`gdsc.c`) | verified (source) |
| CAMCC PLL0 | Taycan ELU, 19.2 MHz × 62.5 = 1200 MHz (L 0x3e, alpha 0x8000); even /2 = 600, odd /3 = 400 MHz: the CSIPHY/CSID/TFE-lite sources (400 MHz = main /3), CAMNOC RT AXI 200 (even /3), slow AHB 80 (even /7.5). Every CAMCC source's selector 0 is the XO (19.2 MHz), the reset state | msm | verified (source) |
| MCLKs | cambistmclkcc PLL0 Rivian ELU 960 MHz (L 0x32, CONFIG_CTL 0x12000000/0x00890263/0x1af04237); MCLK n RCG `+0x4000` + 0x1c·n, branch `+0x4018` + 0x1c·n; table 12 / 19.2 (XO) / 24 / 68.57 MHz; 24 MHz = PLL0 / 10 × 1/4 (source 3, CFG 0x2313, M 1, N reg 0xfc, D reg 0xfb). KDTS: rear MCLK1 24 MHz (gpio90 `cam_mclk`, 4 mA), front MCLK4 19.2 MHz (gpio93 `cam_aon_mclk4`, 2 mA); MCLK4 is the same kind of RCG/branch as the others (`+0x4070`/`+0x4088`, no GDSC of its own; the controller's domains MMCX + MX at low_svs); both sensor nodes name TITAN_TOP as their power domain. **On the tablet**: MCLK1 ran from the XO (c2r) and from PLL0 at 24 MHz (c2r24) with GCC's camera XO on; MCLK4's branch did not run with GCC's camera XO and TITAN_TOP off (c2f: 0x88000000), its RCG and branch words as MCLK1's (c2fx, 2026-11-13: not with the camera XO alone either; c3f's path with TITAN_TOP and CAMCC's domains ran it, §4.2 "After c2fx") | msm, KDTS; tablet | verified (source); MCLK1 verified (c2r); MCLK4 verified on level 3's path (c3f) |
| CCI | only **CCI0** `ac7b000`, SPI 426, master 1 (KDTS 1 MHz Fast-mode Plus with the CCI clock at 37.5 MHz from PLL0), SDA gpio115, SCL gpio116 (`cci_i2c_*`, 4 mA, no bias); registers per master 0x100·m, queues 0x300 + 0x200·m + 0x100·n, IRQ 0xc00..0xc0c; commands SET_PARAM 1, REPORT 8, WRITE 9, READ 10; queues of 64/16 words, writes ≤ 11 bytes, reads ≤ 12; timing sets for a 19.2 MHz CCI clock (100/400 kHz) and a 37.5 MHz one (100/400/1000 kHz) | DT, msm | verified (source) |
| Rear S5KJN1 | CCI0 m1 **0x10**; CSIPHY1, 4 lanes (D-PHY), 700 MHz link (1.4 Gbit/s a lane); reset gpio6 active low; vddd L1I 1.096 V (`ldoi1`), vdda 2.8 V fixed (gpio175 enable, 100 µs), vddio L6B 1.8 V (`ldob6`), afvdd L7B 2.8 V (`ldob7`); on: vddd, 1–2 ms, vdda, vddio, afvdd, MCLK, reset release, 10–15 ms; off: reset, MCLK, afvdd, vddio, vdda, 1–2 ms, vddd; ID 0x0000 = 0x38e1; modes 4080×3072@30 (HTS 4352, VTS 4288), 8160×6144@10; RAW10, mounted rotated 180° (Ubuntu sets vflip: BGGR); controls exposure 0x0202, gain 0x0204 (32 = 1×, 32..2048), frame length 0x0340, orientation 0x0101, test pattern 0x0600 (2 = colour bars), stream 0x0100; flash = PianoTorch's lamp | DT, msm | verified (source) |
| Front OV32D40 | **not on CCI**: QUP2 SE1's pins (`i2c@884000`, SDA gpio4, SCL gpio5, `qup2_se1`, 2 mA, no bias; Ubuntu ran GENI I2C at 1 MHz) **0x10**; CSIPHY4, 4 lanes, 842.4 MHz; reset gpio7 active low; vddio L10B 1.8 V (`ldob10`), dvdd L2G 1.2 V (`ldog2`), avdd 2.8 V fixed (gpio176); on: reset asserted, supplies, 5–6 ms, MCLK, 10–12 ms, reset release, 20–25 ms; ID 0x300a = 0x5632 (five reads, 10–12 ms apart); modes 3264×2448@30, 3264×1836@30, 6528×4896@10; SBGGR10; controls exposure 0x3500 (24 bits), gain 0x3508 (256 = 1×, 288..15872), frame length 0x380e | DT, msm | verified (source) |
| Rails | the five sensor LDOs supply only the cameras in the DT (L6B/L7B also the disabled VCM); RPMh VRM (+0 mV, +4 enable, +8 mode, 7 = HPM, the DT's initial mode); PMIC letters are SPMI SIDs (b 1, f 5, g 6, i 8); an LDO n at page 0xc0 + n or 0x40 + n − 1 (decided by TYPE 0x04). CSIPHY rails L3G 1.2 V (also the UFS/DSI PHY PLL: never voted), L1F 0.88 V (CSIPHY0/1/3/5), L3I 0.88 V (CSIPHY2/4), both always-on. **At XNU (c1)**: every PPID at 0xc0 + n (L1I 0x8c1, L6B 0x1c6, L7B 0x1c7, L10B 0x1ca, L2G 0x6c2, L3G 0x6c3, L1F 0x5c1, L3I 0x8c3), owner EE 4; the five sensor LDOs disabled (L1I 944 mV, L7B 1800 mV: the votes set the DT's values); L3G 1200, L1F 880, L3I 880 mV enabled and ready; all eight cmd-db addresses found | DT, `PianoWcnRails.h`; tablet | verified (c1) |
| Pins | none of the ten is in TLMM's reserved ranges (36–39, 48–51, 74); gpio4–7 and 175/176 have the egpio bit (Linux sets EGPIO_ENABLE when it selects a function); sleep states pull down, reset/enable output low. **At XNU (c1)**: all ten GPIO inputs with pull-down at 2 mA (cfg 0x1; the egpio ones 0x801: present, not claimed by apps), none driven. eGPIO (pinctrl-msm.c's set_mux, behaviour): an eGPIO-capable pin with EGPIO_ENABLE clear is the other owner's (the `egpio` function); selecting any other function, GPIO included, sets EGPIO_ENABLE (the apps TLMM claims it), which is how Ubuntu's camera pinctrl states take gpio4-7/175/176. Levels 2-3 do the same whenever they configure such a pin and give it back with the configuration as found at the power-down (host-tested: gpio7) | DT, msm; tablet | verified (c1) |
| SMMU | `iommus = <apps_smmu 0x1c00 0x0>` (the boot DT: phandle 0x28 = `iommu@15000000`, the apps SMMU; the only other one is the GPU's at 0x3da0000): one stream for every camera write master; Linux's DMA mask 32 bits; the write master's address register holds address >> 8 (40-bit reach). **At XNU (c1)**: SCR0 0x002d0406 (USFCFG set: an unmatched stream faults), IDR0 0x4c017e7f (stage 1 only: no S2TS), IDR1 0x60000053: 127 groups (122 free), 83 banks; **no group covers 0x1c00..0x1c1f** (level 3 takes its own window). **c3rp/c3r**: the window (group 5, bank 81) applied and every store of it accepted; a free group's S2CR reads **0x0300006e** (translate through bank 110 of 83), and writing it back **aborted** (§8.4): the SMMU is reached through the hypervisor (Qualcomm's trapped SMMU MMIO) | DT, msm; tablet | verified (c1, c3r) |
| Firmware | **none** on this path (no `request_firmware`; no ICP/CDM users); `camera_mem` carve-outs exist but are unused | msm, device `source.json` | verified (source) |
| Focus | GT9764 at CCI0 m1 0x0c, **disabled** ("register protocol unverified"): fixed focus, as in Ubuntu | DT | verified |

### 3. Ubuntu as the specification

**The pixel path, not raw.** Ubuntu's daemon (`piano-camerad`) routes sensor → CSIPHY → CSID → IPP → **TFE 980 pixel pipeline** →
NV12 (rear csiphy1/csid0/tfe0, front csiphy4/csid1/tfe1): demux, black level 64, white-balance gains, demosaic, GTM, a 64-entry gamma,
RGB→YCbCr BT.601 full range with the colour matrix folded in, a downscaler, NV12 write masters (FD_Y = WM7, FD_C = WM8); the raw
RDI path (WM 23..27) stays in the driver, never exercised on piano. The TFE register layouts were taken from Qualcomm's CamX settings
code (the driver says so). 3A is the daemon's (MIT): AE target mean luma 112 (lowered by highlights), every 3 frames, exposure lines
first, then analogue gain (rear: the raw code, 32 = 1×; front 256 = 1×), then ISP digital gain (≤ 8×); bounded start-up acquisition
(10 updates, steps up to 2×), then ±6 % steps with a 0.25 filter, re-acquisition on a lasting error (0.35 in log luma); grey-world AWB
on mid-tones (start gains R 1.8, B 1.6). Photos: torch on, drain the queue, wait for AE, capture, torch off (an explicit off: closing
V4L2 does not turn the torch off).

**The bring-up order** (`camss-*.c`, `s5kjn1.c`, `ov32d40.c`): CCI0 is up from its probe (clocks, pins, reset, timing) before any
sensor powers; a sensor's runtime resume is its power-on sequence (§2); streaming is VFE → CSID → CSIPHY → sensor last.

### 4. Design: the ladder

| Level | `piano-camera=` | What it does | Writes | Pass | State |
|---|---|---|---|---|---|
| L1 | 1 | read-only survey: CAMSS/CAMCC GDSCs and clocks, CCI0, the sensors' rails/pins/MCLKs as the boot chain left them, the SMMU streams; level 2's verdict | none (the SPMI observer's read command) | no hang, `0 stores`, the lines of §8.2 | **built**, host-tested; **passed on the tablet** (c1, §8.4) |
| L2 | 2 | one sensor at a time: its bus, rails (RPMh under the shared lock, read back over SPMI), supply enable and reset GPIOs, MCLK; the chip ID over its bus (both sensors); powered down exactly as found | allowlisted camera registers only (§4.2); CAMCC's domains through the shared votes on the CAMCC path | 0x38e1 and 0x5632, `power down complete` for both | **built**, host-tested; **rear passed** (c2r, c2r24); the front failed at MCLK4 (c2f), fixed after it (§4.2) |
| L3 | 3 | RAW10 frames from one sensor through CSIPHY → CSID-lite0 → RDI0 → TFE-lite0's write master 0 into memory, no ISP; a bounded number of frames, one frame's statistics (the rear's colour bars by default, or a scene) | + CAMCC PLL0 and the stream's clocks, MM1 (shared helper), GCC's camera HF AXI, our SMMU window for stream 0x1c00, CSID-lite0, TFE-lite0's write master 0, the CSIPHY's lane table, the sensor's tables | the bars' known band pattern; a scene's per-channel means move with the light; the guard intact; `power down complete` | **built**, host-tested; c3rp/c3r reached stream-on and aborted in the power-down, fixed after them (§4.3) |
| L4 | 4 | a software ISP: black level, white balance, demosaic, colour matrix, gamma, simple AE → NV12 at 1280×960 / 1920×1440 | + the sensor's exposure/gain registers | a usable image; AE converges within 1 s | designed (§4.4) |
| L5 | 5 | a macOS camera device for apps: the kext's user client + a CoreMediaIO camera extension | + the user client's ring | Photo Booth/FaceTime/QuickTime/Safari list and use both cameras | designed (§4.5); C5 test first |

#### 4.1 L1: the survey (built)

`CameraSurvey.h` loads, in this order: GCC's camera branches (AHB, XO, the MCLK controller's AHB, HF/SF AXI, QMIP) and QUP2's vote
word with SE1's branches; **CAMCC only while GCC clocks its AHB** (GDSCs with their CFG words, 21 branches, 11 clock sources with
their CMD/CFG and the CCI source's M/N, the seven PLLs' MODE/OPMODE/L); the MCLK controller likewise (PLL0, MCLK0..7 source,
divider, M/N/D, branch, the sleep branch); CCI0's version, IRQ, master 1 timing and queue counts, and each CSID/TFE version **only
when TITAN_TOP is on, the top AHB runs and the block's own clock (and GDSC) is on** (an unclocked CAMSS register can stall the
bus; the CSIPHY's version needs a store and is not read); QUP2 SE1's GENI firmware word only while its four branches run; the ten
camera pins (configuration and level, egpio ownership); the eight LDOs over the SPMI observer (both page rules, TYPE, STATUS1,
VSET, MODE, EN_CTL) and the five voted ones' cmd-db addresses; the SMMU's groups covering streams 0x1c00..0x1c1f with their S2CR,
CBAR and the bank's SCTLR. Then a summary (`piano-camera-survey`) and level 2's verdict for each sensor (`sensorRefusal`, §4.2).
Each part can be left out: `piano-camera-cc=0`, `-mclkcc=0`, `-blocks=0`, `-qup=0`, `-spmi=0`, `-smmu=0`.

Expected at XNU time (inferred: the boot chain does not use the cameras): GCC's three branches on, CAMCC readable with every GDSC
collapsed and its branches off, every CAMSS block "not read (TITAN_TOP GDSC off)", the MCLKs off, the camera LDOs disabled, the
CSIPHY LDOs enabled, the pins in their sleep states, no SMMU group for 0x1c00. **Found (c1, §8.4):** all of it but the first two:
GCC's three branches are off (the AHBs hardware-gated), so CAMCC and the MCLK controller stay unread at level 1 (a load needs their
AHB enabled: a store, which is level 2's step 201).

#### 4.2 L2: power one sensor, read its chip ID, power it down (built)

`CameraPower.h` (`Session`) runs each sensor in turn (`piano-camera-sensor=1` rear, 2 front, 3 both, rear first):

1. **201** GCC's camera AHB, camera XO and the MCLK controller's AHB on where found off (under PianoA830's GCC lock word); **202** the
   survey again (the controllers are readable now); **203** the refusals: the MCLK controller unread, the sensor's MCLK branch already
   on, its reset or supply enable driven high (someone else uses it), a rail without a cmd-db address, unreadable (unless
   `piano-camera-blind=1`) or found enabled at another voltage; for the rear on CCI, CAMCC unread or CCI0 running with queued words.
   A refusal stores nothing.
2. **205 the bus first**, as Linux has CCI0 up from its probe. Rear: CAMCC's four critical branches, TITAN_TOP (Linux's set-up,
   un-collapse, CFG completion within 2 ms, RETAIN_FF), the slow AHB and CCI0 sources on **the XO** (their reset state; switched
   only if found elsewhere, the root forced on for the switch), the top AHB and CCI0 branches, gpio115/116 to `cci_i2c_*`, CCI0's IRQ
   mask, reset (RST_DONE within 100 ms) and master 1's timing for **400 kHz at a 19.2 MHz CCI clock** (`piano-camera-cci-khz=100`:
   100 kHz). Front (and the rear with `piano-camera-rear-bus=1`): since c2f first TITAN_TOP and the top AHB (CAMCC's domains voted at
   201; `piano-camera-camss=0` leaves them out), then the two pins as GPIO, output value 0, released: a **software I2C**
   (`BitI2c.h`, PianoKeyboard's, ~80–100 kHz; `piano-camera-i2c-half-us`), open drain, the board's pull-ups (`piano-camera-pull=1`
   adds the pads').
3. **210** reset low (asserted), the supply enable low, the MCLK pin to its function. **211–213** the rails in the driver's order
   with its waits: each one VRM transaction (mode HPM, the DT's exact voltage, enable) on apps DRV-2 under `sm8750_rpmh_drv2_owner`,
   1 ms, then read back over SPMI: enabled, ready, within 8 mV of the DT value, else the step fails. A rail found already on at its
   voltage is used and neither voted nor withdrawn. The fixed 2.8 V supply by its GPIO (100 µs).
4. **214** the MCLK: 19.2 MHz from the XO (the RCG's reset state; the front's rate; the rear's at L2, see below) by Linux's
   shared-RCG enable (root forced on, CFG, UPDATE, root released: also when found at the XO, since c2f), its branch; a failure logs
   `mclkN: ...: branch .., rcg cmd .. cfg ..; gcc camera xo .., mclk-cc ahb ..; mclk pll0 mode ..`.
   `piano-camera-mclk24=1`: the rear's 24 MHz from the MCLK PLL (configured only when not running: Linux's CONFIG_CTL words, L 0x32,
   standby, RESET_N | BYPASSNL; then RUN, LOCK_DET within 1.5 ms, outputs, OUTCTRL), the RCG to PLL0 / 10 with M/N 1/4.
   **215** reset released; 15 ms (rear) / 25 ms (front).
5. **230** the chip ID: the register address written, two bytes read (CCI0: queue 0 write + REPORT, queue 1 READ, RD_DONE; the
   software I2C: write, repeated START, read). Rear 0x0000 = 0x38e1 (three tries, 10 ms apart), front 0x300a = 0x5632 (five, 12 ms).
   No sensor register is written. `piano-camera-hold=MS` keeps it powered that long.
6. **240** power down, always (after success, a failure, a refusal (then only GCC's branches, if step 201 turned any on), or
   `piano-camera-stop=STEP`): reset low, the bus
   quiet (CCI0's IRQ mask as found, its branches and sources as found, TITAN_TOP collapsed and its word as found, the critical
   branches off if they were), the MCLK branch off, its source as found, the PLL to standby, the rails' enables withdrawn in reverse
   order (only those this level added; the mode and set point votes stay, as `PianoWcnRails.h` does), the supply enable low, every pin
   back to its found configuration and level, GCC's branches off if they were found off. `power down complete` means the undo record
   is empty.

**After c1 (2026-11-12).** The survey found GCC's camera AHB, camera XO and MCLK-controller AHB off (0x88000002, 0x88000000,
0x88000002; both AHBs hardware-gated), so neither clock controller had ever been read under XNU. Two changes follow, host-tested
against that state (`testTabletC1`): (1) step 201 counts a **hardware-gated GCC branch as on once enabled** (Linux's rule:
`clk-branch.c` skips the halt check in hardware gating mode; such a branch reads CLK_OFF set while idle, as the display's 0x88000003
and the UFS AHB do), in the survey's gates too (`gccClockOn`); before this, step 201 waited for CLK_OFF to clear and would have
failed on the tablet (the c2 images built before this commit stop there, harmlessly: their power-down turns the branches off
again); (2) on the CAMCC path (the rear on CCI0, or level 3) step 201 first **votes CAMCC's power domains** through the shared
helper (§4.3.1: MXC low_svs; MMCX is the boot display's, at NOM_L1: no vote of ours, the 0x140 floor declared), as Linux has them
up before it touches CAMCC; the power-down withdraws them last. `piano-camera-votes=0` leaves them out (the strict model then
stalls on CAMCC: the reason for the change). The L1 verdict reads `pending: ... step 201 turns them on` instead of a refusal.

**After c2f (2026-11-12).** The front failed at step 214: MCLK4's branch never ran (`last value 88000000`); the rear's MCLK1 ran
from the XO in c2r with the same RCG and branch words (both RCGs 0x80000000/0x00100000, both branches 0x88000000 before). The
difference between the two paths: the rear's (CCI0) had voted CAMCC's domains, enabled GCC's camera AHB and **camera XO**
(0x26034: found 0x88000000, off) and powered **TITAN_TOP**; the front's had only the MCLK controller's AHB. MCLK4 is an ordinary
cambistmclkcc RCG/branch pair (no GDSC of its own, the XO as source 0, the controller's domains MMCX + MX, both held by the display
and the GPU), so its missing input is the XO or the sensor's power domain (both sensor nodes of the KDTS name TITAN_TOP; Linux keeps
GCC's camera XO on from its probe): *inferred*, not told apart by c2f. Changes, host-tested against a model in which an MCLK from
the XO runs only with GCC's camera XO enabled (`testFrontCamss`): (1) step 201 turns GCC's camera XO on for **every** path (as
Linux); (2) level 2 powers TITAN_TOP (with CAMCC's domains and the camera AHB) for **either sensor and bus** by default, the sensors'
DT power domain (`piano-camera-camss=0`: the minimal path, now with the camera XO); (3) the MCLK RCG gets Linux's shared-RCG enable
even at the XO, so a missing source shows as `its RCG's root did not come on`. `c2f` (default) and `c2fx` (`camss=0`) tell the two
inputs apart.

**After c2fx (cplan, 2026-11-13; §8.4).** The minimal path with GCC's camera XO on still stopped at step 214 (`a clock branch did
not run`, power-down complete), while c3f's level-2 part, the default path with TITAN_TOP, its top AHB and CAMCC's domains voted,
ran MCLK4 at 19.2 MHz and read the front's chip ID 0x5632 (**confirmed on the tablet**). So the camera XO alone is not MCLK4's
missing input; TITAN_TOP or CAMCC's domains (MXC) is (which of the two is not told apart, *inferred* TITAN_TOP: the sensors' DT
power domain). There is no reason to tell them apart: level 3 needs TITAN_TOP and CAMCC's domains anyway (CSIPHY, CSID and TFE are
inside TITAN_TOP), and Linux has both on whenever a sensor is powered. **Level 2 keeps level 3's path for either sensor**: the boot
argument `piano-camera-camss` and the `c2fx` image are gone; the host model keeps the minimal path for its tests, and its
`mclkNeedsTitan` now models the tablet (the minimal path fails at 214, everything as found).

**Deviations from Linux, on purpose.** CCI0 and the rear's MCLK run from the XO at L2 (no CAMCC PLL); 400 kHz instead of 1 MHz. The
rear sensor's EXTCLK range is not in any source: Linux refuses anything but 24 MHz because its mode's PLL words assume it. Reading
the ID at 19.2 MHz is *inferred* to work (sensors of this class take 6–27 MHz); a rear `idRead` failure with the front passing is
retried with `piano-camera-mclk24=1` (level 3 uses 24 MHz by default). The front's GENI engine is not used: the software I2C needs
no QUP clocks or GENI firmware (L1 reports SE1's protocol for later).

**Allowlist** (`Session::writable`; a store elsewhere is refused and fails the step): GCC `0x26004/0x26034/0xa0004`; CAMCC TITAN_TOP's
GDSCR, the four critical branches, the top AHB and CCI0 branches, the slow AHB source's CMD/CFG, CCI0's source CMD/CFG/M/N/D; the
MCLK controller's MCLK1/MCLK4 sources and branches and PLL0's registers; the ten camera pins' CFG/IO; CCI0's registers. Never: any
QUP vote word, any other GDSC, the CSIPHY/CSID/TFE blocks, the SMMU, any other pin.

#### 4.3 L3: RAW frames into memory (built, host-tested; c3rp/c3r ran, fixed after them)

`CameraStream.h` (`Stream`, over level 2's ops) for one sensor: `piano-camera=3` (the rear by default, `piano-camera-sensor=2` the
front). Specification: `camss.c` `*_res_8750`, `camss-csiphy-3ph-1-0.c`, `camss-csid-980.c`, `camss-vfe-gen4.c`, `camcc-sm8750.c`,
`clk-alpha-pll.c`, the interconnect's `sm8750.c` (facts only; `CameraHw.h` "level 3" has each with its source). The path: rear
CSIPHY1 → CSID-lite0 → TFE-lite0's RDI0 (write master 0); front CSIPHY4 → the same (one sensor at a time). TFE-lite has no GDSC of
its own (TITAN_TOP only) and fewer clocks than a full TFE (whose RDI0 is write master 23); a full TFE is the fallback.

| Step | What (bounds in brackets) |
|---|---|
| 300 | level 2's power-up and chip ID (§4.2) with TITAN_TOP and the camera AHB for either bus (`camss`), CAMCC's domains voted at 201, the rear's MCLK at Linux's 24 MHz (`piano-camera-mclk24` defaults to 1 here); **refused** when TITAN_TOP was already on (someone else's CAMSS) |
| 301 | BCM MM1 on (the camera NoC's `qnm_camnoc_hf`), through the shared votes (§4.3.1) |
| 302 | GCC's camera HF AXI branch: CLK_ENABLE where clear (no CLK_OFF wait: Linux's halt check is skipped for it) |
| 303 | CAMCC PLL0 (Taycan ELU): when not running, Linux's configuration (L 0x3e with CAL_L 0x44, alpha 0x8000: 1200 MHz; CONFIG_CTL 0x19660387/0x098060a0/0xb416cb20; USER_CTL 0x8400: even /2, odd /3; USER_CTL_U 2; OUTCTRL off, standby, RESET_N); then RESET_N, RUN, LOCK_DET [1.5 ms], the three outputs, OUTCTRL. A PLL0 found running must be at L 0x3e (else refused); one in FSM vote mode is refused |
| 304 | the sources, each switched with its root forced on [0.5 ms each wait]: `cphy_rx`, the PHY's timer, `ife_lite`, `ife_lite_csid` at 400 MHz (PLL0 main / 3), `camnoc_rt_axi` at 200 MHz (PLL0 even / 3); the AHBs stay on the XO (Linux gives them no rate). Then eleven branches: top fast AHB, the CSIPHY and its timer, CAMNOC RT/NRT AXI, CAMNOC RT IFE-lite, IFE-lite AHB, IFE-lite, IFE-lite CSID, IFE-lite CPHY RX, QDSS debug XO [CLK_OFF clear within 500 µs; NRT AXI is voted/hardware-gated: not waited on] |
| 305 | CSID-lite0's and TFE-lite0's HW_VERSION (logged) |
| 306 | the SMMU route of stream 0x1c00 (`CameraSmmu.h` planRoute, loads only): **our window** when no group covers it (c1's case) or its own exact group faults: a free group and a free bank (`CameraSmmuWindow.h`, stage 1, a 32-bit input space, the buffer's 2 MiB blocks at IOVA 0x20000000). Capture is refused for a bypass, multiple matches, a masked group, an existing translating bank, or lack of a free group or bank |
| 307 | the frame buffer: one physically contiguous range, 2 MiB aligned, below 1 TiB (the write master's reach), of the mode's 16-byte-aligned stride × height plus a guard of at least 256 KiB, rounded to 2 MiB (16 MiB for the rear's 4080×3072, 8 MiB for the front's 3264×1836); the frame zeroed, the guard filled with 0xa5 (a canary), cleaned to the PoC; for the window: its two table pages built and checked by a software walk (first, last, one past), cleaned, the bank programmed whole before the one store that points the stream at it |
| 308 | CSID-lite0 reset: TOP mask/clear RST_DONE + BUF_DONE, BUF_DONE mask/clear RDI0, IRQ_CMD, RST_CFG 0x11, RST_CMD 0x5 [RST_DONE within 500 ms] |
| 309 | TFE-lite0's bus: CGC override 0x7ffffff, test bus off; write master 0: FRAME_INCR stride × height >> 8, IMAGE_CFG_0/2 0xffff, packer 0, IRQ subsample 0/1, MMU prefetch 1/0xffffffff, CFG = enable + frame mode, IMAGE_ADDR = the bus address >> 8 (Linux's order: the VFE before the CSID) |
| 310 | CSID-lite0: RX_CFG0 = 3 \| 0x3210 << 4 \| (PHY + 1) << 20 (0x00232103 rear, 0x00532103 front), RX_CFG1 = ECC correction; RDI0 CFG0 = RAW10 (0x2b), payload only (0xf), VC 0, timestamps, then enable; CFG1 = MIPI packing; RX interrupt mask all, RDI0 mask SOF/EOF/RUP_DONE/errors (polled: no interrupt is attached); the register updates as the driver's loop (AUP, RUP, twice: the address latched); RDI0 start |
| 311 | the CSIPHY: reset (CTRL0 = 1, 8 ms, 0), version (CTRL6 = SHOW_REV_ID, STATUS12..15), CTRL5 = 0xd5 (clock + data lanes 0-3), CTRL6 = 1, CTRL7 = 2, CTRL0 = 0; the 103-entry lane table from `data/camera/csiphy-v2.4.tbl` (87 written, five with 209 µs after them, the five settle entries take **29** = (85 ns + 6 × UI/2) / 2.5 ns − 6 for both sensors' link rates at a 400 MHz timer; the 16 skew-calibration entries not written, as the driver); CTRL11..21 = 0 (interrupts masked) |
| 312 | the sensor: its `start`, `init` and mode tables (rear `4080x3072`: 315 writes over CCI0, the CCI's own register stores counted, not logged; front `3264x1836`: 866 over the software I2C), the rear's controls (orientation 0 (native), exposure 0x0202 = the mode's 3840 lines, analogue gain 0x0204 = `piano-camera-gain` (64: 2×), frame length 0x0340 = 4288, test pattern 0x0600 = 2 colour bars unless `piano-camera-pattern=0`), then `on` (stream on, last) |
| 320 | before the stream-on table: CSID-lite0's four status words read, logged (`stream: before stream-on: ...`) and cleared; then the stream: TOP/BUF_DONE/RX/RDI0 status polled every 100 µs (each cleared when seen), SOF/EOF/RUP_DONE/error bits counted; a BUF_DONE less than 1 ms after stream-on or after the previous frame is **stale** (counted apart, not a frame: a sensor frame takes 33 ms); per frame the times of its SOF, EOF and BUF_DONE and the RDI0/RX words since the frame before; the first CSI2 RX word and the first RDI0 error bits with their times; each frame re-arms the write master with the same buffer (IMAGE_ADDR, AUP); `piano-camera-frames` (2) frames [the first within 1 s, each next within 200 ms, all within `piano-camera-timeout-ms` (3000)]; the CSIPHY's status words 0-10 at the first frame and at the end |
| 330 | stop write master 0 and confirm readback, stop RDI0, send the sensor's `off` table, disable and reset the PHY, count late BUF_DONEs, then reset and acknowledge CSID-lite0 |
| 331 | the statistics (the buffer invalidated from the caches first): per Bayer position (row/column parity) min/mean/max and an 8-bin histogram (128 a bin), the eight vertical bands' means per position (the colour bars' step pattern), the written extent and the stride it implies (packed 5100 bytes or padded 5104 for the rear: the open question 7, settled by the first frame), the guard (intact, or the first changed byte), the first 32 bytes, rows 0-3 and the last (each: how many of its bytes are not the fill, its first 16); then the window's bank FSR/FAR and **the whole report, before the power-down** (`level 3 (before the power-down): ...`) |
| 340 | down, nothing touched after its clock, power or vote is gone: **the SMMU window first**, while MM1, GCC's HF AXI and the CAMNOC branches still run (its TLB invalidate and sync reach the camera's TBU, *inferred*): the stream made to fault, the group's SMR as found, its S2CR as found only when a configuration of this SMMU (else left at fault), the bank's SCTLR (translation off), our faults cleared, its other words as found, CBAR/CBA2R as found only when a context type this SMMU implements (else our stage-1 words stay), TLBIALLNSNH and the sync; then the branches (reverse), the sources back to what they were (before PLL0 stops), PLL0 (OUTCTRL off, outputs off, standby; its configuration stays, as Linux's probe leaves it), GCC's HF AXI, MM1; level 2's power-down (sensor, bus, TITAN_TOP collapsed: the CSID/TFE/CSIPHY registers with it, MCLK, rails, pins, GCC, CAMCC's domains last); the buffer freed only when the write master read back stopped and its IFE-lite clock stopped and the window is released (else kept and said so) |

**Allowlist** (`Stream::writable`; level 2's own for the sensor, its bus and power): GCC's camera HF AXI; CAMCC PLL0 (+0..+0x30),
the five sources' CMD/CFG (the sensor's PHY timer only), the eleven branches (the sensor's CSIPHY and timer only); the sensor's
CSIPHY block (0x2000); CSID-lite0 (0xa00); TFE-lite0's CGC override and test bus and write master 0 (0x100); the SMMU words of the
route's own group (SMR, S2CR), bank (its page, CBAR, CBA2R) and the global TLB invalidate and sync, only for our window. Never: the
other CSIPHY, CSID or TFE, any other write master, any GDSC but level 2's TITAN_TOP, any other SMMU word, a bypass route's group.
The build greps CameraStream.h for stores outside `put()`/`putQuiet()` and the SMMU headers for any store but their Write.

**After c3 (c3rp, c3r, 2026-11-12; §8.4).** Both runs went through every step to the sensor's tables (c3r: and stream-on, two
BUF_DONEs in 98 ms) and then aborted in step 340 with XNU's platform-error panic (`Unhandled implementation specific error`, then
`MACH Reboot`) right after the release's store of group 5's S2CR **as found, 0x0300006e** (translate through bank 110; IDR1 says 83
banks). The release then came after MM1's withdrawal and GCC's HF AXI off, but its two stores before that one (S2CR = fault,
SMR = 0) were accepted with MM1 off, so the order was not what aborted; the value was (*inferred* from the last line logged before
the abort; the 21 earlier window stores were all accepted). Every line of the report (the chip ID's, the stream's, the frame's) was
printed after the power-down and was lost with it. Changes, each host-tested (the model aborts on an S2CR naming a bank the SMMU
lacks and on a stage-2 CBAR when IDR0 has no stage 2, refuses TLB maintenance without the camera NoC voted and clocked, flags MM1,
the CAMNOC clocks, HF AXI or TITAN_TOP going while the write master is enabled or the window is live, and CAMCC's domains going with
TITAN_TOP on; a mutation of each old behaviour fails the tests): (1) `releaseRoute` writes a found word back only when it is a
configuration of this SMMU (`s2crRestorable`, `cbarRestorable`), else the group's S2CR stays at fault and the bank's CBAR/CBA2R at
our stage-1 words (both logged: `smmu: group 5's S2CR left at fault ...`), which leaves the group (its SMR invalid) and the bank
(translation off) free for every plan in this repository; (2) the window is released **first** in step 340, while MM1, HF AXI and
the CAMNOC branches still run, then the clocks, PLL0, HF AXI, MM1, then level 2's (TITAN_TOP, then CAMCC's domains last); (3) the
chip ID (`rear S5KJN1: chip ID 0x38e1 ... OK`), the versions (305) and the window's found words (306) are logged when found, the
stream's and the frame's report after step 331, before the power-down; (4) the stream's diagnostics of step 320 and the rows of
331; (5) every console line under 240 characters (the console cuts a line at 255 and loses its newline, as c3r's `camcc branches`
line ran into the next). The rear's smallest mode is already the one used (4080×3072 is the 2×2-binned mode; the only other is
8160×6144), and the drivers have no other link rate (one PLL setting, 700 MHz: 1.4 Gbit/s a lane): nothing lower to choose.

**After the c3rp of 2026-11-13 (§8.4): the camera thread's stack.** The rebuilt c3rp reset at step 201 with a kernel stack
overflow (`Invalid kernel stack pointer (probable overflow)`, `MACH Reboot`) while entering DRV-2's 64 KiB mapping for the first
shared vote. The thread (`kernel_thread_start`) has XNU's 16 KiB (`KERNEL_STACK_SIZE` on this DEVELOPMENT kernel); the kext's own
frames from its entry were at most 15,200 bytes after the c3 fixes (12,672 at the 14:35 runs): `PianoCamera::run` 8,528 (the
survey, a Session with its survey copy, a Stream with its result, the copied StreamResult), `Stream::run` 2,368 (a StreamResult
temporary from `r_ = StreamResult()`), `Session::begin` 2,000 (a Survey temporary from `s = survey(...)`), `reportControllers`
1,616 (four `Lines`). XNU's IOKit mapping path below them took the rest. Changes: the survey, the options, the ops and level 2/3's
Session and Stream in static storage (`gWork`: one camera thread per boot; `Slot` builds each in place for its use, a fresh Session
per level-2 cycle as before), the results read by reference, every reset in place (`renew`, no temporary), one `Lines` at a time.
The kext's frames are now at most 3,184 bytes (`tooling/k27/check-kext-stack.py`, which `build-native-piano-camera.sh` runs with a
6 KiB limit), and the tablet reports the real margin: `stack: N of 16384 bytes free at the thread's start, the least M at step S`
at the end of every run (`ml_stack_remaining` at each log line and before each IOKit mapping), and a mapping with less than 6 KiB
left logs `stack: only N bytes ...` first.

**After cplan (2026-11-13 00:56, §8.4): the exposure loop.** The colour bars came out exact, but both scenes read the black level
(c3rs rear means 63-64, min 56, max 88; c3f front 63-64, min 61, max 71) with the room lit and the front facing it. Evidence vs
inference: (1) the front wrote **no control**: its init table sets only 0x3501/0x3502 (exposure 0x0102 = 258 rows of 2820, about
3 ms) and leaves the gain at its reset value, while its driver writes exposure 1024, gain 7936 and the test pattern off (0x3019 =
0xd2, 0x4308 = 0) before every stream-on (its control setup): **verified (source)**; that this made the front's frames black:
*inferred*. (2) The rear had exposure 3840 lines (about 30 ms) at gain 64 (2x; its driver's default is 192, 6x): enough for a lit
scene, so its black frames say no light reached it: *inferred*: the rear camera faces the desk. (3) Both outputs carry read noise
around the black level (no constant code): the ADC and its analogue supply run (*inferred*). Changes: the front's controls at its
driver's defaults; both sensors' exposure and gain **read back** before stream-on (`controls: ... read back ok`); and, for the
scene (the front always, the rear without its colour bars), an **exposure loop** after stream-on (`CameraStream.h`
`exposureLoop`, `aeRule`, `aeSplit`): from the drivers' defaults, a sample of 64 row pairs of the frame aeSettle (2) frames after
each change, exposure x gain scaled toward 160 above black (within a quarter: converged), 8x when there is no signal, a quarter when
over a quarter is saturated, the exposure first (up to the frame length less the margin) at the lowest gain, then the gain; each
sample logged as it is taken (`ae N: exposure .. gain .. (x.xx): means ../../../.., N above black; histogram ...; saturated ..%`),
and a verdict: **converged**, **DARK** at the longest exposure and the highest gain (no light reaches the sensor), dim, saturated,
**NO RESPONSE** (a change of 1.4x or more that moved the mean under 10 %: the controls do not reach the pixels), or not converged.
One boot then tells the three causes apart: the registers (read back wrong, or NO RESPONSE), the tables (the defaults' sample
already lit), the lighting (DARK). Host-tested on the model's lit scene (its value follows exposure x gain a frame late): both
sensors converge from too bright, too dim and much too bright, with the rear's padded lines; DARK with no light; saturated at the
minimum; no loop for the colour bars or with `piano-camera-ae=0`.

**Memory safety.** The write master can reach only the guarded allocation through the SMMU window. Writes past that allocation
fault in the SMMU and are logged from the bank's FSR/FAR. A guard change or a translation fault prevents publishing the RAW frame.
Capture requires a bounded translation because frame mode writes the bytes it receives from the sensor.

**Not done here, on purpose:** MM0, SH0/MC0/ACV (DDR) and CN0 are not voted (the display's MM0 from the boot and PianoA830's DDR at
its host level hold them above a bounded RAW stream's 470 MB/s; Linux's hf_mnoc vote is 472/926 MB/s), the CSID's IRQ line is not
attached (polled), the front has no test pattern (its driver's 0x4308 is unverified), no exposure control for the front (its
tables' defaults), the frame is analysed in the kernel and not exported (L4's user client carries frames). `piano-camera-stop=3xx`
stops after any step with the full power-down.

##### 4.3.1 The shared multimedia votes (`package/include/PianoMmVotes.h`)

MXC, MMCX and BCM MM1 are voted from apps DRV-2 by PianoVideo (V1-V3) and PianoCamera (levels 2-3); one RPMh vote per resource per
DRV replaces that DRV's earlier one, so without coordination one driver's release (PianoVideo's MXC 0 and MM1 off at its
power-off) drops the other's need. The helper (a C header, like `PianoWcnRails.h`; words in PianoA830: `piano_mm_votes_owner` and
`piano_mm_votes[32]`) keeps per client (video, camera; display and GPU reserved) the need of each resource (a rail's vlvl; MM1's
BCM word), the highest MMCX floor any client declared (the boot display's NOM_L1 0x140: PianoVideo's `piano-video-mmcx-floor`,
PianoCamera's `piano-camera-mmcx-floor`), and what DRV-2 was last told. An update (under its own lock, 1 ms steps, at most 5 s;
then the DRV-2 lock inside the client's send) replaces the client's needs for the resources it names and sends, in one
transaction, each resource whose vote changed: a rail's first hlvl reaching max(floor, every need); MM1 valid while any client needs
it (x summed, y the maximum), commit only when none; a resource nobody of ours ever needed is not voted only to say "nothing". A
failed transaction leaves the words as they were. With one client the commands are exactly that client's old ones (host-tested
against PianoVideo's previous rules over every sequence of up to six operations). PianoA830 votes CX, MX, DDR and CN0 itself, none
of these three, and only defines the words. Host tests: `package/include/tests/mm_votes_host.cpp` (one and two clients, floors,
failures, the lock bound, a lost lock, two threads, the cmd-db reader) and PianoVideo's `testSharedVotes`.

#### 4.4 L4: the software ISP (designed)

Where: in user space (the camera extension of L5, or first a test tool `tooling/native/piano-camera-dump` run over the USB root shell),
never in the kernel. Input: one RAW10 MIPI-packed frame from the ring with its exposure, gain and Bayer order. Steps, per output pixel
of a **half-resolution quad** (each 2×2 Bayer quad → one RGB pixel: 2040×1536 from the rear's 4080×3072, 1632×1224 from the front's
3264×2448): unpack 10 bits; black level 64 (Ubuntu's); white balance (grey world on mid-tones, Ubuntu's start gains R 1.8, B 1.6,
smoothed); a 3×3 colour matrix (identity first; Ubuntu's daemon carries a per-sensor matrix in its V4L2 control, MIT, reusable); gamma
(sRGB or Ubuntu's 64-entry curve); BT.601 full-range Y'CbCr; a bilinear scale to **1280×960** (default) or 1920×1440; NV12 (`420f`)
into an IOSurface-backed CVPixelBuffer. The rear is made upright as Ubuntu's daemon has it (the sensor's vflip, which also makes it BGGR); its left-right sense is checked on the first scene and, if needed, mirrored in the scale step.
AE (Ubuntu's algorithm, MIT): the mean luma of a sparse sample, target 112 lowered by highlights, an update every 3 frames: exposure
lines first (up to the frame length minus the margin), then analogue gain, then digital gain ≤ 8× in the ISP; bounded acquisition,
then filtered ±6 % steps; through the user client (L5), which writes the sensor's exposure/gain registers between frames (CCI0 queue
writes from the kext's frame-done path).

Cost: ~3.1 M quads a frame for the rear at 30 fps is ~94 M quads/s: NEON (vImage for the scale) on one P-core is marginal, so the
rear runs at 15 fps on NEON and at 30 on the A830 through a Metal compute kernel once the GPU path is up (the front's 2 M quads at
30 fps fit NEON). A first version can drop to 1/4-resolution quads (1020×768) to stay simple.

#### 4.5 L5: a macOS camera device (designed; its kernel side's first version built, §4.5.1)

Research of 2026-11-12 (public documentation and developer reports, sources at the end of this section; no Apple binary read):

- **The only supported system-wide path on macOS 12.3 through 27 is a CoreMediaIO camera extension** (`CMIOExtensionProvider`,
  `Device`, `Stream`; `CMIOExtensionProvider.startService`), a system extension inside an app in /Applications
  (`Contents/Library/SystemExtensions/<id>.systemextension`, file name = bundle id), activated with `OSSystemExtensionRequest` and
  approved by an administrator (Settings › General › Login Items & Extensions › Camera Extensions on 15+). The 26.5 and 27.2 SDKs'
  CoreMediaIO headers are identical (documented). **DAL plug-ins are dead** (deprecated in 12.3, disabled from 14.1; no app loads
  third-party ones). Apple's built-in camera stack (the ISP firmware kexts and their daemon) has no public interface.
- **Packaging.** Host `/Applications/PianoCamera.app` (background, `LSUIElement`: its commands `activate`, `deactivate`, `properties`
  print and exit; opened as an app, from Finder or `open -a PianoCamera`, it shows a status window with the extension's state and
  buttons to activate it, to open the Camera Extensions settings and to open Photo Booth, since 2026-12-01: until then a launch
  from the desktop printed to nowhere and exited, which read as an app that does not start; host check
  `tooling/camera/extension/tests/run-app-host.sh`) with `com.apple.developer.system-extension.install`
  and an app group; the extension: Info.plist `CMIOExtension` → `CMIOExtensionMachServiceName` = `<app group>.<suffix>` (activation
  fails otherwise, reported), `NSSystemExtensionUsageDescription`, entitlements `com.apple.security.app-sandbox` (mandatory), the same
  app group, and `com.apple.security.temporary-exception.iokit-user-client-class` = `PianoCameraUserClient` to open our kext's user
  client from the sandbox (reported fix for `deny iokit-open-user-client`). It runs as `_cmiodalassistants` (uid 262) under a camera
  sandbox: the user client must not require an administrator (it checks an entitlement of ours with `IOTaskHasEntitlement` instead).
- **Signing on our boot.** Our images stage ad-hoc signed code into the Data seed with its CDHashes in the static trust cache
  (`stage-soft-metal.py`), and the ADT sets `amfi-only-platform-code = 1` (`configs/k27-adt.toml`): trust-cached code counts as
  platform code, so a restricted entitlement needs no provisioning profile (*inferred*). sysextd accepts an empty team id (its
  `systemextensionsctl` usage says so, documented); `systemextensionsctl developer on` (skips the /Applications and version checks)
  needs SIP off, which our ADT's `lp-sip0`/`lp-sip1` bits set. Unknowns: whether sysextd activates an ad-hoc **camera** extension on
  27 (reported to work self-signed on 26.2 with SIP partly off, and ad-hoc for a DriverKit extension on 27); every rebuild is a new
  CDHash, so a new trust cache and a reboot: keep the extension thin and stable. A free personal team cannot get the capability
  (reported); a paid account is the fallback route (Apple Development certificate + profile, still trust-cached).
- **Kext ↔ extension.** One IOService per sensor (property `location` = front/back) with a user client: open/close (open powers the
  sensor up through L2's sequence and starts L3's stream; close stops and powers down: nothing stays on), formats, memory type 0 = the
  ring (N RAW slots, each with a sequence number, the start-of-frame `mach_absolute_time`, exposure, gain, Bayer order, stride),
  mapped with `IOConnectMapMemory64`; frame-ready as an async notification (no polling); AE controls (exposure, gain, frame length);
  the torch through PianoTorch's `PianoTorchSet`.
- **The device.** Names "Front Camera" / "Rear Camera", model "Xiaomi Pad 8 Pro", transport built-in, fixed device UUIDs; formats
  `420v`/`420f` and BGRA (QuickTime wanted BGRA listed) at 1280×960 and 1920×1440 (4:3, the sensors' aspect; 1280×720 cropped for
  apps that ask), frame durations 1/30..1/15 s, host-time clock; samples sent with `send(_:discontinuity:hostTimeInNanoseconds:)`
  from an IOSurface-backed pool. There is no position property: Front/Back come from the names only (`AVCaptureDevice.position` stays
  unspecified).
- **Movie recording (2026-11-21).** The only `avc1` encoder on this system (VideoToolbox's software H.264) returns its first frame
  after 14-15 inputs and holds them meanwhile. With a 4-buffer delivery pool QuickTime's "High" recording got 4 frames and then none
  ("Cannot Record"); the pools now let a client hold 24 (`kPianoDeliveryBuffers`, allocated on demand: at most 10.6 MB per stream for
  640x480 `420v`, 34.7/72.0 MB only if a client holds 24 native front/rear frames). A dropped-sample discontinuity is sent only for a
  format/duration change or a stall past the 250 ms source age (`pianoOutputDiscontinuity`): kernel source drops (8-10 % on the rear)
  are covered by repeating the latest frame, and flagging each of them made the capture graph restart its compressor and cut the
  movie's timeline into pieces. `PianoCameraCapture --movie DIR SECONDS` records an H.264 movie from each camera's 640x480 `420v`
  format with `AVCaptureMovieFileOutput` (what QuickTime does) and checks the file: codec, duration, one media segment, frames.
- **C5, before any camera code: a test-pattern extension** (no kernel): the trust-cached host app runs with the install
  entitlement; `systemextensionsctl developer on` succeeds; sysextd's log accepts the empty-team extension and its category; the
  approval appears and `systemextensionsctl list` shows it activated; the job `CMIOExtension.<id>` runs in `user/262` without sandbox
  denials; a dummy user client opens with the exception entitlement and is refused without it; Photo Booth, QuickTime, FaceTime,
  Safari/Chrome `getUserMedia` see it (420v vs BGRA); stop and idle exit; upgrade and `systemextensionsctl uninstall`.
- **Fallbacks** if sysextd refuses: a self-signed identity (still trust-cached); a paid account's profile; a virtual UVC device through
  `IOUSBHostControllerInterface` from a root daemon so Apple's own UVC extension carries it (a managed entitlement, bulk only, shown
  as an external USB camera); VideoDriverKit (a DriverKit beta with Apple's host) bridged to the kext; nothing else is supported.
- Sources: Apple, "Creating a camera extension with Core Media I/O" (developer.apple.com/documentation/coremediaio) and WWDC22
  session 10022; Apple, "Debugging and testing system extensions" (DriverKit documentation); Apple support 108387 (DAL plug-ins off
  from 14.1); OBS Studio's `plugins/mac-virtualcam` (its camera extension's entitlements and Info.plist); Apple developer forums
  threads 706184, 716181, 725481, 795835, 823200; the SDKs' CoreMediaIO headers (26.5 and 27.2). Reports, not tested here.

##### 4.5.1 Level 5's first version (built 2026-11-13, image `c5`): the kernel side and a command-line client

What the next boot verifies, without any app or system extension: `piano-camera=5` (4 as well: level 4, the ISP, is user space)
publishes `IOUserClientClass` = `PianoCameraUserClient` on the PianoCamera service; after the survey the camera thread waits for
captures. The ABI is `package/PianoCamera/PianoCameraABI.h` (C): `kPianoCameraCapture` (sensor, pattern, exposure loop, target,
timeout) runs one level-3 sequence on the camera thread (the sensor up, the exposure loop, one frame after it, everything down
again: a few seconds; one capture at a time) and answers with `PianoCameraFrameInfo` (size, stride, Bayer order, black level,
exposure, gain, the loop's verdict, means, the result line); memory type 0 (`IOConnectMapMemory64`, read-only) is the last frame,
RAW10 MIPI-packed, kept in a 16 MiB `kIOMemoryKernelUserShared` buffer by `Ops::frameReady` after the write master stopped.
`kPianoCameraInfo` reads the last description. An administrator only in this version (`clientHasPrivilege`). The software ISP's
first version is `package/PianoCamera/CameraIsp.h` (C, host-tested): quads (one RGB pixel per 2x2), `scale` x `scale` of them
averaged, the black level, grey-world balance, a digital gain to the 99th percentile, the sRGB curve. Its first client,
`piano-camera-grab` (configs/userland.toml: `/usr/local/bin`, and a LaunchDaemon that runs once at boot only with
`piano-camera-grab=1`), captures the front then the rear, writes `/private/var/tmp/piano-camera-<sensor>.ppm` (1020x768 rear,
816x459 front at scale 2), and prints its lines and a 64-pixel thumbnail on the console; `tooling/camera/console-thumb.py LOG` turns
the thumbnails of the console capture or the mailbox copy into PNGs on the Mac, so the first pictures need no shell on the tablet.

##### 4.5.2 The order to Photo Booth and FaceTime

| Step | What | Verified by |
|---|---|---|
| 1 (built) | the user client, one capture per call; the CPU ISP and `piano-camera-grab` | `c5`: the console's result and ISP lines, the thumbnails as PNGs |
| 2 | **C5**, the test-pattern camera extension (no kernel): `/Applications/PianoCamera.app` (LSUIElement, `com.apple.developer.system-extension.install`, an app group) with `Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension` (CMIOExtensionProvider/Device/Stream, a moving test pattern in BGRA and 420v at 1280x960, 30 fps), ad-hoc signed, both CDHashes in the trust cache (stage.py's units), `systemextensionsctl developer on` (SIP off by the ADT) | `systemextensionsctl list` shows it activated; `CMIOExtension.<id>` runs in `user/262` without sandbox denials; Photo Booth shows the pattern. **One attended step**: the approval in Settings › Login Items & Extensions (unless sysextd skips it in developer mode: the log says) |
| 3 | the kernel's stream for a client: `Stream` split into open / frames / close (today a bounded sequence), the write master cycling through a ring of 3 buffers in the SMMU window (one window, 3 x 16 MiB at consecutive IOVAs), a frame-ready notification (`IOConnectSetNotificationPort`, `sendAsyncResult64`), the exposure loop every 3 frames from the frame path, the ring as memory type 1 (slots with a sequence number, the SOF host time, exposure, gain); open powers up, close (or the client's death) powers down; the rear's 2x2-binned 4080x3072 at 30 fps, the front's 3264x1836 | a `piano-camera-grab --stream N` mode: N frames' times and sequence numbers on the console, no drop, the power-down complete after close |
| 4 | the extension on the kernel's stream: the user client accepts a client with our entitlement instead of an administrator (`IOUserClient::copyClientEntitlement`; the extension runs as `_cmiodalassistants`, sandboxed, with `com.apple.security.temporary-exception.iokit-user-client-class` = `PianoCameraUserClient`); the ISP of step 1 on the CPU at 1020x768 (rear) and 816x612/816x459 (front) into an IOSurface-backed BGRA pool, scaled to the formats it publishes; "Front Camera" / "Rear Camera"; open/close follow the stream's start/stop | Photo Booth and FaceTime show both cameras; QuickTime records; closing the app powers the sensor down (the console's power-down lines) |
| 5 | the ISP on the A830 (a Metal compute kernel) for full-resolution quads at 30 fps, 420v output, the colour matrix, the rear's orientation | frame times in the extension's log |

Constraints on this platform: code runs only with its CDHash in the trust cache (AMFI is permissive, `mac-amfi-launch-permissive=1`,
but sysextd and the camera sandbox check signatures and entitlements on their own: *inferred*, step 2 tells); every rebuild of the
extension is a new CDHash, so a new trust cache, a new seed and a reboot (the system layer's live update carries it on the installed
system, docs/userland.md 7); the files reach Data only through the system layer (`tooling/userland/stage.py`, `configs/userland.toml`);
the approval is the one attended step; the user client of steps 1-3 needs root (the grab tool runs as root), step 4 replaces that
with the entitlement check.

#### 4.6 The Spectra pixel path (`piano-camera-pix=1`; rear verified on the installed system, front not yet run)

The RAW path above bypasses the hardware ISP: lite CSID → lite TFE → RAW10 → CPU. Its kernel side publishes every second frame
(66,667 µs pacing) and the CPU ISP needed 91.8 ms a frame on the tablet, so applications saw about 11 new frames a second. The pixel
path uses the hardware the Ubuntu port uses on this tablet (section 3): sensor → CSIPHY → **full CSID0 (rear) / CSID1 (front), IPP
port** → **TFE0 / TFE1**: black level and white balance, demosaic, colour transform with the camera matrix, gamma, MN scalers,
crop/round → write masters 7 (Y) and 8 (CbCr) → NV12 1920×1080 (rear: 4080×3072 scaled to 1920×1448, the middle 1080 lines; front:
3264×1836 scaled exactly). `CameraPix.h` holds the register plan as data (308 TFE words, 9 IPP words), the slot rotation and the
output metering; `CameraStream.h` replays it behind the allowlist, in the reference's order:

1. after level 3's clocks: the TFE's GDSC, its PLL (PLL3 / PLL4, Taycan ELU, 720.56 MHz), the TFE source at 360.28 MHz, the full
   CSID's at 400 MHz, ten branches (the TFE's six, the CSID's two, the other two TFEs' CAMNOC branches as the reference, not waited on);
2. HW_VERSION of the full CSID and TFE (zero refuses the stream); the SMMU window and the 16 MiB arena as on the RAW path, now cut
   into **five NV12 slots** of 3.1 MiB before the same 256 KiB guard;
3. the full CSID's reset; the TFE program and the first slot's addresses; the CSID's RX and IPP port (the CFA order of the sensor's
   orientation), one address update, two register updates, IPP start; then the CSIPHY and the sensor as before (the rear with both
   flips for its mount);
4. per frame: BUF_DONE (CSID buf-done bit 3) → **the next free slot armed at once** (two address words, address update, register
   update) → the completed slot invalidated, copied into a ring slot and published (`kPianoCameraNV12` in the frame's `bayer`
   field) → every third frame exposure (the RAW path's rule on the linearised luma: sensor exposure and gain, then the TFE's
   digital gain up to 8×) and grey-world white balance (the TFE's red/blue gains), latched by the next register update;
5. stop: write masters, IPP, sensor, CSIPHY, CSID reset; then the branches, sources, PLL and GDSC in reverse before level 3's.

The provider reads the registry property at launch. In this mode it publishes 1920×1080, 1280×720 and 640×480 as `420f` (full
range, BT.601: what the hardware writes) at 15–30 fps; the 1080p format delivers the copied frame itself, the others a resize with
a centre crop; at 30 fps a frame is sent as it arrives. There is no CPU ISP and no native BGRA format. It asks the kext's mode
again at each stream start (`kPianoCameraLiveMode`) and exits to restart with the other formats when the answer changed.

Not on this path yet: hardware statistics, lens shading, outputs wider than 1920. The administrator's manual focus argument
(`piano-camera-rear-focus`) is the RAW path's; on this path the actuator is driven by `piano-camera-af=1` (4.7).

#### 4.7 Continuous autofocus and neutral white balance on the pixel path (`piano-camera-af=1`; the first search ran on the tablet 2026-11-29, installed combined9: `af lock … dac=479 … samples=14 frames=42 flat=0`, parked `gt9764: stop dac=0`; continuous focus (below) built and host-tested, **not yet run on the tablet**)

Rear camera only (the front is fixed focus). The lens is the GT9764BA the RAW path's manual control already drives (`Gt9764.h`:
the stock-derived init `02 00`, `02 02`, `06 40`, `07 73`, one write `03 hi lo` per position, VAF 10 ms before VIO, a park to 0 in
steps of 16 at stop). `CameraAf.h` adds the search: the sharpness of the centre third of the NV12 luma the hardware ISP wrote
(horizontal gradient energy per squared mean luma), one sample per settled lens position (three frames after the write is
acknowledged), a hill climb in sixteenths of the range from where the lens is, stop two samples past the peak, turn round once,
a parabola and a quarter-step pass, a verification sample, then lock. Exposure and white balance are held during a search.

Continuous focus (as a phone or Mac camera keeps it; `machdep.piano_camera_caf`, default 1, boot argument `piano-camera-caf=0`):
locked, every frame gives a sample: the sharpness and the scene luminance (the centre's mean luma made linear, exposure and
analogue and digital gain divided out, so an exposure change does not move it and a change of light does), both smoothed. A
sample within 4 frames of an exposure or gain write, or while the exposure loop has not settled, says nothing about focus and is
skipped (for 60 samples in a row at most). After a lock the reference settles for 30 frames. Then 6 samples in a row outside the
entry band (sharpness below 0.7x or above 1.45x the lock, luminance outside 0.75x..1.33x) are a scene change; the change is
judged once the new scene has been steady for 15 samples (0.5 s; at the latest after 90; in the dark, too dark to judge, however
long it takes): back inside 0.85x..1.18x of the locked sharpness = no search (a hand through the frame, a lamp: the luminance
becomes the reference); below 0.4x or above 2.5x, or the light halved or doubled with it = the full search; otherwise a short
search around the lens: a step of 32 codes up, a step down when that did not rise by 5 %, then a climb in the rising direction
until the sharpness falls by 10 % (or twice no better), the parabola through the best and its neighbours, the verification. A
short search with no structure within its steps and well below the old lock, or still climbing after 10 samples, goes full
(`af escalate`). Anti-hunting: a search started by a change that ends within 20 codes of the last lock widens the entry band one
level (0.55x..1.8x, then 0.4x..2.5x; luminance 0.65x..1.54x, 0.55x..1.82x); 30 s inside the narrow band clears it, and a departure
from the narrow band that lasts 5 s still counts (a real move during a backoff). With `machdep.piano_camera_caf=0` the lens
focuses once at each start or request and then stays; set to 1 again, the scene is judged against the lock as after a change.
`machdep.piano_camera_af_state` (read only) gives the current or last rear stream's state, lens code, last and locked sharpness
and luminance, and the counts of searches (full, short, escalated), changes, recoveries and held samples. macOS has no focus
control for a camera extension (the CMIO extension API has no focus property; AVFoundation's focus modes come from the built-in
camera pipeline), so applications see a fixed-focus device whose picture stays sharp; the sysctl and `piano-camera-grab --focus`
are the controls. The method and its constants are the Ubuntu port's daemon (MIT); the
TFE's own focus statistics are not used (their module layout is not documented). The first search starts when exposure has
settled, at frame 15 at the earliest and frame 90 at the latest. `piano-camera-grab --focus DAC` holds the lens at a code,
`--focus scan` returns it to autofocus, `--focus status` reads the actuator's state and code.

With the same argument (off with `piano-camera-awb-neutral=0`) white balance uses only the nearly grey mid-tone samples
(|Cb| + |Cr| at most a sixth of Y) when they are at least an eighth of the frame's mid-tones, so a large coloured object no
longer pulls the gains; otherwise the whole frame as before.

The front camera has no focus actuator (fixed focus: one actuator node in the device tree, on the rear sensor; Camera2 reports
AF mode OFF only and a minimum focus distance of 0 for the front). Its part (off with `piano-camera-front-portrait=0`) is
exposure for a face at arm's length: it is metered on the middle half of the width from 15 % to 75 % of the height alone
(mean and highlight figures), so a window behind the person does not darken the face.

| Line | Pass |
|---|---|
| `af: piano-camera-af=1 awb-neutral=1: rear continuous autofocus …` | at kext start |
| `af: continuous autofocus on sensor=1 …` | at each rear stream start; `af: off for this stream: gt9764 unavailable …` = the rails/CCI gate refused (no lens write was made) |
| `af sample sensor=1 scan=N n=K frame=F dac=D sharp=S state=… next=…` | the first three searches, one line a sample: `sharp` rises to a peak and falls as `dac` climbs |
| `af lock sensor=1 scan=N dac=D sharp=S best=B floor=L samples=K frames=F flat=0` | `frames` at most 66 (2.2 s); `best` well above 1.6 x `floor`; `flat=1` = no peak found (featureless scene) |
| `af change sensor=1 n=N frame=F reason=sharpness/luminance/both/dark/enabled …` | a scene change seen (the first 40 a stream; all with `piano-camera-live-diagnostics=1`) |
| `af recovered sensor=1 …: as sharp as at the lock, no search` | a passing disturbance or a change of light: no lens move |
| `af relock sensor=1 scan=N kind=local/full reason=… …` | only after the scene's distance changed; none while the tablet and scene are still |
| `af escalate sensor=1 …` | a short search that found no peak went full |
| `af caf=0/1 sensor=1 …` | `machdep.piano_camera_caf` changed during a stream |
| `af stopped sensor=1 state=locked scans= locks= relocks= … gt9764=2 full= local= esc= changes= recovered= held= caf= backoff=` and `gt9764: stop dac=0` | at stream stop: the lens parked |

Boot checks (console, `PianoCamera:` lines of one stream per camera):

| Line | Pass |
|---|---|
| `pix: live streams take the Spectra pixel path` | at kext start; registry `piano-camera-pix` = 1 |
| `checkpoint step=304 … pix gdsc=… pll-mode=… tfe=… bayer=… csid=…` | GDSC bit 31 set, PLL mode bit 31 (lock) and bit 0, the three branch words without bit 31 |
| `pix: csidN HW_VERSION … tfeN HW_VERSION …` | both non-zero (the first read of these blocks on macOS) |
| `checkpoint step=308 … pix csid-top=` / `step=309 … wm7=00000001 … wm8=00000001 demux=00000001` / `step=310 … ipp-cfg0=802b2260 ctrl=00000001` | as written |
| `checkpoint step=320 … event=pix-first-done … after-us=` | within 1 s; `event=pix-timeout` instead is the failure, with the status words seen |
| `pix frame … n=1..3 slot=0,1,2 … ymid=… uv0=…` | three different slots; luma bytes not all zero, chroma near 0x80 in a neutral scene |
| `abi2 first NV12 … 1920x1080 stride=1920 bytes=3110400` | present |
| `pix 3a … luma=… e=… g=… dgain=… wb-r=… wb-b=…` | luma moving to about 170 of 1023; gains inside 512–4096 |
| `checkpoint step=330 … pix … frames=N sof=N no-slot=0 unarmed=0 … ipp-err=00000000` and `abi2 pix stopped … ok=1` | frames ≈ 30 × seconds; `abi2 live stopped … clean=1 guard=0 smmu=0` |
| `abi2 pix FAILED at step …: the RAW path for the rest of this boot` | must be absent; when present the step and the checkpoint before it are the finding, and the next stream is RAW |

Provider (`log show`, subsystem `com.unixnu.PianoCamera`): `camera source mode pix=1`, `camera mode … provider_pix=1 kext_pix=1`,
`camera output … sent= sources= repeated=` with sources within 1 of sent per second at 30 fps, `camera stream stop … pix=1 …
kernel_drops=0 … isp_avg_ns` (now the copy, expected below 2 ms).

**First light (installed `combined7`, 2026-11-29, rear camera in Photo Booth).** `camera mode sensor=1 provider_pix=1 kext_pix=1 result=0 1920x1080 stride=1920 fps=30`; every `camera output` line had `sources` equal to `sent` (30 more each second), `repeated=0 dropped=0`, over 34 s; the kernel side `frames=1050 sof=1051 no-slot=0 unarmed=0 … ipp-err=00000000`, `abi2 pix stopped … ok=1` and `abi2 live stopped … clean=1 guard=0 smmu=0`. A webcam shot showed the live rear picture. The front camera on this path has not run yet.

### 5. Dependencies

L1/L2: PianoA830 (its DRV-2 and GCC lock words, the shared votes' words), PianoPower's `SpmiObserver.h`, PianoKeyboard's `CmdDb.h`,
`package/include/PianoMmVotes.h` (§4.3.1). L3 (all in place): the shared votes (MXC, MM1; with PianoVideo), an SMMU route for 0x1c00
(our bounded window: PianoWifi's `WifiSmmuWindow.h`, copied), the CSIPHY table as data (`data/camera`). L4: the A830 Metal path for 30 fps on the rear (optional). L5: C5 (the extension
installs on our boot), PianoTorch (the photo flash, B12, built).

### 6. Boot args

| Argument | Default | Meaning |
|---|---|---|
| `piano-camera` | 0 | 1 survey (read only); 2 survey + power and chip ID of each sensor; 3 survey + RAW10 frames from one sensor (§4.3); 4..5 reserved (run as 3 until built) |
| `piano-camera-sensor` | 3 | 1 rear, 2 front, 3 both (rear first); level 3: 2 the front, else the rear |
| `piano-camera-rear-bus` | 0 | 1: the rear through software I2C on gpio115/116 instead of CCI0 (no CAMCC write at all) |
| `piano-camera-mclk24` | 0 (level 3: 1) | 1: the rear's MCLK at 24 MHz from the MCLK PLL (else 19.2 MHz from the XO) |
| `piano-camera-cci-khz` | 400 | 100 or 400 (CCI0 clocked from the XO) |
| `piano-camera-i2c-half-us` | 5 | the software I2C's half bit, 2..50 µs |
| `piano-camera-pull` | 0 | 1: the pads' pull-ups on the software I2C lines |
| `piano-camera-blind` | 0 | 1: vote a rail whose PMIC state could not be read |
| `piano-camera-hold` | 0 | keep the sensor powered this many ms after its ID (0..10000) |
| `piano-camera-stop` | 0 | power down after this step (201..230; level 3: 300..331, below 300 stops level 2's part) |
| `piano-camera-cycles` | 1 | repeat level 2 (1..20) |
| `piano-camera-delay` | 0 | wait first (s) |
| `piano-camera-plan` | none | `NAME,NAME,...` (at most 8 of c1b c2f c2r c2rg c2r24 c3rp c3r c3rs c3f): after the survey, each test image's sequence with exactly its arguments (`CameraPlan.h`), in that order, 0.5 s apart, the next only when the one before ended with `power down complete` and no buffer kept; a `plan result` line per item at the end; an unknown name runs the survey only. Sets the level (3 if any c3) |
| `piano-camera-cc`, `-mclkcc`, `-blocks`, `-qup`, `-spmi`, `-smmu` | 1 | 0 leaves that part of the survey out (`-cc=0` also refuses the rear on CCI0) |
| `piano-camera-votes` | 1 | 0: level 2 votes no CAMCC domain (§4.2 after c1); level 3 always votes |
| `piano-camera-ae` | 1 | level 3: the exposure loop for the scene (the front always, the rear without its colour bars; §4.3 "After cplan"); 0: the drivers' default controls only |
| `piano-camera-ae-v2` | 1 | the finite-capture exposure loop's v2 rules: the EV cut is the clipped fraction (5–25 %, rounded up), damped ±20/25 % with per-reversal step halving (§4.3 "After cplan"). Default-on (governed 2026-12-02); `piano-camera-ae-v2=0` restores the legacy cut for rollback |
| `piano-camera-ae-mains` | 50 | Live AE uses 10 ms shutter steps from the first full period. Set 0 to disable the grid for A/B testing. Live AE still meters highlights. |
| `piano-camera-rear-focus` | 0 | 1 enables GT9764BA initialization and administrator focus control during a rear live stream on CCI0 master 1 |
| `piano-camera-pix` | 0 | 1: live application streams take the Spectra pixel path (section 4.6): full CSID IPP → TFE → NV12 1920×1080 at the sensor's 30 fps; the registry property `piano-camera-pix` tells the CMIO provider. 0: the RAW path, unchanged. A pixel-path start that fails before its first frame turns it off for the rest of the boot |
| `piano-camera-af` | 0 | 1 (with `piano-camera-pix=1`): continuous contrast autofocus of the rear lens on the pixel path and, unless `piano-camera-awb-neutral=0`, white balance from near-neutral samples (section 4.7). Nothing changes on the RAW path or the front camera |
| `piano-camera-caf` | 1 | with `piano-camera-af=1`: 0 = the rear focuses once at each start or request and then stays (no continuous focus); the initial value of `machdep.piano_camera_caf` (registered with `piano-camera-af=1`, read every frame), next to `machdep.piano_camera_af_state` (section 4.7) |
| `piano-camera-awb-neutral` | = `piano-camera-af` | 1: on the pixel path, balance only the nearly grey samples when they are at least an eighth of the mid-tones; 0: grey-world over the whole frame (step 1's rule) |
| `piano-camera-front-portrait` | = `piano-camera-af` | 1: on the pixel path, the front camera's exposure is metered on a head-and-shoulders region alone (partial metering); 0: the centre-weighted whole frame (step 1's rule) |
| `piano-camera-faststart` | 0 | 1: a live stream of the front (OV32D40, software I2C) writes its init and mode tables as sequential writes: a run of up to 16 registers at consecutive addresses in one transaction (870 writes in 204 transactions instead of 870; the driver's 24-bit exposure write already relies on the sensor's address auto-increment, as Linux's `CCI_REG24(0x3500)`), never across a delay, a command register (0x0100, 0x0103, 0x3208, 0x1001) or a 256-register page; then the last eight values of the mode's longest run (0x3808-0x380f) are read back one by one. A failed run or a value that does not read back sends the three tables again in single writes (`faststart sensor=2 FALLBACK …`), and the rest of the boot writes single. Given as 0 or 1 it also registers `machdep.piano_camera_faststart` (read at each start) for an A/B on one boot. The rear on CCI0 is unchanged. Line: `faststart sensor=2 tables writes=… runs=… verified=8 fallback=0 table-us=…` |
| `piano-camera-pix-flip` | 3 | the rear sensor's orientation register on the pixel path (bit 0 hflip, bit 1 vflip; 3 = its 180° mount); the CFA order sent to the TFE follows it. A wrong-colour or mirrored rear picture is settled with this argument, not a new build |
| `piano-camera-ae-target` | 160 | the loop's target mean above the black level (16..800) |
| `piano-camera-ae-steps` | 8 | the loop's samples at most (1..8) |
| `piano-camera-mmcx-floor` | 0x140 | the MMCX floor this client declares to the shared votes (the boot display's NOM_L1; never lower than another client's) |
| `piano-camera-frames` | 2 | level 3: frames to collect (1..8) |
| `piano-camera-pattern` | 1 | level 3: the rear's colour bars (0x0600 = 2); 0: the scene |
| `piano-camera-timeout-ms` | 3000 | level 3: the stream's hard bound from stream-on (500..10000) |
| `piano-camera-gain` | 64 | level 3: the rear's analogue gain code (32 = 1×; 32..2048) |

With rear focus enabled, open the rear preview and use `sudo piano-camera-grab --focus status` to check readiness.
Use `--focus 0` through `--focus 1023` to queue a manual DAC code, or `--focus scan` for a one-shot contrast sweep.
Wait for `ready` and the acknowledged DAC before saving a test frame. The optical endpoints and physical timing require tablet qualification.

### 7. Kernel collection

`package/PianoCamera` + `tooling/k27/build-native-piano-camera.sh`: the tables' tool self-test, `data/camera` against its MANIFEST,
the tables' header into `out/native-kexts/PianoCamera/gen`, the host tests (`tests/camera_host.cpp`: a board model whose CAMCC,
MCLK controller, CCI0 and CAMSS blocks stall a load or store without their AHB/GDSC/clock; branches, RCGs, TITAN_TOP, the MCLK PLL;
TLMM with open-drain lines pulled up only by the sensor's vddio; PMIC LDOs and VRM votes; CCI0 executing its queues; bit-level
sensors that answer only when powered, clocked and out of reset long enough; checks: the survey stores nothing and respects every
gate; each sensor and bus finds its ID with the drivers' order and waits; every register, pin and rail enable is as found after every
power-down; failures at each step (missing sensor, wrong ID, a rail at another voltage, a failed vote, TITAN_TOP stuck, a stuck
bus, a PLL that never locks, a stop step), refusals that store nothing, the allowlist, CCI packing and NACK recovery, the tables'
header against MANIFEST (the PHY table's 103 entries too); c1's tablet state (`testTabletC1`); level 3 against CAMCC PLL0, the
stream's clock sources, the CAMSS blocks (reset by TITAN_TOP's collapse), the SMMU with a page-table walk, memory and a write master
that writes the model's frames only when the sensor streams, the PHY's table and settle count are right, CSID-lite0 is configured
for that PHY and the write master is armed: the colour bars band by band, padded and unpadded lines, a scene, the front, rejection of a
boot-chain bypass and other incompatible routes, failures at each step, every stop step, overflows into the guard and past the buffer, the allowlist,
everything as found after each); since c2f/c3: every register access with its block's clock, power domain and votes held (a CAMSS
block also needs CAMCC's domains), the tablet's SMMU (IDR0 0x4c017e7f, five groups in use, the free S2CRs at 0x0300006e) aborting
the stores c3r did and any stage-2 CBAR, TLB maintenance only with the camera NoC voted and clocked, MM1/HF AXI/CAMNOC/TITAN_TOP
never going while the write master or the window is live, CAMCC's domains never before TITAN_TOP, the teardown's order of events
(`testL3Teardown`), the report before the power-down, stale and early BUF_DONEs, the per-frame times and the rows, an MCLK from the
XO only with GCC's camera XO (`testFrontCamss`), every log line short enough for the console; `package/include/tests/run.sh` (the
shared votes), store checks (the survey headers store nothing;
CameraPower.h and CameraStream.h store only through their allowlisted `put()`/`putQuiet()`; the SMMU headers only through their
Write), the objects (with the generated tables' header), the import check (PianoA830's lock and vote words). `PianoCamera` is in
`configs/k27-native-kexts.txt` after PianoA830.

### 8. Hardware test plan (RAM boots)

#### 8.1 The images

`tooling/k27/build-camera-test-images.sh` (the GPU profile of the other test images: PianoA830, the Turnip stage, `vmm-present 0`,
the USB console, `piano-reset-after` as the backstop, the Gunyah watchdog behind it; `CAM_PROFILE=plain` for a KC built without the
GPU path):

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh   # the KC with PianoCamera
tooling/k27/build-camera-test-images.sh                              # out/ram-cam-<name>/ for c1 c1x c1b c2f c2r c2rg c2r24 c3rp c3r c3rs c3f cplan cae
# (or: PIANO_A830_METAL=0 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh, then CAM_PROFILE=plain tooling/k27/build-camera-test-images.sh)
python3 tooling/native/usb-console.py --capture 1000 &               # then each image: tooling/native/native-loop.sh out/ram-cam-c1/boot-piano-macos-ram-A-bundled.img
grep -a "PianoCamera" logs/usb-console/<newest>-port0.txt
```

| Image | Arguments (besides the profile's) | Unattended | What it settles |
|---|---|---|---|
| `c1` | `piano-camera=1 piano-camera-delay=20` | **yes** | the survey: CAMCC/MCLK readable at the boot rails, the rails' PPIDs, the pins, the SMMU (**passed**, §8.4) |
| `c1x` | `piano-camera=1 piano-camera-cc=0 piano-camera-mclkcc=0 piano-camera-delay=20` | **yes** | only if `c1` hangs after its `gcc:` line: the rest of the survey without the clock controllers |
| `c1b` | `piano-camera=2 piano-camera-sensor=1 piano-camera-stop=203 piano-camera-delay=20` | **yes** (c1 passed) | c1's re-test: level 2's steps 201-203 only (CAMCC's domains voted, GCC's three camera branches enabled), the `step 202: the controllers ...` lines (CAMCC's GDSCs, branches, sources, PLLs; the MCLK controller; TITAN_TOP's state) that c1 could not read, then everything as found: no rail, pin, CAMCC or CCI store |
| `c2f` | `piano-camera=2 piano-camera-sensor=2 piano-camera-delay=20` | **yes**, after `c1` passed | the front: rails, software I2C, 0x5632; since c2f with GCC's camera XO and TITAN_TOP (its DT power domain; CAMCC's domains voted, the camera AHB): the rear's c2r path minus CCI0 (failed 11-12 before that: MCLK4, §8.4) |
| `c2r` | `piano-camera=2 piano-camera-sensor=1 piano-camera-delay=20` | **yes**, after `c1` passed | the rear over CCI0 (TITAN_TOP, XO clocks), 0x38e1 (**passed**, §8.4) |
| `c2rg` | `piano-camera=2 piano-camera-sensor=1 piano-camera-rear-bus=1 piano-camera-delay=20` | **yes** | the rear over software I2C (separates CCI0 from the sensor when `c2r` fails) |
| `c2r24` | `piano-camera=2 piano-camera-sensor=1 piano-camera-mclk24=1 piano-camera-delay=20` | **yes** | the rear with Linux's 24 MHz MCLK (the MCLK PLL) (**passed**, §8.4) |
| (later) | `piano-camera=2 piano-camera-cycles=20` | yes | 20 power cycles of both, no leak |
| `c3rp` | `piano-camera=3 piano-camera-sensor=1 piano-camera-stop=312 piano-camera-delay=20` | **yes**, after `c2r24` passed | level 3 prepared to the sensor's tables and controls, stopped before the stream-on table: PLL0's lock, the clocks, the SMMU window, CSID-lite0's reset, the versions, the CSIPHY; then the full power-down: **the test of the fixed power-down** (11-12 before it: the abort, §8.4); look for `smmu: group 5's S2CR left at fault`, `power down complete`, `done: level 3` |
| `c3r` | `piano-camera=3 piano-camera-sensor=1 piano-camera-delay=20` | **yes**, after `c3rp` passed | the rear's colour bars: two frames with their times, the band pattern, the stride, the rows, the guard |
| `c3rs` | `piano-camera=3 piano-camera-sensor=1 piano-camera-pattern=0 piano-camera-frames=4 piano-camera-delay=20` | **yes**, after `c3r` | the rear's scene: four frames, the means with the room light |
| `c3f` | `piano-camera=3 piano-camera-sensor=2 piano-camera-delay=20` | **yes**, after `c2f` and `c3r` | the front's scene over CSIPHY4 |
| `cplan` | `piano-camera=3 piano-camera-plan=c3rp,c2f,c3r,c3rs,c3f piano-camera-delay=20` | **yes** | the ladder on one boot in its gated order, each with its image's arguments, the next only after a complete power-down (`CameraPlan.h`; host-tested on c1's board model: five runs, the same free SMMU group and bank each time, everything as found after the last). Ran 2026-11-13 with c2fx in c2f's place (§8.4) |
| `c5` | `piano-camera=5 piano-camera-plan=c3r,c3rs,c3f piano-camera-grab=1 piano-camera-delay=20 piano-usb-shell=1` (the root shell on USB port 1 for the PPMs), the userland's seed (`CAM_SEED=out/userland/stage/scratch-data.img CAM_TRUST=out/userland/stage/kernel.macho.trustcache`) | **yes** | **cae's plan first** (its whole report before anything new runs), then level 5's first version (§4.5.1): `piano-camera-grab`'s boot job captures the front, then the rear, through the user client; its lines and thumbnails on the console (`tooling/camera/console-thumb.py`), the PPMs in /private/var/tmp. One boot answers cae and c5; cae alone is the fallback when c5's userland or user client fails |
| `cae` | `piano-camera=3 piano-camera-plan=c3r,c3rs,c3f piano-camera-delay=20` | **yes** | the exposure loop on both scenes: the rear's colour bars first (the stream's regression check after the loop's rework), then the rear's and the front's scenes, each from its driver's defaults to 160 above black, a non-flat histogram where light reaches the sensor (§8.2 "cae") |

Each runs `piano-reset-after=300`. The order is `c1` → (`c1x`) → `c1b` → `c2f` → `c2r` → `c2rg`/`c2r24` as needed → `c3rp` → `c3r` →
`c3rs` → `c3f`. **Rebuild the c2 images from this commit on**: images built before it wait at step 201 for CLK_OFF on the
hardware-gated AHB branches c1 found and stop there (harmlessly: `FAILED at step 201: a GCC branch did not run`, power down
complete). **The next queue (from the c2f/c3 fixes on, 2026-11-12 evening)**: `c3rp` → `c3r` → `c2f` → `c2fx` → `c3rs` → `c3f`
(c3rs after c3r showed frames; c3f after c2f passed). Images built before these fixes abort in level 3's power-down (c3rp/c3r) and
fail the front at MCLK4 (c2f): rebuild them. **Images built between those fixes and the stack fix of 2026-11-13** (§4.3 "After the
c3rp of 2026-11-13") overflow the camera thread's kernel stack at step 201 (c3rp 5ca512344610b166): rebuild them too. Since the
stack fix the five of that queue also run on one boot, `cplan`: run it first; when it stops early (its `plan: stopped after` line,
or a reset), the separate image of the first item it did not finish takes the next boot.

**Why level 2 is safe unattended** (and what could go wrong). What it changes: five LDO votes that, in the boot DT, supply nothing
but the cameras (L6B/L7B also the disabled VCM), at the DT's exact voltages, each read back (any other voltage: off at once); ten
TLMM pins that only the cameras use (none reserved by the secure world); GCC's three camera branches, only if found off; CAMCC's
TITAN_TOP and the camera top AHB (both sensors since c2f; c2r ran exactly this on the tablet), the CCI's clocks from the XO (rear on
CCI0 only); one MCLK RCG (its root forced on for the switch, CFG as found) and branch; CCI0; on the CAMCC path, MXC at low_svs through
the shared votes (raised for under a second, then withdrawn; nothing else natively votes it) and the MMCX floor declared (no MMCX
vote of its own). It writes no sensor register, sends no MMCX, CX or L3G vote, starts no PLL by default, touches no partition and
not the ADSP. The sensors are powered for well under a second, in Linux's order, and everything is taken back. What could go wrong:
(1) a load or store that stalls the bus (a clock controller whose rail is down): c1 could not read the controllers (their GCC AHB
was off), so c2's step 202 is their first load, made only after the AHB is enabled and (rear) MXC voted, as Linux has them; a stall hangs the boot until
`piano-reset-after`/the Gunyah watchdog (32 s after the last pet) resets the tablet, a RAM boot leaves nothing behind; (2) a rail
that does not come up or comes up at another voltage: refused or powered down by the read-back, logged; (3) the rear not answering at
19.2 MHz: `idRead`, powered down; `c2r24` answers the question; (4) a sensor or bus wiring other than the DT says: no ACK, powered
down; (5) a power-down step that fails: `power down INCOMPLETE` with its warning count; every RPMh vote of ours is dropped by the next
reset at the latest. None of these can damage the sensors (the drivers' own voltages and order) or anything else (nothing shared is
written). The torch, the display and the battery are not involved.

#### 8.2 Expected lines

**c1** (`..` = values to record):
```
PianoCamera: start: piano-camera=1 sensor=3 rear-bus=cci mclk24=0 cci=400 kHz ... delay=20 s; survey cc=1 mclkcc=1 blocks=1 qup=1 spmi=1 smmu=1
PianoCamera: level 1: loads only, nothing written (the SPMI observer's read command is the only store)
PianoCamera: stage 1: the survey (loads only; the SPMI observer for the PMIC)
PianoCamera: spmi: arbiter 0x70020000, .. APIDs
PianoCamera: gcc: camera ahb 00000001 (on) xo .. (on) mclk-cc ahb .. (on) hf-axi .. sf-axi ..; qmip .. .. ..
PianoCamera: gcc: QUP2 vote .. (s1 .); m-ahb .. s-ahb .. core .. core2x .. s1 ..; s1 rcg ..: SE1 not clocked|clocked
PianoCamera: camcc gdsc: titan-top ../.. (off), tfe0 ../.. (off), ...
PianoCamera: camcc branches: drv-ahb .. drv-xo .. gdsc-clk .. sleep .. top-ahb 80000000 ... cci0 80000000 ...
PianoCamera: camcc rcgs: slow-ahb 80000000/00000000 src 0 root-off, ... cci0 ../.. src 0 ...
PianoCamera: camcc plls: pll0 mode .. op 0 L 0 (off), ...
PianoCamera: mclk-cc: pll0 mode .. op 0 L .. (off); sleep branch ..
PianoCamera: mclk1: rcg 80000000/00000000 ... (source 0, root off, 19200000 Hz from the XO) branch 80000000 (off) <- rear (24 MHz in Linux)
PianoCamera: camss csid0: not read (TITAN_TOP GDSC off)      (likewise csid1 .. tfe-lite1)
PianoCamera: cci0: not read (TITAN_TOP GDSC off)
PianoCamera: pin cci-sda gpio115: cfg .. (function ., pull down, . mA, input) io .. (in . out .)   (and the nine others)
PianoCamera: rail rear vddd vreg_l1i_1p1 (ldoi1): PPID 0x8c1|0x840 ... type 04 ... 1096 mV ... en 00 (disabled); cmd-db at 0x.....
PianoCamera: rail csiphy 1p2 vreg_l3g_1p2 (ldog3): ... en 80 (ENABLED); ... read only, never voted
PianoCamera: smmu: scr0 .. idr0 .. idr1 ..: .. groups (.. free), .. banks; 0 group(s) cover streams 0x1c00-0x1c1f
PianoCamera: summary: gcc cam-ahb on mclk-ahb on; camcc read titan off; mclk-cc read mclk1 off mclk4 off; cci0 gated; rails 8/8 read, 3 on; smmu 0 group(s)
PianoCamera: level 2 verdict, rear: ready (its rails, pins and MCLK are as level 2 expects)
PianoCamera: level 2 verdict, front: ready (...)
PianoCamera: stage 2: done (level 1)
PianoCamera: done: N MMIO loads, 0 stores
```
**c2f**:
```
PianoCamera: stage 3: level 2: power each sensor, read its chip ID, power it down
PianoCamera: cycle 1: front OV32D40
PianoCamera: step 201: GCC: MCLK controller AHB (on where off)  ...  step 202, step 203
PianoCamera: step 205: the bus: software I2C pins (GPIO, released)
PianoCamera: write 0xf104004 = 00000000 (I2C SDA: GPIO, open drain (released))  ...
PianoCamera: step 210: pins: reset low (asserted), supply enable low, the MCLK pin's function
PianoCamera: step 213: vddio: L10B 1800 mV, dvdd: L2G 1200 mV (RPMh), read back; avdd: gpio176 high
PianoCamera: rsc: ldob10 (0x.....): mode 7, mV 1800, enable 1 through TCS 2 completed after 0 ms
PianoCamera: rail front vddio (ldob10): status 80 1800 mV mode 07 en 80
PianoCamera: step 214: MCLK4 19.2 MHz (XO)    step 215: reset released    step 230: chip ID at 0x300a (expect 0x5632)
PianoCamera: step 240: power down (reverse order, only what this level changed)
PianoCamera: front OV32D40: chip ID 0x5632 (expected 0x5632): OK over software I2C gpio4/5 after 1 try; MCLK 19200000 Hz
PianoCamera: front rail front vddio (ldob10): found .. mV en 00; on 1800 mV en 80 status 80; off en 00
PianoCamera: front: N writes logged, M software I2C line changes, 0 refused, 0 off-side warnings; power down complete (everything as found)
PianoCamera: done: rear 0/0, front 1/1 (chip ID and a clean power-down); ...
```
**c1b** (and the start of every c2/c3 run since c1): `step 201: CAMCC's domains (MXC, MMCX: shared votes); GCC: camera AHB, camera XO,
MCLK controller AHB (on where off)`, `votes: CAMCC's domains up: ok; mxc hlvl . (vlvl 0x40, ...); 1 command(s) sent`, the three GCC
writes (`... (GCC camera AHB on)`: CLK_ENABLE only), `step 202: the controllers with GCC's branches enabled (the survey again):` with
`gcc: camera ahb 88000003 (on (hardware-gated, idle)) ...`, the `camcc gdsc/branches/rcgs/plls`, `mclk-cc` and `mclk0..7` lines
(the first CAMCC readout under XNU: record them), the CAMSS blocks and CCI0 `not read (TITAN_TOP GDSC off)`; then `step 203`,
`FAILED at step 203: stopped (piano-camera-stop)` (or a refusal: report it), the power-down (the branches' CLK_ENABLE cleared,
`votes: CAMCC's domains withdrawn: ok`) and `power down complete`. A hang right after `step 202`: CAMCC is not readable even so
(report the last lines; c2r would hang the same way).

**c2r**: the same shape with `step 205: the bus: TITAN_TOP, CCI0's clocks from the XO, its pins, the controller`, the TITAN_TOP and
CCI writes, `rear: CCI0 HW_VERSION ........`, three rails, `rear S5KJN1: chip ID 0x38e1 (expected 0x38e1): OK over CCI0 master 1`.

Failure lines: `REFUSED: <why>; nothing written for it` (report the survey); `FAILED at step 205: TITAN_TOP did not power up` (its
GDSCR/CFG in the `last value`); `FAILED at step 213: a rail read back at another voltage` (the rail line shows it; the rail is off
again); `FAILED at step 230: the chip ID read failed: no ack` (rear: try `c2r24`, then `c2rg`; front: `piano-camera-pull=1`, then a
longer `piano-camera-i2c-half-us`); `unexpected chip ID` (another part: report the ID); `power down INCOMPLETE` (report the warnings;
the next boot clears the votes). A hang after a `step` line: report it (its number is in `piano_camera_stage`).

**c3r** (after level 1's lines and level 2's steps 201-230 for the rear with `MCLK1 24 MHz`; `..` = values to record):
```
PianoCamera: level 3: the rear sensor, frames=2 pattern=1 timeout=3000 ms gain=64 mclk24=1
PianoCamera: stage 5: level 3: RAW10 frames through CSIPHY, CSID-lite0 and TFE-lite0's RDI0 into memory
PianoCamera: step 300: the sensor: level 2's power-up and chip ID (TITAN_TOP, CAMCC's domains, the rear's MCLK at 24 MHz)
PianoCamera: votes: mxc.lvl 0x..... (.. levels, top vlvl 0x...), mmcx.lvl 0x..... (.. levels), MM1 0x.....
PianoCamera: rsc: shared votes: 1 command(s) (0x.....=0x.) through TCS . completed after . ms
PianoCamera: votes: CAMCC's domains up: ok; mxc hlvl . (vlvl 0x40, others 0), mmcx hlvl . (vlvl 0x140, floor 0x140, others 0); 1 command(s) sent (MXC only: MMCX stays the boot display's)
PianoCamera: step 201 ... step 230 (level 2's lines, §8.2)
PianoCamera: rear S5KJN1: chip ID 0x38e1 (expected 0x38e1): OK over CCI0 master 1 after 1 try; MCLK 24000000 Hz
PianoCamera: step 301: MM1 on (the camera NoC; the shared multimedia votes)
PianoCamera: votes: the camera NoC (MM1) on: ok; MM1 60000001 (other clients do not need it); 1 command(s) sent
PianoCamera: step 302 ... 305 (write lines: GCC HF AXI, PLL0's configuration, RUN, outputs, OUTCTRL, the RCG switches, the branches)
PianoCamera: csid-lite0 HW_VERSION ........, tfe-lite0 HW_VERSION ........
PianoCamera: step 306: the SMMU route of stream 0x1c00 on apps_smmu 0x15000000 (as the boot chain left it, else our window)
PianoCamera: smmu: window: group 5 (found smr 00000000 s2cr 0300006e: not restorable), bank 81 of 83 (found sctlr .. cbar ..: not restorable cba2r ..; ...)
PianoCamera: step 307: ...; dma: frame buffer 16777216 bytes at 0x.........; the window's tables at 0x.........
PianoCamera: write 0x15...... = ........ (SMMU: the window)   (the bank, then S2CR, SMR, TLBIALLNSNH, sync)
PianoCamera: step 308 ... 311; csiphy1: version 40010000; the lane table: 87 entries written (settle 29 for 700000000 Hz), 16 skipped ...
PianoCamera: step 312: the S5KJN1's tables (start, init, mode 4080x3072), its controls, stream on
PianoCamera: step 320: the stream: SOF/EOF/BUF_DONE polled, the write master re-armed after each frame
PianoCamera: step 330 ... 331
PianoCamera: level 3 (before the power-down): rear S5KJN1 4080x3072 RAW10: 2 frame(s) collected
PianoCamera: route: our translating window (a free group and bank of ours); bus 0x20000000 -> pa 0x........., 16777216 bytes (frame 15679488 = 5104 x 3072 + a guard)
PianoCamera: versions: csid-lite0 ........ tfe-lite0 ........ csiphy1 40010000; settle 29; lane table 87 written, 16 skipped; sensor 317 table writes, 5 controls (pattern 1, gain 64)
PianoCamera: stream: before stream-on: top ........ buf-done ........ csi2-rx ........ rdi0 ........ (cleared)
PianoCamera: stream: 2 frame(s) (BUF_DONE) in ..... us: the first after ..... us, the last interval ~33000 us; SOF . EOF . RUP_DONE .; stale BUF_DONE 0; late 0; ... polls
PianoCamera: stream: frame 1: SOF +..... us, EOF +..... us, BUF_DONE +..... us; rdi0 ........ csi2-rx ........ since the frame before   (and frame 2)
PianoCamera: irq seen: top ........ buf-done 00000002 csi2-rx ........ rdi0 ........ (error bits 00000000); first csi2-rx word ........ at +.. us, first rdi0 error ........ at +.. us
PianoCamera: csiphy1 status 0-10 at the first frame: .. .. ..    (and at the end)
PianoCamera: smmu: the window's bank FSR 00000000 FAR ................ FSYNR0 ........ GFSR ........ (no fault)
PianoCamera: frame: written 15667200 bytes (15667200 unpadded, 15679488 padded lines), stride 5100; guard intact
PianoCamera: frame: r0c0 min .. mean .. max ..; histogram (128 a bin) ...   (four lines)
PianoCamera: frame: bands r0c0/r0c1/r1c0/r1c1: b0 ../../../.. ... b7 ../../../..   (the colour bars: eight distinct steps)
PianoCamera: frame: first 32 bytes ................................................................
PianoCamera: frame: row 0: .... of 5100 bytes not the fill; first 16 ................................   (rows 0-3 and 3071)
PianoCamera: step 340: power down: the SMMU window first (MM1 and the camera NoC's clocks on), the clocks, PLL0, HF AXI, MM1, then level 2's
PianoCamera: write 0x15000c14 = 00020000 (SMMU: the window released)   (SMR, SCTLR, the bank's words, TLBIALLNSNH, sync)
PianoCamera: smmu: group 5's S2CR left at fault (00020000): the found 0300006e is not a configuration of this SMMU (83 banks)
PianoCamera: smmu: bank 81's CBAR/CBA2R left at 0001f300/00000001 (stage 1, translation off): the found ../.. is a context type this SMMU lacks (IDR0 4c017e7f)
PianoCamera: write 0xadf1348 = 08000000 (qdss-debug-xo)   ... the branches, the sources, PLL0, GCC HF AXI, MM1, level 2's power-down
PianoCamera: level 3: rear S5KJN1 4080x3072 RAW10: OK (2 frames, 0 stale BUF_DONE; guard intact; window fault none)
PianoCamera: level 3: N writes logged, M quiet (...), 0 refused, 0 off-side warnings; power down complete (everything as found); buffer freed
PianoCamera: stage 6: done (level 3)
```
A bank whose found CBAR is a stage-1 type is restored as found (no `left at` line); the two `left at` lines are what c1's SMMU gives.

**Every run since the stack fix** ends with the camera thread's stack margin (after `done:`): `PianoCamera: stack: N of 16384 bytes
free at the thread's start, the least M at step S (logging and IOKit mappings measured)`. Expected N about 15,000 and M above 6,000
(the kext's own frames are at most 3.6 KiB; XNU's IOKit mapping and IOLog paths below them). `stack: only N bytes of the thread's
stack left before ...` before a mapping means under 6 KiB: report it with the step.

**cplan** (the plan): after the survey `plan: c3rp,c2f,c3r,c3rs,c3f (5 sequences ...)` at start, then per item `plan 1/5: c3rp
(level 3, the rear; rear-bus cci mclk24 1 pattern 1 frames 2 stop 312)` followed by that image's own lines (as c3rp, c2f, c3r, c3rs,
c3f above), and at the end one line per item run and the count:
```
PianoCamera: plan result 1/5 c3rp: rear: failed at step 312: stopped (piano-camera-stop)          <- pass (the stop asked for)
PianoCamera: plan result 2/5 c2f: front chip id 0x5632 ok over software I2C gpio4/5, mclk 19200000 Hz
PianoCamera: plan result 3/5 c3r: rear: 2 frames, our translating window ..., guard intact, means ../../../.., power down complete
PianoCamera: plan result 4/5 c3rs: rear: 4 frames, ...
PianoCamera: plan result 5/5 c3f: front: 2 frames, ...                                            (or: front: failed at step 214: ...)
PianoCamera: plan: 5 of 5 run
PianoCamera: stack: ... the least M at step S ...
```
`plan: stopped after NAME (its power-down was not complete, or its buffer was kept): K of 5 not run` stops it (each item's own
lines say why); a reset during an item leaves its last lines, and the items before it have their whole reports.

**cae** (the exposure loop; `plan: c3r,c3rs,c3f`). Item 1 (the rear's colour bars, no loop) as c3r: `controls: exposure 3840
(0x202) gain 64 (0x204) written; read back ok: exposure 3840 gain 64`, `level 3: rear S5KJN1 4080x3072 RAW10: OK (2 frames, ...)`,
the bands b0..b7 as on 11-13. Items 2 and 3 (the rear's and the front's scenes), each:
```
PianoCamera: controls: exposure 3840 (0x202) gain 192 (0x204) written; read back ok: exposure 3840 gain 192        (front: exposure 1024 (0x3500) gain 7936 (0x3508) ... read back ok: exposure 1024 gain 7936)
PianoCamera: ae: the exposure loop: target 160 above black (64), at most 8 samples, 2 frames after each change; exposure 8..4266, gain 32..2048 (32 = 1x)
PianoCamera: ae 1: exposure 3840 gain 192 (6.00x): means ../../../.., N above black; histogram ...; saturated ..%
PianoCamera: ae 2: exposure .. gain .. (..x): ...
PianoCamera: ae K: ...: converged                                       (or: DARK / dim / saturated / NO RESPONSE / not converged)
PianoCamera: ae: K sample(s) over F frames, W control writes: <the verdict>; the frames below at exposure E gain G
PianoCamera: frame: r0c0 min .. mean .. max ..; histogram (128 a bin) ...    (four lines: the final frame at the loop's controls)
PianoCamera: plan result 2/3 c3rs: rear: 4 frames, our translating window, guard intact, means a/b/c/d, ae converged (exposure E gain G), power down complete
```
Pass for a sensor: `converged` and the final frame's means near 224 (64 + 160) with its histogram spread over several bins.
What each other verdict says: **DARK** at the longest exposure and the highest gain = no light reaches that sensor (the rear facing
the desk is the expected case; for the front facing the lit room it would point at the sensor's analogue path); **NO RESPONSE**
= the means do not follow exposure x gain (the registers do not reach the pixels: compare the read-back values with the writes);
`read back FAILED` or other values than written = the control registers themselves; a lit `ae 1` sample already at the drivers'
defaults with c3f's black frames of 11-13 = the missing controls were the cause (the tables alone are dark).

**c5** (level 5; the userland's seed): `level 5: the user client PianoCameraUserClient (...)` and `plan: c3r,c3rs,c3f (...)` at
start; the survey as usual; cae's plan with its lines (above) and `plan: 3 of 3 run`; then `stage 7: level 5: ready for captures
(PianoCameraUserClient)`. Once launchd runs the job (about 30-60 s after XNU starts):
```
piano-camera-grab: --boot: waiting for PianoCamera's level 5
PianoCamera: level 5: capture 1: the front, the scene, exposure loop on (target 160)
PianoCamera: ... (c3f's lines: the controls, the ae samples, the frame, the power-down)
PianoCamera: stack: ... the least M at step S ...
PianoCamera: level 5: capture 1: front: 1 frames, our translating window, guard intact, means ../../../.., ae converged (exposure E gain G), power down complete; 7490880 bytes kept (status 0)
piano-camera-grab: front: front: 1 frames, ...; exposure E gain G (x.xx); 3264x1836 stride 4080; means ../../../..; status 0
piano-camera-grab: front isp: 816x459 (scale 2) means r/g/b above black, white balance r/b, digital gain k -> /private/var/tmp/piano-camera-front.ppm
piano-camera-grab: t front 64x36 r0 p0 <hex> ...   (108 lines)
... the same for the rear (4080x3072, 1020x768, a 64x48 thumbnail: 144 lines)
piano-camera-grab: done
```
Then on the Mac: `python3 tooling/camera/console-thumb.py <the console log>` writes `front-1.png` and `rear-1.png`. Fail lines:
`piano-camera-grab: IOServiceOpen: 0x...` (the user client did not open: its class, or not root), `capture: 0x...` (kIOReturnBusy
0xe00002d5, kIOReturnTimeout 0xe00002d6: the kext's lines say how far the capture got), `status N` (the capture failed at step N),
no `piano-camera-grab` line at all (the job did not run: launchd, the seed, the trust cache). The PPM files stay in
/private/var/tmp for a later shell (`pianousb-shell`, ssh) until the reset.
Failure lines: `FAILED at step 303: ... no LOCK_DET within 1.5 ms` (PLL0: its MODE in `last value`; MXC's vote line above),
`FAILED at step 306: refused: ...` (the SMMU's state: report the survey's smmu lines), `FAILED at step 308: CSID-lite0 did not
reset`, `FAILED at step 320: no frame arrived` (report the `irq seen` and `csiphy1 status` lines: a CSI-2 RX error says the PHY saw
the lanes; nothing at all says the sensor did not stream or the PHY's settle/lane table; next: the scene `c3rs` with
`piano-camera-pattern=0`, then a longer `piano-camera-timeout-ms`), `guard DAMAGED` (the write master wrote past the frame: report
the written extent and the smmu fault line), `power down INCOMPLETE` / `buffer KEPT` (report the warnings). A hang after a `step 3xx`
line: report it (`piano_camera_stage` has the number). Frames that are not the sensor's: `stale BUF_DONE` above 0 (a BUF_DONE with
no frame time behind it), BUF_DONE times closer than ~33 ms, rows with `0 of 5100 bytes` (the write master wrote nothing there) or
a written extent of 0 with frames counted (BUF_DONE without data). An abort (`Unhandled implementation specific error`) in step
340: the last `write` line names the store; everything found was printed before it.

#### 8.3 Level 3 unattended?

**Yes, in the order of §8.1** (`c3rp` only after `c2r24` passed, then `c3r`, `c3rs`, `c3f`), with the residual risks below; no
step can damage hardware or leave persistent state. What it changes beyond level 2: CAMCC's PLL0 and the stream's clocks (camera
only, all taken back; PLL0's configuration words stay, as Linux's probe leaves them), GCC's camera HF AXI branch (if found off),
CSID-lite0, TFE-lite0's write master 0 and one CSIPHY (reset with TITAN_TOP's collapse), the sensor's own registers (its drivers'
tables, gone with its power), BCM MM1 on for the stream's duration, MXC at low_svs (as level 2), one free stream-match group and
one free context bank of the apps SMMU (after the stream: the stream made to fault first, every word restored as found where this
SMMU accepts the found value; on c1's SMMU the free group's S2CR stays at fault and the bank's CBAR/CBA2R at our stage-1 words,
translation off: both still free for every plan here; the next reset restores the hypervisor's own view in any case), and 16 MiB
of contiguous memory. It does not vote MMCX (the boot display's vote stays exactly), touches no other CAMSS block, no partition, not
the ADSP, the display, the torch or the battery. The stream is bounded (two frames by default, 3 s at most from stream-on, every wait
bounded), then everything is taken down in reverse.

Memory: on the tablet the route is our window (c1: no group for 0x1c00, unmatched streams fault): the write master can reach only
the buffer, so a wrong frame size or address faults in the SMMU (logged) instead of reaching XNU's memory; the guard reports an
overflow inside the buffer; the buffer is not freed unless the write master read back stopped and its clock stopped. Residual
risks: (1) a CAMSS register that stalls the bus because a clock or domain this level does not know of is needed (the model knows
Linux's clock lists; the hardware may want more): a hang until `piano-reset-after`/the Gunyah watchdog, a RAM boot leaves nothing;
`c3rp` meets every register access but the stream's first, so it goes first; (2) the SMMU group or bank the plan takes free is in
use by someone it cannot see (the same plan as PianoWifi's level 5 window and PianoVideo's bank; PianoWifi's ran on this tablet):
the symptom would be another device's DMA faults for the stream's few seconds; (3) MXC's DRV-2 vote goes to 0 at the end (as
PianoVideo's power-off does): nothing else natively votes it; (4) a sensor that streams in a way its tables do not describe: the
window bounds it; (5) an SMMU store the hypervisor refuses (c3rp/c3r: one did, the found S2CR): XNU's platform-error panic and
`MACH Reboot`, a reboot of a RAM boot, nothing persistent, everything found already logged (since the c3 fixes). The first streaming
run (`c3r`) is the first time anything natively drives CAMSS: attended is not required, but the webcam view of the panel is worth
keeping (the display should not change at all). **c3rp and c3r ran unattended on 2026-11-12** (§8.4): risks (1)-(4) did not happen
(no stall on any CAMSS access, PLL0 locked under MXC low_svs, the window took); (5) did, as a reboot.

#### 8.4 Results

**c1, 2026-11-12** (queue run 11:21-11:27, image 016d85c229315fe4; `logs/usb-console/20261112-112113-port0.txt`): no hang, `done: 166
MMIO loads, 0 stores`, 32 observer reads, 0 map failures. GCC: camera AHB 0x88000002 (off, hardware-gated), XO 0x88000000 (off),
MCLK-controller AHB 0x88000002 (off, hardware-gated), HF/SF AXI 0x8a200000 (off), QMIP 0x88000002; so CAMCC, the MCLK controller,
CCI0 and every CAMSS block "not read (GCC camera AHB off)". QUP2's vote 0x00f1009f, SE1 not clocked. Pins: all ten GPIO inputs,
pull-down, 2 mA (cfg 0x1; the egpio ones 0x801, not claimed by apps), none driven. Rails: every PPID at 0xc0 + n (owner EE 4),
the five sensor LDOs disabled, L3G 1200 / L1F 880 / L3I 880 mV enabled and ready, all cmd-db addresses found. SMMU: SCR0 0x002d0406,
IDR0 0x4c017e7f, IDR1 0x60000053: 127 groups (122 free), 83 banks, no group for 0x1c00..0x1c1f. What changed in response: §4.2
"After c1" (the hardware-gated rule; CAMCC's domains voted before its first access) and level 3's route (our window; §4.3 step 306).

**c1b, 2026-11-12** (image b48e4b39b7b0cd19; `logs/usb-console/20261112-124354-port0.txt`): passed. MXC voted (hlvl 2), GCC's three
branches enabled (both AHBs `88000003`: on, hardware-gated, idle; XO `08000001`), the first CAMCC and MCLK-controller readout under
XNU: every GDSC collapsed (`0222f801/04088000`), of the critical branches the GDSC and sleep clocks on (`08000001`) and DRV AHB/XO
off, every other branch off; MCLK0..7 RCGs `80000000/00100000`
(source 0, root off), branches `88000000`; then stopped at 203, 6 writes, `power down complete`, the votes withdrawn.

**c2r and c2r24** (17a1520a1f25330a, 5f6631cd1b8ec6ca; `20261112-125615`, `20261112-135100`): **passed**. `rear S5KJN1: chip ID 0x38e1
(expected 0x38e1): OK over CCI0 master 1 after 1 try` at MCLK 19.2 MHz (XO) and at 24 MHz (MCLK PLL0 locked); CCI0 HW_VERSION
`10070000`; the three rails at 1096/1800/2800 mV, read back, off again; 69 and 96 writes, `power down complete`. Open question 3
answered: the rear answers at 19.2 MHz.

**c2f** (7ef6c1a164b1194e; `20261112-125005`): `front OV32D40: FAILED at step 214: a clock branch did not run (... last value
88000000)`, powered down cleanly (26 writes, `power down complete`); both rails came up at 1800/1200 mV and went off. MCLK4's RCG
`80000000/00100000` and branch `88000000` read as MCLK1's in c2r. Cause (**inferred**, §4.2 "After c2f"): the front path enabled
neither GCC's camera XO (found `88000000`) nor TITAN_TOP, both on in c2r's working MCLK1 run; evidence: the two runs' words and
paths. Not the bus: step 214 comes before any I2C. `c3f` was not run.

**c3rp and c3r** (404d2ae0e77ac933, 08476bf2ebef917c; `20261112-143541`, `20261112-144121`; the console of each run in
`logs/native-runs/<ts>-loop/xnu-console.txt`). Evidence: every step from 300 to 312 ran with every write logged: the chip ID read
(the CCI queue's RD_DONE cleared, and level 3 goes on to 301 only when the ID matched), MM1 on, GCC's HF AXI, **CAMCC PLL0 locked**
under MXC at low_svs (open question 6), the five sources and eleven branches (each CLK_OFF cleared: no `FAILED at 304`), **no stall
on any CSID-lite0, TFE-lite0 or CSIPHY access** (open question 10: Linux's clock lists suffice), CSID-lite0's reset done, CSIPHY1
version `40010000`, the lane table (87 written, settle 29), the window applied (group 5, bank 81, 21 stores, all read back); c3rp
stopped before the stream-on table as asked (stop=312 runs the tables and controls; its step title names stream-on). c3r: the
sensor's 315 table writes and 5 controls in 66 ms (step 312 → 320), stream-on, **step 320 for 98 ms** (`.090` → `.188`), step 331
ran (so BUF_DONE was counted at least once and the write master read back stopped), 46 ms of statistics. Then both: step 340's
release, `write 0x15000c14 = 00020000`, `write 0x15000814 = 00000000`, `write 0x15000c14 = 0300006e`, **`Unhandled implementation
specific error`** (XNU's platform-error panic: an external abort or SError), `MACH Reboot`. Inferred: (a) the abort is the store of
the found S2CR (translate through bank 110 of 83): the line is logged before its store, the next store's line never came, the two
stores just before it reached the same SMMU with MM1 already withdrawn and were accepted; the hypervisor-mediated SMMU refuses a
configuration it does not have; (b) c3r's two BUF_DONEs were frames (98 ms is three frame times at 30 fps: the sensor's first frame
and the next), not an instant stale return (two polls would take 0.2 ms), but no frame number or byte of them reached the log; (c)
the missing chip-ID and frame lines are not a separate fault: level 3 printed its whole report, and level 2's line, only after the
power-down. Fixed: §4.3 "After c3" (the release's rules, the order, the report before the power-down, the diagnostics).

**c3rp rebuilt after the c3 fixes, 2026-11-13 00:06** (5ca512344610b166, main's KC; `logs/native-runs/20261113-000631-loop`):
back in ABL 29 s after XNU started. The survey ran as c3rp's of 11-12 (the same lines), then `step 300`, `step 201`, `votes:
mxc.lvl 0x300a0 ...` and the panic: `Invalid kernel stack pointer (probable overflow). at pc 0xfffffff009fda0f0, lr
0xa7c38c7009ef7714`, esr `0x96000047` (a data abort, a write, a level-3 translation fault), far `0xfffffff736fb4ca8`, sp
`0xfffffff736fb4ca0`; `MACH Reboot`. The live USB capture had stopped at the survey's `smmu:` line (the port went away), the
mailbox copy has the panic. Reading it (the kernel runs unslid, `atos` names both): pc is
`el1_sp0_synchronous_vector_long+0xf0`, the vector's `stp x0, x1, [sp, #0x8]` after `sub sp, sp, #0x350`, so the exception came
with SP_EL0 = 0xfffffff736fb4ff0, 0x10 below a 4 KiB page boundary; far = sp + 8 is that store, in the same unmapped page. The
first fault was therefore a store just below the stack's bottom (a 16 KiB stack at 0xfffffff736fb5000), which the vector's check
(SP within kstackptr - 0x4000) still let pass; its frame then faulted again below the bound, and that one is reported. lr (PAC
stripped) is `vm_map_store_lookup_entry`, x21/x22 and x23/x25 are 0xfffffff746240000 and 0xfffffff746250000: a 64 KiB range being
entered into a map, the size of apps DRV-2 (`kRscDrv2Bytes`), which PianoCamera maps right after the `votes:` line (the 11-12
runs printed `rsc: apps DRV-2 id 0x30800` there). **Cause (confirmed by the panic and the registers): the camera thread's 16 KiB
kernel stack overflowed**; the kext's own frames down to `mapRsc` were 13,456 bytes (thread 32, run 8,528, Stream::run 2,368,
up 32, Session::begin 2,000, mmUpdate 240, mmSend 176, mapRsc 80; the 14:35 build's 1,456 fewer left XNU's mapping path enough;
`check-kext-stack.py` on main's object: 15,200 at most anywhere since the c3 fixes, 12,672 before them), no other driver's change was involved (no vote, RPMh, SPMI or timer path: the fault is a
store into a stack guard page). Fixed: §4.3 "After the c3rp of 2026-11-13".

**cplan, 2026-11-13 00:56** (the stack fix's image, a25ccc68e3f9e91a; plan c3rp, c2fx, c3r, c3rs, c3f; the console in the main
session's capture): **all five ran, each with its power-down complete; the stack's least margin 12,792 of 16,384 bytes (at step
202)**. Confirmed on the tablet: c3rp stopped at 312 as asked (`smmu: group 5's S2CR left at fault`, `power down complete`, `buffer
freed`): the SMMU release fix of 11-12 works. c2fx: `front failed at step 214: a clock branch did not run` (the minimal path with
the camera XO: §4.2 "After c2fx"). **c3r: the rear's first frames**: two BUF_DONEs, the first 64 ms after stream-on (SOF +39.7 ms),
then 33.3 ms apart (30 fps); written 15,678,864 bytes, **stride 5104** (lines padded to 16 bytes: open question 7), the guard
intact, no SMMU fault; the colour bars **exact** (bands b0..b7 white, yellow, cyan, green, magenta, red, blue, black at 1023/0 per
position, which also confirms GRBG as the unflipped order). c3rs: four scene frames, means 64/64/63/64 (min 56-58, max 74-88: the
black level with read noise); c3f: **the front's first frames**, two at 3264x1836, stride 4080, the first 26.6 ms after
stream-on, 33.3 ms apart, means 64/64/64/63 (min 61, max 67-71). Why the scenes are black: §4.3 "After cplan" (the front: no
controls written, *inferred* the cause; the rear: *inferred* facing the desk). Next: `cae`.

### 9. Fallback

Without `piano-camera` nothing is mapped. A refusal writes nothing for that sensor. Any failure runs the full power-down. A
system sleep during a sequence waits for its power-down (the kext joins the power tree at level 2).

### 10. Open questions

1. CAMCC and the MCLK controller readable at the boot rails (MMCX on for the display; MXC unknown)? → `c1`: not readable at all
   (their GCC AHB off); level 2 enables the AHB and, for CAMCC, votes MXC first → `c1b`/`c2r`: **answered**, both readable then.
2. The rails' PPIDs (both page rules), their state at XNU time, the pins' states → `c1`: **answered** (§8.4).
3. Does the rear answer at a 19.2 MHz MCLK? → `c2r`: **yes** (and at 24 MHz, `c2r24`).
4. The front bus's pull-ups (the sensor's vddio, or always-on) → `c2f` (else `piano-camera-pull=1`); c2f stopped before the bus.
5. Stream 0x1c00's SMMU entry at XNU time; bypass allowed? → `c1`: **no entry** (unmatched streams fault): L3 takes its window.
6. The shared multimedia votes (MXC, MMCX, MM BCMs) between camera, video and display → **built** (§4.3.1); whether MXC at low_svs
   suffices for PLL0 at 1200 MHz → `c3rp`: **yes** (PLL0 locked).
7. Frame mode's line padding for 4080-pixel lines → **answered** (cplan's c3r, 2026-11-13): padded to 16 bytes, stride 5104.
10. Are Linux's clock lists all the CAMSS blocks need (no stall on a CSID-lite0/TFE-lite0/CSIPHY access)? → `c3rp`/`c3r`: **yes**.
11. The CSID-lite 980's RDI interrupt bits (SOF 12, EOF 9: inferred from the 680's layout at the same offset) → `c3r`'s per-frame
    lines (`stream: frame 1: SOF +.. EOF +.. BUF_DONE +..`).
12. What MCLK4 needs besides its RCG and branch: GCC's camera XO or TITAN_TOP (c2f had neither) → **answered** (cplan, 2026-11-13):
    not the camera XO alone (c2fx); TITAN_TOP and CAMCC's domains run it (c3f), which level 2 now always takes (§4.2 "After c2fx").
13. Which SMMU words the hypervisor refuses besides an S2CR naming a missing bank (c3r): the release keeps every found word that is
    not a valid configuration (§4.3 "After c3"); `c3rp`'s `left at` lines and its clean end confirm the rest.
14. The CSI2 RX status bits of the lite 980 (not named in the specification): `c3r`'s raw words (`first csi2-rx word`) with the
    frames' times.
8. Does sysextd activate an ad-hoc, trust-cached camera extension on 27 (C5)? → before L5.
9. QUP2 SE1's GENI firmware (protocol 3?) for a hardware I2C later → `c1`'s `qup2 se1` line (only when clocked).

### 11. Licence and the tables (owner decision, 2026-11-12)

The camss, sensor, CCI, clock, pinctrl drivers and the piano DT (GPL-2.0) are the specification only (addresses, fields, sequences,
timings); no code, comment or structure is copied; PianoCamera is BSD-2-Clause-Patent (`package/PianoCamera/UPSTREAM`). **The
sensors' register tables** exist only in those drivers. Owner's decision (2026-11-12): they are hardware data and are kept in this
repository as data: `data/camera/s5kjn1.tbl` and `ov32d40.tbl`, extracted by our own tool (`tooling/camera/sensor-tables.py`)
from the pinned driver files into our own format, pinned by `data/camera/MANIFEST` (file SHA-256 and every section's write count),
with the provenance (project, driver, commit, file hash) in `data/camera/README.md`; the build checks them and generates the C header
the kext reads. The CSIPHY lane table L3 needs is a PHY tuning table, not a sensor's; the owner's second decision of 2026-11-12 (PHY
tuning tables from the Linux drivers as data in their own directory, with a provenance note, nothing rewritten for licence reasons)
put it in `data/camera/csiphy-v2.4.tbl`, extracted by the same tool from `camss-csiphy-3ph-1-0.c` at the same pin. Per-unit data (this tablet's lens shading or OTP, if any is ever
read) is not committed. Ubuntu's TFE pixel-path programming, itself derived from Qualcomm's CamX settings code, is not used. The
camera extension (L5) uses only public SDK headers (CoreMediaIO, CoreVideo, IOKit, SystemExtensions); no Apple binary is read, no
vendor blob.
