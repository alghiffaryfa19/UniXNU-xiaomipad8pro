English | [简体中文](STATUS.zh-CN.md)

# Support status (rows up to 2026-12-01; reference build `w49-r5u6`, 2026-12-06)

One row per feature. Every status comes from a run on the tablet; host tests, analyses and "built, not run" work do not count.

- **Works (installed)**: verified on the system installed on the tablet's disk, booted from disk.
- **RAM only**: verified on a `fastboot boot` RAM image, not yet on the installed system.
- **Partial**: works, with the gaps named in the note.
- **Not yet**: not working, or never run on the tablet.
- **Built, tablet verification pending**: merged and host-tested, never run on the tablet.

## Reference build of v0.2.0-dp2: `w49-r5u6` (2026-12-06)

Both reference units (unit 1: 16 GB/512 GB, unit 2: 24 GB/1 TB) run `w49-r5u6`, built from one source tree. It is the
round-5 kernel collection plus the GPU temperature-sensor fault fix, the microphone boot argument and a new userland (Metal driver
NAM `bac0381f`, Turnip with a null-device guard, the on-screen-keyboard watcher and its setup fix, the 9 user agents as plain
LaunchAgents) — [release notes](release-notes/v0.2.0-dp2.en.md). **The feature rows further down were verified on earlier builds
(each names its build and date) and were not all re-run on `w49-r5u6`.** Where the checks of 2026-12-06 below disagree with a
row, the 2026-12-06 result is newer. `r5u3`/`r5u5` share `w49-r5u6`'s kernel collection.

| Check, 2026-12-06 | Result | Where |
| --- | --- | --- |
| Clean orderly reboots with the release kernel collection | ✅ PASS (6 clean second boots on unit 2, 2 on unit 1) | unit 2 `r5u3`-`r5u6`; unit 1 `r5u6` |
| On-screen keyboard without a keyboard | ✅ PASS: appears, minimizes, cannot be closed (back within 1 s); hides 0.44 s after a BT keyboard connects, back 0.36 s after it disconnects. Minor: our floating dot is not shown, the long-press close is unreachable | unit 1, `r5u6` |
| Built-in microphone records (after `piano-audio-mic-quad=0`) | ✅ PASS (two test tones +21.6 / +15.4 dB on unit 2, +26.2 / +12.4 dB on unit 1) | both units, `r5u6` |
| Speaker test tone; volume keys change the loudness | ✅ PASS (the earlier volume FAIL was a test artifact) | both units, microphone-measured |
| Bluetooth pairing (SSP), Bluetooth keyboard and mouse | ✅ PASS (the earlier pairing FAIL was the test peer's setup) | unit 2, `r5u5` |
| Pairing a new Bluetooth device after sleep | 🟡 can fall back to legacy PIN and fail; reboot first | unit 2, `r5u5` |
| Wi-Fi after wake; Wi-Fi off/on rejoin | ✅ PASS | unit 2 `r5u3`; unit 1 round 5 (11.5 s rejoin) |
| Electron/Chromium apps (VS Code, Chrome, Edge, Discord, Kimi Code, Antigravity), 2 launches each | ✅ GPU process up in 11/12 launches, 0 crashes; 0 recompiles on 2nd launch for VS Code and Chrome | unit 2, `r5u5` |
| SuperTuxKart race | ✅ full 3D | unit 2, `r5u5` |
| Chrome WebGL2 / WebGPU; Safari WebGPU | ✅ 47-49 fps / ~79 fps; ~37 fps; 0 GPU crashes | unit 2, `r5u5` |
| 15-minute everyday-use watch | ✅ no flicker or garbled frames, 0 GPU recoveries | unit 2, `r5u5` |
| Firefox 161 | ❌ FAIL (window stays blank, no crash) | unit 2, `r5u5` |
| Windowed OpenGL app | ❌ FAIL (`SIGBUS` at the first swap on the installed path) | unit 2, `r5u5` |
| OpenCL | 🟡 simple kernels PASS; non-constant intrinsic immediates fail (CL -48) | unit 2, `r5u5` |
| `pmset sleepnow` stays asleep | ❌ FAIL (wakes after ~2 s) | unit 2, `r5u3` |
| IR transmit | ❌ FAIL (refused safely) | unit 2, `r5u3` |
| Automatic brightness | ❌ FAIL (no ambient-light reading; manual brightness works) | unit 1, round 5 |
| Multi-hour soak on `w49-r5u6`; Bluetooth headphones (A2DP) | ⏳ pending tablet verification (the test peer cannot act as an audio sink) | — |

<img src="media/r5u6-09a-osk-lockscreen.jpg" width="480" alt="On-screen keyboard at the lock screen, unit 1, no keyboard cover">

Earlier state (2026-12-01): the installed daily build was the **c17.2 line (pass-7)**, written to the disk on 2026-12-01 and proven by real disk
boots with the owner's Data resumed: the quiet boot-selector firmware on `boot_a` (no-cover boot works), the c17.2
ESP and kernel collection, **120 Hz** daily default refresh (144 Hz opt-in), Night Shift, DPU M2 clean-skip, Disk M5
write-back plus M4 Data concurrent mode, USB debug TX flow control, and charging to full on the battery-driven
policy (the 80/75 % hold is retired). The **c17.3 release candidate** is built and passed its rehearsal on a
simulated tablet; it was installed on the reference unit late on 2026-12-01 but its post-install verify is
not yet clean (6 PASS / 2 FAIL / 1 SKIP — the bar is 8 PASS / 0 FAIL); everything it adds (the in-macOS OS
switch, Startup Disk, the Windows picker, the IR transmit refusal guard — transmit itself still broken,
event-driven charging, boot-args governance) is **built, tablet
verification pending**. Native panel sleep and dynamic refresh switching stay off. "Verified" names the build and
date of the run that showed the result. Daily results are in [results-2026-12-01.md](results-2026-12-01.md),
[results-2026-11-30.md](results-2026-11-30.md) and the earlier `results-*.md` pages. Open problems in user words:
[known-issues.md](known-issues.md).

On November 28, `v13.1y12x` Round 1 failed in early boot because an external `FMT_BINARY` build emitted `bplist00`
`__PRELINK_INFO`. Hard XML gates now cover KC build, ESP packaging and maintenance preflight. The replacement XML builds
and all changes merged after Run 5 are **Host-only (awaiting tablet qualification)**. Under the `OWNER-1037` hard hold,
the next gate is owner-led physical ABL fastboot recovery followed by a zero-write RAM smoke test.
[Failure, recovery and host progress](results-2026-11-28.md#installed-daily-and-recovery)

Under **`OWNER-1225` Round 1**, combined volatile-Data RAM qualification **`v131y12v-daily2`** passed (245 PASS / 0 FAIL)
and ESP-only install **`v13.1y12v`** (`inst-v131y12v-20261127-132723`, 77 PASS / 0 FAIL, post-install Safari 7/7 +
flags-free Chrome WebGPU 6/6, and clean 44 s cold disk reboot survival) promoted BH-2 `0076-opt` and emission-free SE15
IR to disk (`v13.1y12u` rollback ready). M5 panel sleep stays **KEEP HOLD** after one-variable `v131y12u-m5ab1` (`0x1f7`
to `0x1f3`, 131 PASS / 0 FAIL) cleared host interleave contention yet stayed optically dark.
[Installed v13.1y12v](results-2026-11-27.md#installed-v131y12v-esp-only-update-post-install-webgpu-and-cold-reboot-check-owner-1225-round-1) ·
[Combined RAM qual](results-2026-11-27.md#combined-v131y12v-ram-qualification-v131y12v-daily2)

The slot A switcher (`OWNER-1038`) cold-booted directly from disk into installed **v13.1y12u** and **v13.1y12v**.
B7 Phase-U Arm 1 closed (`v131y12u-usb-phaseu2`, 127 PASS / 0 FAIL), B3 auto-rotate passed 4-angle C920 + live SSC on
RAM (`v131y12u-b3-rot1`, 104 PASS / 0 FAIL), and RAM16G GPU tier passed mode 1 & mode 2 (`tier4` 130/0, `tier4-m2`
132/0) ahead of Round 2 (`v13.1y12w`, expanded under `OWNER-1355` to include video `region0`).

✅ fully supported · 🟡 partial / in progress · ❌ not supported

| Feature | Status | Verified (build, date) | Note |
| --- | --- | --- | --- |
| Boot from disk, persistent install | ✅ Works (installed) | c17.2 pass-7, 2026-12-01 | The installed line is **c17.2 (pass-7)**, written on 2026-12-01 with per-write backup, SHA-256 read-back and cold-boot verification, owner Data resumed; disk boots are proven daily on hardware. The c17 line's earlier disk-boot failure (pass-5b) was root-caused to an IR driver data abort and rolled back the same day. [December 1 results](results-2026-12-01.md) |
| Boot menu / selector | ✅ Works (installed) | quiet selector, 2026-12-01 03:39 | The firmware boot selector on `boot_a` picks the OS at power-on; the quiet build boots even with the keyboard cover detached, verified on hardware. |
| Display | ✅ Works (installed), 120 Hz | installed v13.1y12u, 2026-11-27 · RAM v131y12u-daily1 and m5ab1, 2026-11-27 | Daily **v13.1y12u** runs fixed **120 Hz** dual-link scanout (`120.016 Hz`), **DPU M2** WC clean-skip (`piano-dpu-clean-skip=1`, 6,177 flips with 3 init cleans, 0 underruns, max latch `8.375 ms`), **Night Shift** DSPP0/1 PCC routing ON (`native-gop-display-night-shift=1`), and native screenshots. Combined RAM `v131y12u-daily1` verified unlocked Night Shift `off→warm→off` (0 apply failures, `1.000/0.999/0.999` restore) and 100% M2 skip under 120 Hz with live C920 optical checks (`transient_frames=0`). Native panel sleep stays off (`piano-dpu-panel=0`, M5 **KEEP HOLD** after `v131y12u-m5ab1` cleared `CMD_MODE_EN` contention yet stayed optically dark at `YAVG 21.5`). [Installed v13.1y12u](results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [Combined RAM qual](results-2026-11-27.md#v131y12u-daily1-2026-11-27) · [M5 wake results](results-2026-11-27.md#v131y12u-m5ab1-2026-11-27) |
| 120 Hz / 144 Hz | 🟡 Works (installed) at 120 Hz; 144 Hz opt-in | installed v13.1y12u, 2026-11-27 · RAM m120c-144, 2026-11-26 | **120 Hz** is the daily default on installed **v13.1y12u** (`piano-dpu-modes=120`, `120.016 Hz` verified on both links, `IOMFBDisplayRefresh` all 6 fields exact, 0 underruns, survives reboot, `OWNER-0748`). **144 Hz** remains opt-in (`144.146 Hz` RAM-verified on `m120c-144`, 0 underruns). High-refresh app presentation cadence (`pipe120` fallback 511/511, 50.71 callbacks/s, zero `presentedTime` on `v131y12t-m120d`) remains **HOLD** for follow-up analysis. [Installed v13.1y12u](results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [120 Hz RAM results](results-2026-11-27.md#120-hz-pipe--presented-time-probe-ram-v131y12t-m120d) |
| Touch screen (native) | ✅ Works (installed) | v13.1y12l, 2026-11-26; gestures on RAM touch-native3, 2026-11-23 | A native built-in Touch Screen bound to the display: tap, long press (right click), pan and scroll in scroll views, pinch, rotate, smart magnify, palm rejection, 90 degree axes (44/0 on RAM). Installed: published from boot and acquired by the system. Long use by hand on the native path is pending. |
| Keyboard cover and trackpad | ✅ Works (installed) | owner hands-on, v12, 2026-11-19; v13.1y12l, 2026-11-26 | Typing and the trackpad work; the cover is known to the login window. |
| Wi-Fi | 🟡 Works (installed), partial | v13.1y12l, 2026-11-26; v13.1x, 2026-11-21 | Joins at boot (WPA2, DHCP, DNS); radio off/on from the switch rejoins; a forced link loss rejoins within seconds; country code set. Pending: joining by clicking a network row by hand, auto-rejoin after a hotspot goes away and comes back, and a multi-access-point office network. On the c17 line the link caps at 20 MHz on VHT routers (2026-12-01) and LAN peers need the per-app Local Network grant. [Known issues](known-issues.md) |
| Bluetooth | 🟡 Partial | board NVM fix + A2DP on installed `combined4`–`combined6`, 2026-11-29 · owner rows 2026-11-30 | Link and HID input work against a Linux test peer on the installed system: LE reports, GATT, a Classic bond, HID keyboard/mouse input, and A2DP streaming with 0 missing packets (the deaf receiver came from the generic NVM; the board file is loaded instead). Known issues from the owner's 2026-11-30 check: A2DP plays the right channel in both ears, the HFP call mic is near-silent, and the owner's own keyboard/mouse/headphones have never been paired. Reconnect after sleep is open. [Bluetooth results](results-2026-11-29.md#bluetooth-board-nvm-fix-installed) · [Known issues](known-issues.md) |
| Speakers | ✅ Works (installed) | v13.1u, 2026-11-21 (audible tone); v13.1y12q, 2026-11-27 (`inst-y12q-obs6` active duplex) · RAM v131y12u-ram2, 2026-11-27 | Playback, volume and mute work. Speaker protection at gain 243 and the stock Dolby "Movie" processing run on the DSP. Installs stay silent unless explicitly exercised. On installed `v13.1y12q` (`inst-y12q-obs6`), concurrent `afplay` playback during mic capture completed cleanly (`underruns=0`, `failed=0`, `fallbacks=0`, volume/mute restored). The opt-in silent `spk-probe1` passed two consecutive RAM qualifications (4/4 amps `ok` at 25.0 °C, powered down). [Installed duplex results](results-2026-11-27.md#installed-microphone-and-active-duplex-inst-y12q-obs6) · [Silent probe results](results-2026-11-27.md#second-silent-speaker-and-emission-free-ir-passes) |
| Microphone | ✅ Works (installed) | installed v13.1y12q (`inst-y12q-obs6`), 2026-11-27 · RAM y12t-obs1, 2026-11-27 · noise reduction on RAM mic-ns4b, 2026-11-23 | Installed audio exposes raw `"Mic"` (default input) and `"Mic (noise reduced)"` (RNNoise). On installed `v13.1y12q` (`inst-y12q-obs6`, zero TCC bypass), direct capture passed quiet floor (`-44.45 dBFS`), exact-zero hardware mute (`0` nonzero samples over `3.13 s`), and active concurrent Speaker+Mic full-duplex (`994.93 Hz`, `28.16 dB SNR`, `-4.26 dBFS`, `0` clipped samples, `63 dB` pre/post contrast, clean cold `mic release`, with a one-time `37 ms` FIFO gap at cold speaker open under `duplex-hold=0`). RAM `y12t-obs1` also passed calibrated −36 dBFS AVFoundation recording and C920 playback. Hands-on QuickTime / Voice Memos GUI prompts remain optional owner checks. [Installed mic & duplex](results-2026-11-27.md#installed-microphone-and-active-duplex-inst-y12q-obs6) · [Mic RAM results](results-2026-11-27.md#calibrated-microphone-and-c920-playback) |
| Cameras: Photo Booth | ✅ Works (installed) | v13.1y12l, 2026-11-26 · camera switch on the installed line, 2026-12-01 | Live front preview with no prompt; the effects grid opens. On 2026-12-01 the first camera open and the first front/back switch ran clean on the installed system (192 frames, 0 drops); switching cameras again inside Chrome fails (known issue). [Known issues](known-issues.md) |
| Cameras: QuickTime | 🟡 Partial | v13.1y12l, 2026-11-26 | 10 s H.264 movies from the front and rear cameras record (AVFoundation, the QuickTime High preset). A New Movie Recording saved and played back by hand is pending. Encoding is in software. |
| Cameras: FaceTime | 🟡 Not yet verified | permissions pre-granted, v13.1y12l, 2026-11-26 | Both cameras are listed and FaceTime has Camera and Microphone access; a FaceTime self-view has not been checked. |
| Charging: 5 V | ✅ Works (installed) | v13.1y12u, 2026-11-27 · v13.1y12d, 2026-11-24 | Up to 3 A from a 3 A source (`ICLReadback=3000 mA`, `AppliedFCC=1500 mA`). On the Mac mini 5 V USB-C port, hardware AICL holds `1650 mA` (`IBUS=1644 mA @ 4.72 V`, `7.77 W` in), delivering **`+2.0–2.7 W`** (`+514 to +701 mA`) net positive battery charge awake and with display off + Low Power Mode. [Charging measurements](results-2026-11-27.md#live-5-v-usb-c-charging-and-low-power-check) |
| Charging: PD 9 V (buck) | ✅ Works (installed) | v13.1y12d, 2026-11-24 | On by default. Fixed 9 V PD on the stock charger: 9 V / 1.6 A (about 14 W, the current the charger firmware requests, as on Ubuntu). PPS 9 V (up to 2.5 A) is built but not run. |
| Charging: 80 % hold | ✅ Retired | battery-driven full charge, installed line, 2026-11-29 | The 80/75 % hold is retired: the battery charges to full on the battery-driven policy. Charging edge cases (stuck "AC attached; not charging", fast-charge under load, chargers that never negotiate PD) are known issues verified 2026-12-01. [Known issues](known-issues.md) |
| Charging: charge pump / MiPPS | 🟡 RAM only | `v131y12x-cp-mipps5`, 2026-11-28 | Run 5 auto-armed (`ARM=1`, `HealthEnabled=0`) and measured **+26.3 W net into the cells** (+6600 mA at 3989 mV, VBUS 8.69 V, 0 faults), verifying the `BUSOCP` live-IBUS fix. The 54 s `CpMcaPpsAck` lease fix (`b57b53a1`/`7d3fd2e9`) is **Host-only (awaiting tablet qualification)**. The installed daily keeps the pump off. [Run 5](results-2026-11-28.md#ram-only--mipps-charge-pump-run-5) |
| Battery percentage | ✅ Works (installed) | installed v13.1y12u and RAM v131y12u-daily1, 2026-11-27 | The installed system shows battery percentage and power state. |
| Battery health (BH-2) | ✅ Works (installed, Path A volatile NVRAM) | installed **v13.1y12v**, 2026-11-27 | Promoted to disk under `OWNER-1225` Round 1 (`inst-v131y12v-20261127-132723`, `post-y12v-20261127-134331`, and clean cold reboot `reboot-verify-20261127-135722`). `0076-opt` (`ArmDTPlatform::excludeList() = "('options')"`) resolves `IODeviceTree:/options` to `IODTNVRAM` with all 6 sibling DT nodes preserved; unmodified 27.3 `powerd` writes & reads back `battery-health` JSON with `0` errors across install (`0/882`) and post-reboot (`0/655`), and `system_profiler SPPowerDataType` reports `Cycle Count: 122`, `Condition: Normal`, `Maximum Capacity: 96%`. Cross-reboot durable persistence via `IONVRAMController` (Path B) remains **HOLD** separately. [Installed v13.1y12v](results-2026-11-27.md#installed-v131y12v-esp-only-update-post-install-webgpu-and-cold-reboot-check-owner-1225-round-1) · [NVRAM design](drivers/power-bh2-powerd-analysis.md#durable-nvram-persistence-design-post-v131y12u-bh2-opt1) |
| Sleep and wake | 🟡 Partial | v13.1y12m, 2026-11-26 (installed policy and RAM checks); RAM v131y12t-qual1, 2026-11-27 | The v13.1y12m checks recorded Wi-Fi and USB recovery and return to the lock screen after wake. The installed build arms the cover and power-key policy. The latest RAM qualification passed suspend-to-idle with timer wake and simulated power-key and lid policies. Earlier RAM checks covered charging with the lid closed (locks without suspending) and simulated power-key sleep and wake. The physical power key and closing the cover on battery still need attended checks. Installed line (owner, 2026-11-30): battery sleep needs `pmset -b relative wake N`, the lid does not sleep, and panel wake after display sleep can be grey/frozen until reboot. [Known issues](known-issues.md) |
| Brightness: manual | 🟡 Partial | keys on installed v12, 2026-11-19; slider path on v13.1i | Brightness keys work. The slider path through the system's brightness control works; a hand drag in Control Center is pending. |
| Brightness: automatic | ✅ Works (installed) | v13.1y12l, 2026-11-26 | The light sensor drives automatic brightness; manual moves do not end automatic mode. A real light-change span is pending. |
| GPU: Metal (Adreno 830) | ✅ Works (installed) | v13.1y12l, 2026-11-26 | Our Metal plug-in runs WindowServer, the desktop and apps; ImageIO, Core Image on Metal, MetalKit texture loading and Quick Look thumbnails pass: 30 of 30 graded paths, including the 4032-pixel Core Image and HEIC texture paths that ran out of memory before; Preview opens a 4032-pixel photo. |
| GPU: paged memory | ✅ Works (installed) | v13.1y12l, 2026-11-26 | 4 KiB paged GPU memory (cap 7168 MiB, no fixed pool), no refusals, no page faults; hang recovery by replay on by default. |
| GPU: Android-level frequency curve | ✅ Works (installed) | v13.1y12q, 2026-11-27 · v13.1y12l, 2026-11-26 | Android's 14-level GPU table up to 1100 MHz, with skin and thermal limits and a KGSL-style governor, plus the Android CPU table. The installed 10-minute Metal 3D run averaged 59.98 fps at 967–1050 MHz with 0 GPU faults. FPS measures Metal completions (`presented=0`). [Sustained Metal 3D results](results-2026-11-27.md#sustained-metal-3d-installed-v131y12q) |
| GPU: 4 GiB windows | ✅ Works (installed) | v13.1y12l, 2026-11-26 | 64 client windows of 4 GiB in a 256 GiB aperture, 1 GiB per object, no GPU open refused. Fixes the Core Image 4032-pixel out-of-memory paths (Metal image check 30/30). |
| Safari: WebGL 2 and WebGPU | ✅ Works (installed) | v13.1y12o, 2026-11-26 | WebGL 2 and WebGPU passed again. On v13.1y12m, the WebGPU adapter was "adreno" and the test page ran at about 52 fps with correct readback. |
| Safari: hardware video decode | ✅ Works (installed) | v13.1y12o, 2026-11-26; v13.1y12i, 2026-11-25 | H.264 up to 1920x1088 decodes on the Iris video core. The 1080p test again reported zero dropped frames. |
| Safari: HEVC and 4K | ✅ Works (installed), software | v13.1y12j, 2026-11-25; HEVC replayed on v13.1y12o | HEVC 2160p 600/0 at 29.9 fps and H.264 2160p 591/5 on v13.1y12j, in Apple's software decoders. VP9 and AV1 are not supported. |
| Chrome: GPU acceleration | ✅ Works (installed) | v13.1y12q, 2026-11-27; v13.1y12o, 2026-11-26; earlier tests on v13.1y12m and v13.1y12l | Flags-free WebGL 2 measured 37.89 fps at 3200 × 1738 through ANGLE Metal (Adreno 830, `GraphiteDawnMetal`). Chrome played H.264 and HEVC at 1080p and 4K and VP9 and AV1 at 1080p with 0–1 dropped frames. HEVC went through VideoToolbox. The run recorded zero crashes, PianoA830 failures or sandbox denies. Earlier checks with the GPU sandbox on covered GPU compositing, canvas 2D at 56 fps and scrolling at 60 fps with no frame over 34 ms. Chrome can exhaust the RAM-backed Data disk on RAM boots. |
| Chrome: WebGPU | ✅ Works (installed) | v13.1y12u, 2026-11-27; v13.1y12q, 2026-11-27; v13.1y12o, 2026-11-26 | Verified again on installed **v13.1y12u** (`post-y12u-20261127-100037`): without GPU, WebGPU or sandbox flags, 6/6 contexts opened on `qualcomm` / `adreno-8xx` (`fallback_adapter = false`), with correct compute and exact offscreen and canvas `bgra8unorm` pixel readback, WebGL `37.4 fps`, 0 context/ring/transfer errors, 47-bit user VA (kernel patch 0075), and 17/17 Chrome processes in secure V8 sandbox mode (bucket 0, 1152 GB reservation). |
| Video playback (QuickTime) | ✅ Works (installed) | installed v13.1u/v13.1x, 2026-11-21 · installed v13.1y12u & RAM v131y12u-daily1, 2026-11-27 | AVC High and HEVC Main10 decoded in hardware; about 100 s each with 0 transient or dark frames on the webcam. The VideoToolbox pending-cancel fix (`a426ce70`) is now carried on installed **v13.1y12u** after passing `video-v6 --qualify` 13/13 (`V6_TOOL_EXIT=0`, 4/4 terminal `Demt`, `encs=0`) across consecutive RAM runs including `v131y12u-daily1`. [Combined RAM qual](results-2026-11-27.md#v131y12u-daily1-2026-11-27) |
| Energy modes | 🟡 Partial | v13.1y12l, 2026-11-26 | Low Power, Automatic and High Power (the daily setting) set with `pmset` reach the power and thermal policy. The picker in System Settings is not verified by hand. |
| Login window idle CPU | ✅ Works (installed) | v13.1y12l, 2026-11-26 | Fixed: an audio daemon looped at the login window (about 1.3 cores); it is now held until the login. |
| App launches | ✅ Works (installed) | v13.1y12l, 2026-11-26 · app suite on the installed line, 2026-12-01 | Calculator, TextEdit and Notes open their first window in under 2.5 s. On 2026-12-01 a cold-launch suite of built-in apps (Notes, Maps, Photos, the App Store and more) and Chrome/Edge passed on the installed system. Not working (known issues, 2026-11-30): VLC (no OpenGL/CGL), Blender (Metal SIGSEGV), Telegram and Zoom (refused metallibs), IINA (stalls); Chromium-family helpers crash on the 4 KiB kernel pages. [Known issues](known-issues.md) |
| USB debug (console, root shell, ssh) | ✅ Works (installed) | installed v13.1y12q and RAM v131y12t-qual1, 2026-11-27; installed v13.1y12q, 2026-11-26 | USB-C debug console, root shell and SSH over the cable work. Patch 0076 lets the shell read boot arguments past the legacy 1024-byte cut. TX flow control is on by default since v13.1y12q and was active on the November 27 disk check. The November 27 RAM matrix passed 66/66 exact transfers with zero driver drops. |
| OS switcher (Android / macOS) | 🟡 Partial (slot A deployed, macOS disk boot verified) | installed `v13.1y12u`, 2026-11-27 | `OWNER-1038` deployed Magisk `init_boot_a` (`dce4a752…`), Android `vendor_boot_a` (`99ef425b…`) and locally AVB-signed selector `boot_a` (`ef51f723…`) on slot A. SHA-256 verified both the pre-write backups and whole-partition read-backs. A cold disk boot (`fastboot reboot`, zero `fastboot boot` for this check) went directly into installed `v13.1y12u` (SSH in 13 s, 120 Hz, Night Shift and DPU M2 active, Data resumed with Disk M5 write-back). Unlocked ABL was reachable, slot A was marked successful, and rollback is ready. Interactive switching to Android and `piano-bootflag-write=1` remain untested. Boot-flag writes default to off. [Switcher install](results-2026-11-27.md#os-switcher-three-partition-install-and-cold-disk-boot-owner-1038) |
| USB host / OTG (B7) | 🟡 RAM-only Phase-U Arm 1 CLOSED | RAM `v131y12u-usb-phaseu2`, 2026-11-27 | `v131y12u-usb-phaseu2` (`9ce65286`, 127 PASS / 0 FAIL) closed both Phase-U Arm 1 findings: unbroken ≤220 B `real loan armed` line (`IOLog` wrapping) and **0** transient `fresh 0` UCSI dips across 33 consecutive snapshots (`PIANO_USBC_NOTIFY_GRACE_MS=1000`, `ChargePolicy` fail-closed untouched), alongside 427-slot `PianoXhciHost`, sole shared SMMU S1 READY, unbroken `pianousb-shell`, `OwnBusGuard=1`, 80/75% + CP OFF, 0 host transitions/nubs/SMMU faults, and `PianoTouch` + `PianoBluetooth` coexistence. Phase-U U3 diagnostic loan & recovery is in qualification; VBUS under load and UFP peripheral enumeration remain **`needs-owner-attended`**. [Phase-U results](results-2026-11-27.md#b7-usb-c-host-phase-u-arm-1-fix-verification-v131y12u-usb-phaseu2) |
| External display (USB-C DP) | ❌ Not yet | none | Opt-in DP 1.4 link training and EDID/4K60 checks are **Host-only (awaiting tablet qualification)**. |
| Auto-rotate and other sensors | 🟡 Auto-rotate ✅ Works (installed); other sensors partial | owner hands-on, installed line, 2026-11-30 · RAM `v131y12u-b3-rot1`, 2026-11-27 | Auto-rotate is verified working by the owner on the installed system (2026-11-30), after the RAM qualification (104 PASS / 0 FAIL: 4-angle optics, live SSC accelerometer, `PianoTouch` `axes=panel`). The light sensor works on disk. The `sens-amd` sensor lane is merged default-off and has never run on the tablet. [B3 RAM results](results-2026-11-27.md#b3-auto-rotate-4-angle-c920--live-ssc-qualification-v131y12u-b3-rot1) |
| Hardware video encode (Iris VPU 3.5) | 🟡 RAM-only E1 self-test PASS (480p & 1080p) | installed `v13.1y12q` · RAM `v131y12u-e1fix1` and `v131y12u-e1-1080p`, 2026-11-27 | Installed recordings use software encoding; daily `v13.1y12v` keeps `piano-video-enc=0` and empty VT encoder inventory (`encs=0`). Opt-in RAM E1 kernel self-tests passed H.264 hardware encode at **640×480@30** (`v131y12u-e1fix1`, 105/0, `22,439 B`, `314 ms`, PSNR-Y 51.6 dB avg) and **1920×1080@30** (`v131y12u-e1-1080p`, 113/0, 14 entries `56,180,736 B`, `88,882 B`, `358 ms`, PSNR-Y 44.3 dB avg), each followed by same-boot 13/13 AVC decode on the resident Iris core. VideoToolbox encoder registration (E2+) remains **HOLD**. [480p E1](results-2026-11-27.md#v131y12u-e1fix1-2026-11-27) · [1080p E1](results-2026-11-27.md#v131y12u-e1-1080p-2026-11-27) |
| IR blaster, stylus, torch | 🟡 IR receive driver ✅ ready (reception unconfirmed); IR transmit ❌ not fixed on the installed candidate either; torch host-verified; stylus ❌ | IR RAM run, 2026-12-01 13:47 · installed c17.3 candidate survey, 2026-12-01 17:0x · torch host 400 mA configured, 2026-11-27 | IR **receive**: the driver comes up clean on the installed line (`ready: GENI SE15 at 1920000 Hz`), but no actual reception has been captured on hardware yet. IR **transmit still does nothing on the installed c17.3 candidate** (surveyed 2026-12-01 17:0x): SE15's FIFO interface is firmware-disabled (`IF_DISABLE=1`), so the refusal guard rejects sends instead of hanging the machine; the transmit path that would actually work (GPI DMA) has not landed. Torch: 200 mA per channel (400 mA total) configured with temperature guards, host-verified; an attended lit test is pending. Stylus remains unsupported. [December 1 IR run](results-2026-12-01.md) · [Torch checklist](drivers/torch.md#attended-t4-ram-qualification-checklist) |
| Memory (16 GB) | 🟡 Partial (GPU tier mode 1/2 + HEVC mixed arena RAM PASS) | installed v13.1y12v · RAM `ram16g-hevc1`, `tier4`, `tier4-m2`, 2026-11-26–27 | Installed daily **v13.1y12v** uses 13 GiB (13310 MiB). On RAM, both `piano-gpu-tier=1` (`tier4`, 130/0) and `piano-gpu-tier=2` (`tier4-m2`, **132 PASS / 0 FAIL**) passed with 870 MiB `region1`, `piano-tier-workload` `0→126→0 MiB`, `video-v6 --qualify` 13/13, Metal Image 30/30, `PianoGpuBench` 60 fps, Safari WebGPU + H.264 1080p, and 322-slab EFI audit (`0` MiB firmware released); `ram16g-hevc1` passed 24/24 golden 4K Main10 frames on the 684 MiB mixed `region0`/XNU arena. Under **`OWNER-1355`**, Round 2 (`v13.1y12w`) combines `0077 + 0076-opt`, GPU tier `region1`, and video `region0` for combined RAM + `>=960 s` soak qualification. [RAM16G mode 2](results-2026-11-27.md#ram16g-private-gpu-tier-mode-2-qualification-v131y12u-ram16g-tier4-m2) · [Extra-RAM GPU tier](drivers/ram-extra.md) |
| Internal storage (UFS) | ✅ Works (installed) | installed v13.1y12u, 2026-11-27; scratch-window A/B & power-cut tests, 2026-11-26–27 | Installed **v13.1y12u** runs **M4 concurrent mode** (`mode=concurrent depth=8`) **plus Disk M5 write-back** (`data-store-write-back=1`, `OWNER-0748`, after a fresh SHA-256 read-back verified owner Data backup): live disk boot logged `write_back=1`, `fua=0`, `cached=31,298` (`~27.9 µs` mean write), `flushes=1,311`, `errors=0`, and survived a clean reboot (`cached=3,966`, `flushes=137`, `errors=0`). Earlier A/B measured 4.9×–5.6× random-read IOPS (M4), 1.71×–4.12× write throughput and 42%–58% lower sync p50 (M5-wb), and 32/32 power-cut durability. `data-store-queue=0` stays off (unsuitable). [Installed v13.1y12u](results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [Scratch-window results](results-2026-11-27.md#disk-m5-scratch-window-ab) |
| Fingerprint, NPU | ❌ Deferred | host tests only, 2026-11-30/12-01 | No Secure Enclave (no Touch ID); no Core ML backend on this SoC. The NPU/CDSP lane is host-tested only and is excluded from the c17 release (a kernel-collection packing regression blocks it). |

## Known gaps

The complete open-problem list, each entry with its newest evidence date, lives in
[known-issues.md](known-issues.md). Headlines (all verified on the installed line):

- GPU throttle latches: after heat or a long sleep the GPU can sit at ~342 MHz until reboot (guards installed,
  tablet checks pending) — 2026-12-01.
- Safari video at ~90 fps with "vsync failed"; composition delivers ~60 new frames/s against the 120 Hz scanout —
  2026-12-01 / 2026-11-29.
- Wi-Fi caps at 20 MHz on VHT routers; LAN peers need the per-app Local Network grant — 2026-12-01.
- Sleep: battery sleep needs `pmset -b relative wake N`, the lid does not sleep, panel wake can be grey until
  reboot — 2026-11-30.
- Charging edge cases: stuck "AC attached; not charging", 67 W fast charge under load, chargers that never start
  USB-PD — 2026-12-01.
- Idle drain: ~1,100 wake-ups/s — 2026-12-01. Boot clock starts ~12 days early and Apple account services can
  busy-spin after it — diagnosed read-only 2026-11-30.
- IR transmit does nothing (fix in the uninstalled RC); BT audio channel mix and HFP mic level; VLC / Blender /
  Telegram / Zoom / IINA; Chromium helper crashes on 4 KiB pages.
- USB host / OTG (B7) VBUS under load and UFP peripheral enumeration remain `needs-owner-attended`.
- External display, stylus, VP9/AV1 decode, 10-bit encode, NPU/CDSP: untested or excluded from this release.
- **Install on other units is not supported yet** (write tooling pinned to the reference unit); the c17.3 RC has
  never booted on real hardware. [Quick start](quick-start.md).

## Showcase

Screenshots and short clips of the features above, taken on the tablet itself (native screen captures). Webcam footage is used
only where the physical view matters (rotation, touch). Every file is reviewed frame by frame before it is published: network
names, account names, notifications, serials and personal content are blurred or cropped, and metadata is stripped. The sources
of each file are listed in [media/SOURCES.md](media/SOURCES.md).

| Scene | Media | Status |
| --- | --- | --- |
| Safari video playback, a 12 s clip (24 native frames, 0.5 s apart) | <img src="media/y12m-safari-video-clip.gif" width="320" alt="Safari video clip"> | ✅ native capture, v13.1y12m |
| About This Mac (Snapdragon 8 Elite, 13 GB visible, macOS 27.3) | <img src="media/y12m-about.jpg" width="320" alt="About This Mac"> | ✅ native capture, v13.1y12m |
| Displays settings (built-in display, brightness, True Tone, Night Shift) | <img src="media/y12m-display-settings.jpg" width="320" alt="Displays settings"> | ✅ native capture, v13.1y12m |
| Battery settings (charging, Energy Mode High Power) | <img src="media/y12m-battery-settings.jpg" width="320" alt="Battery settings"> | ✅ native capture, v13.1y12m |
| Desktop with Finder (Applications) | <img src="media/y12m-finder.jpg" width="320" alt="Desktop with Finder"> | ✅ native capture, v13.1y12m |
| Activity Monitor (disk view) | <img src="media/y12m-activity-monitor.jpg" width="320" alt="Activity Monitor"> | ✅ native capture, v13.1y12m |
| Metal 3D demo (GPU benchmark scene) | <img src="media/y12m-metal.jpg" width="320" alt="Metal 3D demo"> | ✅ native capture, v13.1y12m |
| Safari playing a test video (hardware decode) | <img src="media/y12m-safari-video.jpg" width="320" alt="Safari playing a test video"> | ✅ native capture, v13.1y12m |
| Photo Booth live camera view | coming | native capture scheduled |
| Wi-Fi network list | coming | native capture scheduled (network names will be blurred) |
| Touch gestures (tap, pinch, rotate, scroll) | coming | the existing webcam recordings are out of focus; a new recording is needed |
| Rotation to portrait | coming | the existing webcam recordings are out of focus; a new recording is needed |
| Chrome with GPU acceleration | <img src="media/y12q-chrome-webgpu.jpg" width="320" alt="Chrome flags-free WebGPU on Adreno 830"> | ✅ native capture, v13.1y12q |
