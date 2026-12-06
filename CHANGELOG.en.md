[简体中文](CHANGELOG.md) | English

# Changelog

Format after [Keep a Changelog](https://keepachangelog.com/en/1.1.0/); versions are `MAJOR.MINOR.PATCH-dpN` (dp = developer
preview). Each entry says where it was checked: **verified on the tablet** (unit and date), **host / out-of-process only**, or
**pending tablet verification**. Full notes in `docs/release-notes/`.

## [v0.2.0-dp2] — 2026-12-06 (candidate, pre-release, source only)

Reference build `w49-r5u9d` (installed on both units late on 12-06). Details: [docs/release-notes/v0.2.0-dp2.en.md](docs/release-notes/v0.2.0-dp2.en.md).

Everything since the 2026-11-29 public source (the last push to GitHub), grouped by area (about 800 commits).

### Architecture changes

- **GPU work completion now arrives by interrupt.** The driver used to check on the GPU on a timer; now the GPU completion
  interrupt is attached and waits are woken by it, with a 1 ms safety poll kept. On unit 1 (round 5), 79 waits in 10 s ended on
  the interrupt and the rest on the safety poll (verified on the tablet, partly in effect).
- **Storage (UFS) completes by interrupt, hands commands off asynchronously and keeps up to 31 in flight.** Commands no longer
  spin while they wait. Measured on unit 2 with `w49-r5u6` (dskbench, 4 GiB, F_NOCACHE, Data volume, 12-06): sequential read 1 MiB
  QD8 ~4.4 GB/s, 4 MiB QD1 ~2.5-3.4 GB/s; sequential write 1 MiB QD8 ~3.8 GB/s; 4K random read QD32 ~110k IOPS (verified on the
  tablet).
- **The desktop goes straight to the display controller.** Each frame used to be copied by the CPU (~27 ms per frame); flips are
  now zero-copy (0 copies), and the panel paces at 120 or 60 Hz; after a reboot it measured 101.5 Hz with an 8.3 ms median frame
  time (verified on the tablet).
- **Video decodes straight into the app's picture buffer.** 4K video skips the intermediate copy (7068 frames written directly, 0
  copied, in a test), and the decoder's worker is woken by its own interrupt (direct output verified on the tablet; the interrupt
  wake not verified on its own).
- **The Metal driver runs on Vulkan (Turnip), and shaders compile in a separate process.** When one GPU app is killed, the fault
  stays with that app: the desktop does not go down and WindowServer keeps running (verified on the tablet, rounds 4-5, both units).
- **One source tree for both units, per-unit data read at boot.** The Wi-Fi MAC, speaker calibration and Data store location are no
  longer fixed in boot arguments or in the source; they are read from the unit's device tree and partition table at boot, and most
  boot arguments became code defaults (verified on the tablet: both units boot from one source with their own MACs).
- **Thermal protection no longer sticks on one bad sensor.** A failed zone among the eight GPU temperature sensors is dropped; at
  least 4 valid readings are required (clean boots verified on the tablet; a multi-hour soak not verified).
- **Other parts moved to interrupts:** touch, the keyboard cover, Wi-Fi (MSI-X) and temperature thresholds (on by default in the
  code; not verified on their own on the tablet; the temperature-threshold interrupt still falls back to polling when idle).

### GPU, Metal driver and Turnip

- Metal driver NAM `bac0381f`: Electron apps (VS Code, Discord, …) render on the GPU; the GPU process was up in 11 of 12 launches of
  6 apps (verified on the tablet).
- Shader cache kept across launches: VS Code and Chrome compile 0 shaders on the second launch; Edge, Discord and others still
  recompile some (verified on the tablet).
- SuperTuxKart and other Vulkan games keep their 3D objects (verified on the tablet).
- Shaders compile in the system's MTLCompilerService process instead of inside the app (verified on the tablet, 12-02).
- GPU fault containment: one app's page fault or hang affects only that app; a stuck GPU can be power-cycled to recover (the kill
  test verified on the tablet; page-fault recovery not verified on its own).
- Turnip fix for a NotificationCenter crash on a null device (out-of-process verified on the tablet).
- GPU frequency curve aligned with Android, with a 607 MHz floor on external power and in High Power mode (verified on the tablet,
  November).
- A larger GPU memory window (a 10.5 GiB paged window for WindowServer) (not verified on its own).

### Display

- 120/60 Hz dynamic refresh: 120 Hz while the picture changes, 60 Hz when it is still (verified on the tablet). TestUFO in Chrome runs at 120 fps (verified on the tablet, 12-06; Safari caps pages at 60 fps by default).
- Zero-copy flips; the CPU no longer copies the desktop (verified on the tablet).
- Night Shift and ColorSync colour tables (Night Shift verified on the tablet).
- Code for an external display (DisplayPort) next to the built-in 120 Hz panel is in the tree, but external displays are not supported in this release (not verified on the tablet).

### Video

- 4K60 AVC and HEVC Main10 hardware decode at 59.99 fps with 0 late frames (verified on the tablet, unit 2, 12-05).
- A corrupt picture drops one frame instead of ending the session; the lock-screen aerial no longer disables the decoder for the
  whole boot (verified on the tablet).
- The 4K HEVC aerial wallpaper (level 6.1) decodes in hardware (verified on the tablet, round 5).
- Native VP9 and AV1 decode paths on by default (not verified on the tablet; Chrome still decodes them in software).
- Hardware encode (H.264/HEVC, including 10-bit and HDR transfer characteristics) (not verified on the tablet).

### Audio

- Built-in microphone silence fixed (verified on both units, 12-06).
- The lowest volume step goes down to -60 dB (verified on the tablet, 12-01).
- Two-microphone endfire capture and optional hardware noise reduction; apps can choose microphone modes such as Voice Isolation
  (not verified on the tablet).
- Audio threads run at kernel real-time priority to avoid dropouts (not verified on its own).
- Speaker-protection values read from the unit's device tree; unit 2 now carries its own calibration files and its speaker protection is on (verified on the tablet, unit 2 `w49-r5u9b`, 12-06).
- Volume steps work (verified on the tablet, both units, 12-06).

### Wi-Fi

- Each unit uses its own factory MAC and the kernel names `en0`; two tablets can share a network (verified on the tablet).
- Rejoins the remembered network after sleep or a dropped link; rejoined 11.5 s after Wi-Fi off/on (verified on the tablet).
- Link-loss detection waits for AP silence and failed probes (not verified on its own).
- Receive reordering and interrupt tuning (not verified on its own).

### Bluetooth

- SSP pairing; Bluetooth keyboard and mouse work (verified on the tablet, unit 2, 12-06).
- Board NVM fix; LE and classic links are stable (verified on the tablet, 11-29).
- Calls (eSCO/HFP) and an optional wideband mSBC path (not verified on the tablet).
- Bluetooth idles in low power while the display is dark (not verified on its own).

### Power, charging and thermal

- No 80 % hold any more: charges to full; an 80 % limit can be switched on in Piano Monitor (verified on the tablet: charges to full).
- Charging follows the Android sequence: PD 9 V buck charging, AICL, recovery from stale PD state, plug and unplug edges A direct PD
  charger negotiates 9 V (verified on the tablet: unit 2 on an Apple 140 W charger, 9 V with 1.6 A input, 12-06; that run used a
  USB test image whose charging code is the same as this release). Charging stuck at ~0.2 A after the charger renegotiates
  is fixed in this release (host replay; tablet re-check pending).
- The charge pump (fast charging) is not armed by default (its first use needs the owner present).
- A GPU floor on external power and in High Power mode, a ceiling in Low Power mode; hardware limits such as the 45 °C skin limit
  are unchanged (not verified on their own).
- A safe shutdown on critically low battery (not verified on the tablet).
- GPU temperature-sensor fault handling (see above).

### CPU and performance

- User memory placed on 16 KiB boundaries, fixing Chromium/Electron/CEF helper crashes (verified on the tablet, 12-02).
- Memory reclaim and compression tuned for 4 KiB pages the way macOS does it (not verified on its own).
- Stricter timers for UI thread groups to reduce stutter (not verified on the tablet).

### Storage

- UFS completion by interrupt, direct reads, auto-hibernate and 31 command slots; all the 11-29 storage optimisations are on by
  default in this release (verified on the tablet).
- Measured on unit 2 with `w49-r5u6` (dskbench, 4 GiB, F_NOCACHE, Data volume, 59 runs, 0 bad blocks, 12-06): sequential read 1 MiB
  QD8 ~4.4 GB/s, 4 MiB QD1 ~2.5-3.4 GB/s; sequential write 1 MiB QD8 ~3.8 GB/s; 4K random read QD32 ~110-117k IOPS, QD1 ~16.2k IOPS;
  a cold 4 GiB file read with dd ~1.8 GB/s. Single-stream 4 MiB direct writes at QD1 are ~1.1-1.6 GB/s, a deliberate trade-off.
- Root and Data volumes share one file-id space, so apps such as WeChat open directly (verified on the tablet, 11-29).
- Spotlight finds system apps; boot-time scans are bounded (verified on the tablet, 12-05); indexing is on by default (verified on the tablet, unit 2 `w49-r5u9b`, 12-06).
- The Data store location is read from the partition table by name, not from a boot argument (verified on the tablet).

### Input

- On-screen keyboard: appears without a keyboard, minimizes, cannot be closed; hides 0.44 s after a Bluetooth keyboard connects and
  comes back 0.36 s after it disconnects (verified on the tablet, unit 1).
- Native touch and pinch on by default (verified on the tablet, 11-26).
- Dead-touch fix: the fast read pace is kept while the controller is still scanning (verified on the tablet, unit 1, 12-06).
- Typing and the brightness keys on the keyboard cover work (verified on the tablet, unit 1, 12-06).
- Multi-touch gestures on the keyboard cover's trackpad (not verified on the tablet).
- The password can be typed by touch at the login window (verified on the tablet: lock-screen keyboard; the login window after boot, unit 1, 12-06).
- Stylus (Focus Pen) model aligned (the stylus still does not work).

### Camera

- Cameras use the Spectra hardware pixel path, 1080p30 (verified on an older build, 11-29; not re-checked on this release).
- Continuous autofocus on the rear camera, portrait metering on the front (not verified on the tablet).
- A new app takes over a camera that is in use (not verified on its own).

### Sensors, rotation and brightness

- Auto-rotate (verified on the tablet, 11-30).
- Code for raise-to-wake and a high-brightness mode (not enabled / not verified on the tablet).
- An automatic-brightness switch in the settings (automatic brightness itself still does nothing).

### Sleep and wake

- Closing the cover and the power key can each be set to "display off" or "sleep" (Piano Tablet settings) (not verified on the
  tablet).
- Code for a dark-idle power mode, DDR sleep sets and scheduled wakes (not verified on the tablet; `pmset sleepnow` still wakes by
  itself).
- Plugging in power while the display is dark lights it (not verified on the tablet).

### USB and DisplayPort

- USB debug network: each unit has its own serial, MACs and addresses (verified on the tablet).
- USB host mode: the tablet supplies power to the port, but attached devices fail to enumerate, so USB keyboards, mice and hubs do not work yet. A fix is in progress and ships later as a patch (not in this release).
- Code for DisplayPort output (external displays are not supported in this release).

### Boot, installer and recovery

- The boot selector works without the cover; it can show Windows (host tests only).
- Kernel panic information is kept in reserved memory and can be read on the next boot (not verified on its own).
- Reference-unit installer: HID login after boot, wakes a dark panel first, updates the ESP and userland from recorded sets, with
  rollback; the panel check accepts portrait (verified on the tablet: both units were installed with `w49-r5u9b` by it).
- The triple-OS partition install flow of unit 2 (used on unit 2).
- A quieter boot: the fairplayd and mediaanalysisd restart loops are turned off (not verified on its own).

### System apps and compatibility

- Chrome GPU acceleration, WebGL2 47-49 fps, WebGPU ~79 fps; Safari WebGPU ~37 fps (verified on the tablet, unit 2, 12-06).
- The Ghostty terminal works (verified on the tablet).
- A still wallpaper by default: an aerial choice is replaced by a still at an account's first login (verified on the tablet: unit 2's desktop is the still, `w49-r5u9b`, 12-06).
- Stage Manager, Notification Center, Focus and Game Mode services load at boot (verified on the tablet, unit 2 `w49-r5u9b`, 12-06).
- A boot check of the `en0` Wi-Fi network service retypes `en0` as Wi-Fi on a fresh system where it is not (the check ran on unit 2: "already correct"; the repair itself was not triggered on the tablet; `w49-r5u9d` fixes its start when the folder has the wrong owner).
- Piano Monitor in the menu bar: CPU/GPU frequency, temperatures, power, charging (verified on the tablet); signed power for charging vs discharging (installed; the display not checked on its own).
- The Piano Remote IR app (IR transmit still does not work).
- The PianoBoot app and quick-settings tiles on the Android side (not verified on the tablet).
- Firefox still blank, windowed OpenGL still crashes, OpenCL handles simple kernels only (verified on the tablet as not fixed).

### Tooling and build

- An experimental Linux build pipeline (Docker, a Darling link service, an APFS helper VM) (not verified end to end).
- A unit probe that checks a write plan against the unit's real partitions.
- Boot-argument governance: arguments became code defaults, with a checker.
- The maintenance image's mailbox reader is built from source.
- A camera-extension pre-registration kit for freshly packed Data stores (fresh packs only; not verified on the tablet).
- Relicensed to GPL-2.0-or-later, with licence-coverage and privacy checks.

### Docs

- A new install guide (prepare / install / upgrade / recover), a Chinese-first README, release notes, a changelog and issue forms.
- The `~/.config/piano/env` settings file documented.
- The support status table names the build and date of each check, with the 2026-12-06 check table.

### Known issues
- USB host does not work yet: USB keyboards, mice and hubs fail to enumerate (the port is powered; in progress, ships later as a
  patch); a PD pass-through dock offers only 5 V (~2.4 W); external displays are not supported.
- Now and then a boot freezes early and the tablet returns to the fastboot screen by itself; reboot from fastboot (or hold the power button) and it starts normally. On 12-06 it happened 3 times in about 50 boots across both units (2 confirmed early freezes, 1 cause unknown); each next start was fine.
- Firefox's window stays blank; windowed OpenGL apps crash; OpenCL works only in part.
- The first login after boot can drop back to the login window once (log in again); the aerial wallpaper extension sometimes crashes
  and the desktop or lock-screen wallpaper turns grey until you log out or restart (fix in progress); with the cover attached the
  on-screen keyboard sometimes still shows (when unsure we keep it); login-item / background-item notices show once at the
  first login after an install or update.
- After sleep, pairing a new Bluetooth device may need a reboot; `pmset sleepnow` wakes by itself, lid and power-button sleep not verified.
- IR transmit is disabled; automatic brightness does nothing.
- The earlier "volume keys" and "Bluetooth cannot pair" results came from the test setup and are corrected.
- New users: four build inputs are not public yet; disk install on the reference units only; no Linux build host.

## [v0.1.0-dp1] — not published

The first developer preview, prepared 2026-12-01 to 12-05 and never published; its content is part of v0.2.0-dp2's history. See
[docs/release-notes/v0.1.0-dp1.md](docs/release-notes/v0.1.0-dp1.md).

[v0.2.0-dp2]: https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v0.2.0-dp2
