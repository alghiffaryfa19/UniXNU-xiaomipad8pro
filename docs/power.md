# Power: the battery picture, CPU idle (k27 0061) and suspend-to-idle (k27 0062)

## Status as of 2026-11-27

**System sleep is partial.** Installed v13.1y12q arms the cover and power-key policy. The November 26 v13.1y12m checks
recorded Wi-Fi and USB recovery and return to the lock screen after wake. The November 27 `v131y12t-qual1` RAM qualification
passed suspend-to-idle with timer wake and simulated power-key and lid policies. Physical power-key use and closing the cover
on battery still need attended checks. Native panel sleep stays off in the daily profile. In M5R the panel stayed dark after
wake and the fix-image gate remains HOLD. [Support status](STATUS.md) · [Hardware backlog](BACKLOG-hardware.md) · [November 27 RAM qualification](results-2026-11-27.md#ram-qualification)

**Charging and battery.** The daily line carries 5 V charging up to 3 A from a capable source, default-on fixed 9 V PD buck
(about 14 W on the stock charger), and an 80% hold that resumes charging at 75%. PPS 9 V is built and awaits a tablet run.
Charge Pump / MiPPS is off by default and the fix for the first run's 100 mA limit awaits an attended check. Battery percentage
and power state work on disk. RAM `m120c-120` reported 122 cycles, 9200 mAh design capacity and 8781 mAh full capacity. System
Information showed “Service Recommended” and omitted Maximum Capacity. On November 27 the opt-in RAM BH-2 check published
`AppleSmartBatteryPack`. **Owner decision (2026-11-27, `OWNER-0748`):** host-side disassembly analysis of Apple 27.3 `powerd`
is APPROVED (analysis only; never commit Apple binaries) to fix `kIOReturnIOError` writing `BHPersistentStorage`.
The [27.3 storage trace and host regressions](drivers/power-bh2-powerd-analysis.md) locate the normalized error and distinguish
write success from durable synchronization. The underlying failed operation remains unknown; the fix-image gate is HOLD and
both reporting opt-ins remain default 0. [Support status](STATUS.md) · [November 26 battery results](results-2026-11-26.md#efi-memory-battery-and-video) · [November 27 RAM qualification](results-2026-11-27.md#ram-qualification)

**Thermal and idle policy.** Low Power, Automatic and High Power reached the policy through `pmset` on installed v13.1y12l.
High Power is the daily setting. The November 27 installed 10-minute Metal 3D run completed 35,985 frames at 59.98 fps and
967–1050 MHz with zero GPU faults. Board skin rose from 41.2 to 45.8 °C under the docked thermal table. FPS measured Metal
completions (`presented=0`). The Energy Mode picker still needs a hands-on check. The November 26 install also confirmed the
login-window CPU fix. The audio daemon is held until login. [Support status](STATUS.md) · [November 26 install results](results-2026-11-26.md#install) · [November 27 Metal results](results-2026-11-27.md#sustained-metal-3d-installed-v131y12q)

## Original power design and bring-up (2026-11-11 to 2026-11-12)

On 2026-11-11 the initial implementation was built, host-tested and linked into the bring-up KC before tablet runs. Late that day the
GPU's part of the contract (§4: `piano-gpu-suspend=1`) and the LLCC island slice (§3.6: read at every GPU boot, `piano-llcc-island=1`
programs it) joined it, built and host-tested in PianoA830, tests G1-G3 and L1 in §6. 2026-11-12: k27 0064 (built, host-tested,
not run): the kernel reads the LLCC island again at each ss3 decision (`piano-llcc-island-live=1`, §3.6) and a driver can cancel the
suspend in progress (`piano-sleep-cancel=1`, §3.7); tests C0, C1, L2, L3 in §6. Later on 2026-11-12 (built, host-tested, not run):
the drivers' idle wakeups audited and the cheap ones fixed (§1.1, tests W1/W2), the first callers of the cancel, opt-in (NativeUfs,
PianoA830: §3.7, test C2). Later still on 2026-11-12 (built, host-tested, not run): the idle load the night's captures showed (two
Apple daemons spinning in every boot, §1.2; its A/B §6.5) and PianoThermal's governor made safe against it (`drivers/thermal.md` §8
item 8). The original builder defaulted to kernel 0059. The test plan selected newer kernels and enabled each feature with its
boot argument (§6). This design covers CPU idle, suspend-to-idle, wake sources, and lid and power-key sleep.

Facts are marked **verified** (read from source, the running system, a binary or a register a running driver already uses),
**spec** (Linux or Gunyah read as the specification only: Linux is GPL, nothing copied; Gunyah is BSD-3-Clause, read only),
**Ubuntu** (measured on this tablet by the Ubuntu project: `ubuntu-history/kernel.md`, `ubuntu-history/device.md`),
**inferred** or **needs-boot**.

### 1. The battery picture

The original estimates used two packs (9800 mAh, about 38 Wh) and an early reading with the GPU coming up of
`battery: 4440 mV, -860 mA (discharging)`, about 3.8 W (`drivers/charging.md` §4). The table records the bring-up assumptions
and driver state at the time.

| Piece | What it saves (estimate, **inferred** until measured) | Owner | State | Page |
|---|---|---|---|---|
| Polling → interrupts, adaptive polling | the 1 kHz loops (USB, touch) and 100 Hz ones kept every CPU out of idle: thousands of wake-ups/s down to tens | the interrupts work | merged, needs-boot | `power-irq.md` |
| Backlight off with the display asleep | the backlight boost, the largest single load with the screen on (0.5-1.5 W) | PianoBacklight | merged, needs-boot | `drivers/backlight.md` |
| GPU idle (slumber, IFPC, votes) | GX off between frames; CX/MX and the DDR vote at boot levels today (`drivers/gpu.md`) | PianoA830 | in flight | `drivers/gpu.md` |
| GPU in a system suspend | the GPU powered down (CX GDSC collapsed, the GMU's votes gone) and its host votes lowered for the whole sleep instead of P0 at the top levels | PianoA830 (`piano-gpu-suspend=1`) | built, host-tested | §4, `drivers/gpu.md` |
| CPU DVFS + thermal | the cores no longer at the clocks UEFI left; the Balanced caps | PianoThermal | merged, needs-boot | `drivers/thermal.md` |
| **CPU idle states** (here, §2) | idle cores in C4 retention instead of WFI clock gating, a cluster in CL5, the CPU subsystem in SS3: 0.1-0.3 W at idle with eight cores | k27 0061 | built | this page |
| **Suspend-to-idle** (here, §3) | no thread runs, no poll fires; CPUs parked in their deepest state; every driver taken to its off state | k27 0062 + every driver (§4) | built | this page |
| RPMh votes dropped → CX collapse, DDR self-refresh | the floor of a suspended SoC: from hundreds of mW (rails at active votes) to tens (Ubuntu since v0.8.0) | every driver (§4), then a kernel RSC flush | the GPU's votes and the LLCC island built (PianoA830); the other drivers' kOff and the SLEEP set not started | §3.6, §4 |
| Charging control | not a saving: the battery has to fill | PianoPower | level 2 in progress | `drivers/charging.md` |
| Panel sleep (DCS), zero-copy scanout, 60/120 Hz | the panel and the CPU copy (~39 ms a frame) | display work (B1) | design | `BACKLOG-hardware.md` |

Battery life follows from the average power: at 3 W about 13 h, at 1 W 38 h; suspended at 0.5 W (no CX collapse) about three days,
at 30 mW (Ubuntu's CX-off) over a month. §6.4 is the measurement that replaces these estimates.

#### 1.1 Idle wakeups by driver (2026-11-12)

A CPU that wakes for nothing pays twice: the work, and on this platform each wake out of `ret` (P cores 172/130 µs entry/exit,
§2.1) through Gunyah's virtual interrupt. **Measured** (`ram-pm-idle1`, `piano-cpuidle=1`, idle login window on USB, last four
60 s summaries): `ret` entries per minute cpu0 ~133k (48-51 % idle),
cpu1 ~93k (54-59 %), cpu2 ~37k (72 %), cpu3 ~10k (96 %), cpu4/5 1-3k (99 %), **cpu6/7 ~178k each at 33-34 % idle**, the same
before and after the display went off: about 12000 idle entries a second in all, nearly 3000 a second on each prime core. The
drivers' own counters in that run: PianoDwc3 8.5-12.4k wakeups / 60 s (`passes busy` 6-10k: its 1 ms tier while the console
streams the log), PianoInput 1448 / 60 s (40 ms), NativeGopDisplay 370 copies / 10 s at 19.6 ms each while the display was on
(about 0.7 of a core: CPU, not wakeups; none once it was off), PianoA830 about 9 fence waits a second (`row3 IRQ 0`: polled).
Ranked by evidence (**inferred** from the code and those counters; tests W1/W2 below measure it):

1. **PianoA830's console logger**: `IOSleep(1)` forever at any `piano-gpu` level, display on or off: 1000 wakeups a second, and
   (the thread moving between CPUs) about as many IPIs. The single largest periodic source of the kexts, and dark-proof. Fixed.
2. **PianoA830's mailbox server**: 1 ms for a second after each render-server request, 16 ms otherwise; WindowServer asks about ten
   times a second at the login window, so it never left 1 ms while the display was on. Fixed (doorbell-driven, 250 ms dark).
3. **PianoDwc3** with the Mac's console open and the log streaming: 140-490 wakeups a second (measured); 4 a second with no host.
   A test-cable cost; the interrupt (`piano-usb-irq=1`) is built, not run: proposed flip after W3.
4. **NativeGopDisplay's VBL tick**: 60 a second for the whole boot, the display off included. Fixed (no tick dark and idle).
5. Not a kext: launchd spawning `xpcproxy` about every 4 s (223 in 860 s; `xprotectd` 81, `endpointsecurity` 23, `ReportCrash` 11
   times), a respawn loop to find in userland (`log show` on the installed system).

What remains unexplained after 1-4 is most of cpu6/7's 66 % busy with the display off: if each wake costs ~200 µs there (a 1 GHz
core, Gunyah's injection, the idle path), 3000 wakes a second are that busy time, so W1's entries and residency against
`ram-pm-idle1`'s answer it; if not, a CPU profile from the USB root shell (`top -l 2 -s 30 -o cpu -n 15 -stats
pid,command,cpu,csw,idlew`) is the next step. Later the same day the night's captures answered most of it: two Apple daemons spin
in every boot (§1.2), and their A/B (§6.5) measures their share against W1's.

The table: every periodic source of the native kexts (two read-only audits of the sources, 2026-11-12). "Dark": whether it runs
with the display off; every thread is frozen in a system suspend (§3.2) whatever it does. Defaults are new only where the change is
clearly safe; otherwise the switch is opt-in and the proposed flip is named.

| Driver: source | Period | Dark / idle | Event that could replace it | 2026-11-12 | Switch (default) |
|---|---|---|---|---|---|
| PianoA830: logger thread (`board/PianoA830.cpp`) | 1 ms forever | runs | its own pushes | **fixed**: woken by each line (thread_wakeup after the ring's unlock), a look once a second | `piano-gpu-logger-ms=N` (0; 1 = old) |
| PianoA830: mailbox server (`NativeAdrenoPublish.cpp`) | 1 ms for 1 s after a request, else 16 ms | 16 ms | the mailbox doorbell (marker 0x7db0); the display's message | **fixed**: a look every 100 ms once the requests come rung (8, at most 1 in 64 not), else as before; 250 ms dark and quiet; power-on wakes it | `piano-gpu-mailbox-poll=1` (0), `piano-gpu-mailbox-dark-ms` (250; 0 = old) |
| PianoA830: DCVS thread | 16 ms windows while active, 250 ms idle at the floor, 1 s status | same (its screen rule read a word nothing wrote) | the display's state | the screen rule's word now fed from NativeGopDisplay's messages; `piano-screenoff=2` slumbers the GPU while dark | `piano-screenoff` (0; proposed 2 after a run) |
| PianoA830: fence waits | 1 ms slices per waiter (no IRQ 332) | only while a client waits | GPU interrupt 332 (`armcpu_spi_attach` exists) | proposed: attach 332 (`drivers/gpu.md`) | - |
| PianoA830: fence watchdog | 500 ms | only with work in flight | - | none needed | - |
| NativeGopDisplay: VBL timer | 16.7 ms after the first swap | **ran** | swaps, the power-on | **fixed**: stops while dark with nothing queued, waiting, refreshed or retried (`vblStops`, host-tested) | `native-gop-display-vbl=0` (1) |
| NativeGopDisplay: copies | per frame + refresh ticks; ~37/s at the login window, 19.6 ms each | none | zero-copy flips (B1, `drivers/dpu.md`) | display work | - |
| PianoPolicy: keyboard tick | 5 s while the cover is open and attached | ran | NativeGopDisplay's messages | **fixed**: evented; the tick only for a NativeGopDisplay without messages (logged once) | `piano-policy-display-tick=1` (0) |
| PianoDwc3: USB thread | 1 ms busy / 20 ms port open / 50 ms configured / 250 ms no host | ignores the display | SPI 133 (`piano-usb-irq=1`: 10/20/200/1000 ms) | proposed: `piano-usb-irq=1` by default after W3 (`power-irq.md` §5 C) | `piano-usb-irq` (0) |
| PianoDwc3: HID thread / PianoUsbNet | 60 s idle / 1 s | - | producers already wake them | UsbNet's 1 s could be 60 s (`piano-usb-net=1` only) | - |
| PianoInput: keys | 10 ms busy, 40 ms idle | ignored the display | the SPMI arbiter's interrupt (`power-irq.md` §2.4) | **added** a dark tier: a press of MS + 42 ms always caught (host-tested), a shorter tap can be missed | `piano-input-dark=MS` (0; proposed 100 after a short-press test) |
| PianoPower: report (level 1) | 30 s (`piano-power-period`; 10 in tests): bit-banged gauge I2C, SPMI, `updateStatus` (powerd wakes) | runs | none at level 1 | proposed: 120 s while dark on battery | - |
| PianoPower: charger cycle, PianoAdsp IPCC slices (level 2) | 5 s (26 GLINK round trips) / 20 ms | run | port events; the IPCC receive SPI | proposed: stretch with no source or dark; attach the IPCC SPI | - |
| PianoThermal: poll / governor / clock measure | 1 s; 100 ms (`piano-cpufreq=3`); 10 ms near a trip or the 90 C ceiling, and above 2.5 GHz from 70 C (below 70 C 100 ms since 2026-11-12, P9; before: 10 ms at any temperature); the 30 s clock measure binds onto every core | ran | TSENS thresholds (`piano-thermal-irq=1`: 5 s base) | **fixed**: the clock measure waits while dark; the fast-clock rule only when warm; proposed: the governor's tick relaxed dark | `piano-thermal-clock=2` (1: not dark), `piano-thermal-fast-temp` (70), `piano-thermal-clock-ms` (100) |
| PianoThermalAdc | 30 s, not parked in a suspend | runs | - | proposed: stretch with no charger or dark | - |
| PianoTouch: frames | 1 ms busy, 50 ms rest (~20 reads/s), 200 ms muted (dark); display read on the loop | 5 reads/s | NativeGopDisplay's messages; `piano-touch-irq=1` | proposed: park while dark (`restart()` re-probes at unmute); the display by message | - |
| PianoKeyboard: serve | 4 / 30 / 200 ms, hall 500 ms, keep-alive 12 s | ignores the display unless `-blank=1` | `piano-keyboard-irq=1`, gpio80/gpio95 on the TLMM summary | proposed (`power-irq.md` §6) | - |
| PianoBacklight: serve | 250 ms forever, lookups every 2 s for absent services | runs (and through a sleep) | its callouts and NativeGopDisplay's / PianoKeyboard's messages | proposed: event-driven, a publish notification for the lookups | - |
| PianoSensors: main / RPC | 1 s (levels 1-2), 250 ms (level 3, forever), 250 ms / 1 s dark (level 4); 1 s slices | slows dark at level 4 | its interest messages already wake it | proposed: level 3 at 1 s | - |
| PianoUsbHost: nub poll (level 6) | 1 ms forever without SPI 133 | runs | SPI 133 | proposed: block while disabled; the interrupt | - |
| NativeUfs | nothing periodic; completions spin (`NATIVE_UFS_POLL_ONLY=1`: `IODelay(2)` per command) | - | SPI 265 (built, compiled out) | proposed (`power-irq.md` §8.2) | - |
| NativeRamBlock / PianoTorch / PianoAudio / PianoDpu | 10 s refill (volatile Data) / 60 s off / 5 ms while HAL I/O runs / 10 s flip watch, 600 s alive | - | - | none needed | - |

The display's state for all of them comes from one place: `package/include/PianoDisplayFollow.h` (NativeGopDisplay's publish
notification, its `piano-display-power-messages`, its property-change messages; the panel's instance preferred over D6's), used by
PianoA830, PianoThermal and PianoInput; PianoPolicy has its own (`policy.md` §4).

#### 1.2 The idle load at the login window: PerfPowerServices and audiomxd (P11, 2026-11-12)

The November 12 console captures attributed most of the unexplained load in §1.1 to two Apple daemons.

- The kernel's CPU monitor (`process PerfPowerService[N] thread T caught burning CPU! It used more than 50% CPU over 180 seconds`,
  and the same for `audiomxd`) fires in every boot that ran 180 s past the daemons' start: 32 captures with PerfPowerServices' line,
  nearly all with audiomxd's too. 28 of the 32 had no battery service at all (`piano-power-ps` unset: no `AppleSmartBattery
  (IOPMPowerSource) published`), so our power source is not what PerfPowerServices reads badly; audio3 (`piano-audio=3`, Speaker and
  Mic as IOAudio2Devices on the null transport) had audiomxd's line as well.
- fast1 (`pc-sample=30`, `20261112-041235`, 30 s periods at the idle login window): `task PerfPowerServices kernel 0-3 user
  12136-13163` against 13.4-15.8k user samples in all, every period but the one after its restart. **No kernel samples**: a loop that makes no system call (a retry
  on IOKit, IOReport, the SMC or a file would show kernel time), so a computation inside the process. `pc-sample` counts timer
  interrupts (no extra wakeups; not CPU-time weighted), so the per-CPU idle lines below are the measure of the cost.
- audiomxd: kernel ≈ user (632-1570 / 504-1400 per period), its sampled waits spinning on a port lock in `mach_msg` receive
  (`hw_lck_ticket_contended` ← `mach_msg_receive_results_complete`, symbolized with the 0064 kernel's table), and configd's kernel
  samples follow audiomxd's period by period (1185/1156, 721/613, 1112/1072, 632/649, 1570/1614, 964/974, 1013/960, 851/800): a
  message exchange with configd (inferred from the correlation), at a few kHz on the prime cores (cpu6/7's ~3000 short idle spells
  a second in `ram-pm-idle1`).
- PerfPowerServices' first instance (pid 87; in fast1 started before `settime.sh` set the clock) exits with status 0 after 88, 104, 190 or
  622 s (powerI, powerP1, powerP2, `000758`; once status 1 after 12 s); launchd starts it again (KeepAlive) and the new instance
  spins too, from 30-60 s after its start (fast1: pid 87 spinning in the period before its exit, pid 439 from the period after next).
- pm-idle1 (`piano-cpuidle=1`, no governor, cluster 0 at 1996 MHz): cpu0-2 48-72 % idle, cpu6/7 33-34 %: about 2.5 cores busy at
  an idle login window, which the governor then read as load (P9: cluster 0 at 3532 MHz, `drivers/thermal.md` §8 item 8). The two
  patterns differ (**inferred**): a pure spinner keeps a core busy with few idle entries, a message loop makes thousands of short
  idle spells. cpu0-2 (cluster 0, the ADT's E cores, where background work goes) are busy ~1.2 cores with 0.6-2.2k entries a
  second: PerfPowerServices' spinner moving among them. cpu6/7 (P cores) are 66 % busy with ~3000 short idle spells a second
  each: audiomxd's exchange with configd (audiomxd is an Interactive job).

What the daemons are (host macOS 26.6's binaries, read with `strings` and `dyld_info`; for these 2026-11-12 observations the
tablet's then-installed 27.0.1 binaries were not on this Mac, so names, not offsets; the installed userland is 27.3 since
2026-11-14): PerfPowerServices is powerlog (`/usr/libexec/PerfPowerServices`, job `com.apple.PerfPowerServices`,
KeepAlive, Mach services `com.apple.powerlog.plxpclogger.xpc` and `com.apple.powerlog_mover`; PowerlogCore with
PowerlogLiteOperators' agents: battery, IOReport, SMC, CLPC, PMU, display, audio ...). audiomxd is MediaExperience's daemon
(`/usr/libexec/audiomxd`, job `com.apple.audiomxd`, audio sessions and routing; it hosts the HAL's IOAudio2 manager,
`drivers/audio.md` §5). The VM-era notes (the macOS 27 VM on this tablet):
audiomxd "spun at 70 %" without E cores in the ADT and without DroidVMAudio, and idled with both; natively the ADT has the E cores
(cpu0-5 `cluster-type E`), and CoreAudio has no working device (PianoAudio's devices are not known to reach the HAL: `drivers/audio.md` §8.3,
attended). A VM-era seed note that PerfPowerServices needs `/Library/Managed Preferences/mobile` is iOS's path:
macOS's powerlog has no such string (checked), and the native seed's `Managed Preferences` is as macOS makes it.

Root cause, by kind:

| Daemon | Evidence | Inference (to be proved by §6.5) |
|---|---|---|
| PerfPowerServices | pure user spin; every boot; with and without our battery; the first instance exits 0 after the clock is set, the next spins | **the clock jump**: every native boot so far starts at the 1970 calendar (no image had a usable RTC offset) and `settime.sh` moves it to `droidvm-utc` 1-2 min later, after powerlog started and stored 1970 times; powerlog keeps its own time references and buckets (`PLTimeManager`, `PLTimeReferenceDynamic checkForTimeChange...`, `Abort Tasking: monotonic time moved back`, exit reasons `PLExitReasonMonotonicTime` / `kPLExitReasonDescKernelTime`, `aggregateEntriesForKey:withBucketLength:inTimeIntervalRange:`) and would walk 56 years of them. Test: `ram-p9-rtc` |
| audiomxd | kernel = user; a message loop with configd; with and without PianoAudio's null devices | **no CoreAudio output device** (the VM's evidence); the right fix is audio itself (PianoAudio through the HAL) |

Fixes and defaults:

- **The right fix for PerfPowerServices, if `ram-p9-rtc` confirms it**: the calendar from the PMIC RTC from the start (k27 0060,
  `piano-rtc=1 piano-rtc-offset=N`, `drivers/rtc.md`; `build-esp.py --rtc-offset N`, already the daily ESP's next step). No change
  of ours makes powerlog accept a 56-year jump, and nothing else in userland needs it either. If it does not confirm it, the reports
  that `cpu-reports.sh` prints name the spinning function, and the fallback below holds.
- **The fallback, both daemons: off**. Three ways, all built:
  1. test images: `tooling/k27/stage-boot-run.py --disable-job com.apple.PerfPowerServices --disable-job com.apple.audiomxd` writes
     them into the seed's launchd override database (`private/var/db/com.apple.xpc.launchd/disabled.plist`, as the VM-era
     `stage-piano.sh --disable-job` did for AppSSODaemon, cryptexd, fskitd, mds, msrpc): launchd never loads the job, its Mach
     services are not advertised, a client gets an invalid connection at once. A new seed: `data-persist=0` images only;
  2. any image or ESP by argument: `PIANO_DENY_EXEC=/usr/libexec/PerfPowerServices,/usr/libexec/audiomxd` (`build-ram-images.py`) or
     `build-esp.py --deny-exec PATH` (repeatable): one `k27-deny-exec` with the kernel's default `mobileactivationd` (and
     `--fast-boot 2`'s watchdogd) kept. The exec fails with EPERM, launchd retries the KeepAlive job, throttled (an `xpcproxy` exit
     78 about every 10 s); a client that waits for a reply from such a service waits;
  3. the installed system, by hand (USB root shell; kept in the store's override database): `launchctl disable
     system/com.apple.PerfPowerServices; launchctl bootout system/com.apple.PerfPowerServices` (audiomxd the same); undone by
     `launchctl enable system/<label>` and a reboot.
- **Defaults: none changed.** Neither daemon is proven harmless to remove natively until `ram-p9-off` boots to a working login
  window; PerfPowerServices is telemetry (the Battery settings' history is its only visible consumer), audiomxd is media routing
  (Safari's players need it, VM-era note) and is needed once audio works. Proposed after §6.5: the RTC calendar in the daily ESP
  (it is planned anyway), PerfPowerServices off on the installed system only if it still spins with the right clock, audiomxd off
  in the daily profile until PianoAudio reaches the HAL.
- On the installed system (persistent Data) the reports of every boot are kept: `ls -l /Library/Logs/DiagnosticReports | grep -E
  'PerfPower|audiomxd'` from the root shell, or `spindump PerfPowerServices 10 -file /tmp/pps.txt` / `sample audiomxd 10` there,
  names the loop without any test image (attended). Also there: `sysctl kern.monotonicclock_usecs kern.monotonicclock`. powerlog
  takes its monotonic time from that sysctl (`kern.monotonicclock_usecs` in PowerlogCore's strings), which Apple's kernels register
  (the vmapple kernels of the KDK have it; the open xnu tree only calls it, `clock.c`), so it may be missing natively: a second,
  weaker candidate for the spin, and `sc-trace` cannot show it (it skips failing `sysctl` calls).

### 2. CPU idle (k27 0061, `piano-cpuidle=N`)

#### 2.1 Facts

| Fact | State | Source |
|---|---|---|
| Gunyah traps the HLOS's WFI (HCR_EL2.TWI) and blocks the vCPU; the physical CPU then runs Gunyah's idle thread, which executes a plain `wfi` (clock gating) | spec | gunyah-hypervisor `hyp/vm/vcpu/aarch64/src/aarch64_init.c`, `wfi.c`, `hyp/core/idle/aarch64/src/idle.c` |
| Gunyah calls the firmware's CPU_SUSPEND only from its idle thread and only when no vCPU of that CPU is active; a vCPU blocked in WFI is active. So **XNU's WFI never reaches a retention or collapse state**: the idle loop must call CPU_SUSPEND | spec | `psci_vpm_active_vcpus_is_zero` (hyp/vm/psci) |
| With GICv4 Gunyah may stop trapping WFI of a vCPU that is alone on its CPU (`VCPU_IDLE_IN_EL1`); then WFI runs natively: still only clock gating | spec | `hyp/vm/vgic/build.conf` |
| A pending, enabled virtual interrupt wakes a vCPU even with PSTATE.I masked; while a vCPU is blocked its EL1 timers run on hypervisor timers | spec | `hyp/vm/vgic/src/deliver.c`, `hyp/vm/arm_vm_timer` |
| A vCPU's CPU_SUSPEND is a vote: per physical CPU the shallowest CPU-level request, for clusters and the system the shallowest across all VPM groups; in OS-initiated mode a cluster/system request while a sibling runs is DENIED (-3); invalid states -2 | spec | `hyp/vm/psci/src/psci_common.c`, `psci_osi`, `psci_pc`, `vpm_base` |
| Retention requests (StateType bit 30 clear) return SUCCESS to the caller; a power-down request restarts the vCPU at the entry point with the MMU off (`vcpu_warm_reset`); with a wake-up already pending a power-down returns SUCCESS too | spec | `psci_common.c` |
| Extended StateID format only; PSCI_VERSION 0x10001; FEATURES(CPU_SUSPEND) 3 for the HLOS (OSI) in the OSI build, else 2; SET_SUSPEND_MODE and SYSTEM_SUSPEND only in the OSI build; PSCI_STAT_* not implemented | spec; **needs-boot** (probe line) | `hyp/interfaces/psci/psci.tc`, `psci.ev` |
| piano's states (its Linux DT): CPU `ret` 0x00000004, cores 0-5 93/129/560 µs (entry/exit/min-residency), cores 6-7 172/130/686 µs; cluster `cl5` 0x01000054 2150/1983/9144 µs; system `ss3` 0x0200c354 2800/4400/10150 µs. None has the power-down bit, none `local-timer-stop` | verified | `out/inputs/piano-boot.dtb`, `ubuntu-history/kernel.md` §2.1 |
| Linux uses OS-initiated mode with these as genpd domain states: the last CPU of a cluster sends the cluster's param in place of its own, the last of all the system's; it entered the system state at run time on this tablet | spec; Ubuntu | `cpuidle-psci-domain`; K:322fd1bfbda9 |
| ArmCpu (UniXNU's CPU driver, linked into k27) registers no idle callbacks (`processor_idle`, `idle_timer` NULL) and only ever calls CPU_ON; XNU's idle loop ends in WFI (`cpu_idle`) | verified | ArmCpu.cpp; `osfmk/arm64/cpu.c` |
| Entering ss3 (4400 µs exit) stalls GPI DMA: Linux holds a 2000 µs CPU latency limit around each GPI SPI message (touch frames) | Ubuntu | K:322fd1bfbda9 |
| The AOP keeps RPMh sleep counters at 0x0c3f0048: records `aosd`, `cxsd`, `ddr` {count, last entered, last exited, accumulated, 19.2 MHz ticks}; cxsd/ddr accumulating with the time asleep is CX collapse and DDR self-refresh | spec; Ubuntu | `qcom_stats`; K:1d5861e2ee37 |

#### 2.2 Design

- **Where:** `cpu_idle()`'s WFI (interrupts masked) calls `piano_cpuidle_enter()`; nothing else in the idle path changes
  (`osfmk/arm64/piano_pm.c`, hook in `cpu.c`).
- **Choice** (`piano_pm_policy.h`, host-tested): the CPU state when `rtcPop - now` (XNU's next timer deadline for this CPU, what
  the decrementer was just programmed with) is at least its min-residency and its exit latency fits every latency hold, else WFI.
  Domain states as Linux sends them: with `N >= 2`, the CPU that completes its cluster (all its CPUs in CPU_SUSPEND or entering
  it) asks for `cl5` when every CPU of the cluster has 9144 µs before its deadline; with `N = 3`, the one that completes the
  system asks for `ss3` (10150 µs), only when the LLCC island is reserved (§3.6: the boot reading; with 0064's
  `piano-llcc-island-live=1` the two words read at that very decision, and only then). An idle mask and per-CPU deadlines are the
  bookkeeping; a DENIED (a sibling woke) retries at once with the CPU state; a state rejected as invalid 16 times in a row is
  turned off for that CPU and the summary says so, and so is one that returns at once with nothing pending 64 times in a row
  (`last error 1`: a CPU_SUSPEND that does not suspend would make the idle loop a spin of SMCs; WFI then blocks again).
- **Mode:** OS-initiated, set once at boot from the boot CPU before any CPU_SUSPEND (Gunyah's mode switch checks vCPU 0) when
  FEATURES(CPU_SUSPEND) has bit 0 and N >= 2; `piano-cpuidle-pc=1` keeps platform-coordinated (domain states as votes).
- **Power-down states:** none on this platform (Gunyah hides any physical collapse; the guest's context survives). For the test of
  XNU's path anyway, `piano-cpuidle-pd=1` asks for `ret` with the power-down bit: Gunyah then restarts the vCPU at the reset vector,
  which takes `resume_idle_cpu → start_cpu → arm_init_idle_cpu → cpu_idle_exit(TRUE)` (XNU's power-gated idle path), where
  `piano_cpuidle_reset_resume()` restores what ArmCpu set up once (the GIC CPU interface: SRE, PMR, BPR1, CTLR, IGRPEN1) and
  reprograms the decrementer. **The daily profile ships `piano-cpuidle-pd=0` (2026-12-07):** that warm-reset return path
  intermittently left CPU 4 taking no interrupts from <=2 s uptime on both pads (`REA-early-boot-freeze`, two guard-confirmed
  freezes in the 12-06 release tally), and the reference (Android live DT, the Ubuntu mainline DTS) is plain retention, so the
  experimental path is off until re-qualified; `piano-cpuidle=1` keeps the reference `ret`.
- **Latency holds:** `piano_cpuidle_latency_hold(max_exit_us)` / `_release(handle)` (8 slots, any context); PianoTouch holds 2000
  around a DMA read, which keeps ss3 out and leaves cl5 (1983 µs).
- **Counters:** per CPU and state, entries and time (counter ticks); `sysctl machdep.piano_cpuidle` (all of it, with the PSCI
  answers and the RPMh line), `machdep.piano_cpuidle_level` (read-write, 0 .. N: the A/B switch without a reboot); every
  `piano-cpuidle-period` s (60) one console line per CPU and the RPMh line.

#### 2.3 Boot arguments

| Argument | Default | Meaning |
|---|---|---|
| `piano-cpuidle=N` | 0 | 0 WFI as before; 1 `ret`; 2 + `cl5`; 3 + `ss3` (refused at boot unless the LLCC island is reserved; with `piano-llcc-island-live=1` accepted, and ss3 waits for the slice) |
| `piano-cpuidle-period=S` | 60 | the console summary's period; 0 none (the daily profile: 0 or 600) |
| `piano-cpuidle-pc=1` | 0 | no OS-initiated mode (domain states as platform-coordinated votes) |
| `piano-cpuidle-pd=1` | 0 | experimental: `ret` as a power-down, the reset-vector path. **Off on the daily line (pinned `=0`) since 2026-12-07**: that return path intermittently left CPU 4 without interrupts at <=2 s uptime on both pads (`REA-early-boot-freeze`); the token stays explicit so the A/B reads off the ESP |
| `piano-pm-probe=1` | 0 | only the probe lines (PSCI, RSC, RPMh, LLCC), nothing changes |
| `piano-llcc-island-ok=1` | 0 | ss3 even with the island not reserved: an experiment that can reset the SoC. Not needed for a slice PianoA830 programmed when `piano-llcc-island-live=1` is set |
| `piano-llcc-island-live=1` (0064) | 0 | ss3 (idle level 3, `piano-sleep-state=3`) decided on ATTR0/ATTR1 read at each ss3 decision and at each suspend's entry, not on the boot reading (§3.6); read only |

#### 2.4 Lines

```
piano-pm: PSCI version 0x10001; FEATURES: CPU_SUSPEND 3 (extended StateID, OS-initiated mode supported), SYSTEM_SUSPEND 0, SET_SUSPEND_MODE 0, CPU_OFF 0, STAT_COUNT -1
piano-pm: APPS RSC DRV2 id 0x..., solver config 0x... (hardware solver on|off); RPMh sleep: aosd N entries S s, cxsd N entries S s, ddr N entries S s
piano-pm: LLCC ISLAND1 (SCID 12): reserved ways 0x7fffffff, bonus ways 0: reserved, as CX collapse needs       (or: NOT reserved ...; ss3 stays off)
piano-pm: PSCI_SET_SUSPEND_MODE(OS-initiated) = 0: the last CPU of a cluster or of the system asks for its domain's state
piano-cpuidle: level 2 (ret, cl5, OS-initiated), the deepest state that fits before the next timer, else WFI; summary every 60 s
piano-cpuidle: cpu3 state wfi entries 812 residency 1.2%, state ret entries 4410 residency 71.0%, state cl5 entries 120 residency 18.3% (denied 4, rejected 0, last error 0)
piano-cpuidle: RPMh sleep aosd 0 entries 0.000 s, cxsd 0 entries 0.000 s, ddr 0 entries 0.000 s
```
(The values in the first line are what the Gunyah source predicts; the probe is there to find out.) With 0064's
`piano-llcc-island-live=1`:
```
piano-pm: LLCC ISLAND1 read again at each ss3 decision (piano-llcc-island-live=1): ss3 follows the slice as it is then (a programming by PianoA830 counts), not the boot reading above
piano-cpuidle: level 3 with the LLCC island slice not reserved now: ss3 waits for it (read at each ss3 decision, piano-llcc-island-live=1)
piano-cpuidle: LLCC ISLAND1 (SCID 12) now reserved: reserved ways 0x7fffffff, bonus ways 0 (read at an ss3 decision; 812 reads, 40 of them reserved): ss3 allowed
```
(the last one at the next summary after the verdict changed: the first reading, then each change; `NOT reserved ...: ss3 stays off
until it is` the other way; `machdep.piano_cpuidle` ends with `LLCC island reserved (live: N reads, M reserved, last 0x7fffffff/0;
boot not reserved)` at level 3).

### 3. Suspend-to-idle (k27 0062, `piano-sleep=1`)

#### 3.1 Why not macOS's own sleep path

| Fact | State | Source |
|---|---|---|
| IOPMrootDomain sleeps through `IOPlatformExpert::sleepKernel → IOCPUSleepKernel` (this board has no `USE_APPLEARMSMP`): `haltCPU()` per CPU, then `processor_sleep`; the boot CPU ends in `ml_arm_sleep → arm64_prepare_for_sleep`, which on this board is a WFI loop (a Mac's SoC powers off there and comes back through the reset vector) | verified | `iokit/Kernel/IOCPU.cpp`, `osfmk/arm64/cpu.c`, `machine_routines_asm.s` |
| ArmCpu's `haltCPU` runs on the caller: it masks DAIF and spins in WFI. The first `haltCPU` (for a secondary, on the boot CPU) would hang the tablet. Its `initCPU(false)` panics ("secondary resume is unsupported"); `quiesceCPU` returns, which ends in "zombie processor" | verified | ArmCpu.cpp, the copy linked into k27 (`$PIANO_K27_TREE/out/k27/src/platform/ArmCpu`) |
| Gunyah's SYSTEM_SUSPEND is DENIED unless every other vCPU is CPU_OFF (ArmCpu cannot bring one back); Linux on this tablet never uses PSCI system suspend either: s2idle (`SuspendState=freeze`) | spec; Ubuntu | `psci_osi`; device.md §2.1 |
| Every native ADT says `/defaults sleep-disabled = 1`; IOPMrootDomain reads it at boot completion and refuses every sleep (`kPMConfigPreventSystemSleep`) | verified | `configs/k27-adt.toml`, `IOPMrootDomain.cpp` |

So the platform hook is IOCPUSleepKernel itself (the least invasive place: everything above it, IOPMrootDomain's notifications
and the drivers' power tree, runs as on a Mac; nothing below it is used), and `sleep-disabled` is overridden **kernel-side**,
only with `piano-sleep=1` (the ADT stays `sleep-disabled = 1` in every image: an image without the argument can never sleep).

#### 3.2 The sequence

```
IOPMrootDomain (idle / Apple menu / lid / power key / piano-sleep-test)
  └ kIOMessageSystemWillSleep … every driver setPowerState(off) (§4) … powerChangeDone
     └ sleepKernel → IOCPUSleepKernel → piano branch (IOCPU.cpp)
        platform actions (PreSleep), trace points, sleep/wake watchdog stopped
        piano_s2idle_enter (piano_pm.c):
          baseline of the wake sources; Gunyah watchdog armed (30 s bark, 32 s bite)
          1 park: a bound MAXPRI_KERNEL thread per other CPU: preemption off, interrupts off, its virtual timer masked,
            PSCI vote (its cluster's last CPU: cl5) until released; IPIs taken in short windows while others still park
            (a CPU that does not park within 1 s aborts the suspend: nothing suspended, a normal wake)
          2 freeze: interrupts off on the boot CPU; a handshake IPI, after which every parked CPU takes no interrupt
            (it acknowledges IPIs by hand); kQueueQuiesce actions; mach_absolute_time noted
          3 loop on the boot CPU: read the armed sources; ping the watchdog every 5 s; virtual timer = poll (100 ms);
            the deepest allowed state (the last CPU of all: ss3 if allowed, else cl5/ret); on return take the poll timer
            or an IPI by hand; any other interrupt (a driver's SPI) ends the loop and is left pending for its handler
          4 back: the power key's release awaited (≤ 3 s); mach_absolute_time moved back by the time asleep; kQueueActive;
            the parked CPUs released (IPI) and their decrementers resynced; interrupts on
        platform actions (PostResume), watchdog started
  └ clock_wakeup_calendar: the calendar + the time asleep (piano_s2idle_take_wake_utc)
  └ full wake: wake reason "piano.<source>" claimed, requestUserActive; every driver setPowerState(on)
```
Nothing of a driver runs between the freeze and the release: all their polling threads stop with it (§4 tells them what that
means for them).

#### 3.3 Wake sources

Read by the kernel between polls, with no driver code, through registers the drivers already read (read only):

| Bit (`piano-sleep-wake`) | Source | Read | Rule |
|---|---|---|---|
| 1 (default) | power key | PMK8550 PON (SID 0, PPID 0x013) INT_RT_STS 0x10 bit 7, SPMI observer channel | a press (released → pressed); the key held at entry (the press that asked for sleep) does not wake until it is released and pressed again |
| 2 | cover opening | TLMM gpio80 IO bit 0 (low = closed) | armed only when the cover reads closed at entry; two open readings in a row (as Ubuntu: opening wakes, closing never) |
| 4 | USB-C attach change | the charger PMIC's Type-C block +0x0b bit 0 (located as PianoPower does) | any change of the attach bit |
| 8 | volume-down | PON INT_RT_STS bit 6 | a press |
| 16 | keyboard | TLMM gpio95 INTR_STATUS (rising edges latched by PianoKeyboard, §4) | armed only with the cover open and the latch configured and clear at entry; never gpio97 |
| — | timer | `piano-sleep-max=S`, or once `machdep.piano_sleep_max_next` (k27 0082) | a test's automatic wake |
| — | a peripheral interrupt | any SPI pending at the boot CPU (drivers with `armcpu_spi_attach` lines) | ends the suspend; its handler runs after the wake |

Poll cost: a wake every `piano-sleep-poll` ms (100) for a few SPMI reads (µs). At `cl5`/`ss3` each poll also pays the state's exit
(2-4.4 ms); with those states `piano-sleep-poll=200..250` is the better trade (a power-key press must last a poll to be seen).
The interrupt route (SPMI arbiter SPI 746 through the PDC, the TLMM wake lines; `power-irq.md`) removes the polling later.

#### 3.4 Time across a suspend

`mach_absolute_time()` does not count the suspend (as on a Mac: idle timers, HID idle time and every driver's timeout see only
awake time); the architected counter runs through it, so the time asleep is exact and the calendar is advanced by it in
`clock_wakeup_calendar` (this kernel has no continuous hardware clock, and the RTC answers only with `piano-rtc=1`, at 1 s). The
freeze handshake makes the rebase safe: from the moment the time is noted until the release, no XNU code runs anywhere and nothing
is stamped (recount and the scheduler's snapshots all lie before it).

#### 3.5 Wake reliability (reboot rather than hang)

- The Gunyah watchdog (SMCCC vendor-hypervisor calls, as 0056) is armed at entry, pinged by the loop every 5 s, and pinged by a
  thread call for 240 s after the wake (past IOPMrootDomain's own 180 s wake watchdog, whose panic then becomes a reset), then
  turned off again unless `piano-reset-after` owns it (test images: 0056's pings resume after the wake). A hang anywhere in
  entry, loop or wake resets the tablet; RAM test images land in ABL fastboot (0057). Gunyah freezes this watchdog only for an
  OSI system suspend (spec), so in ret/cl5 it counts: pinged it must be.
- A CPU that does not park in 1 s, or does not stop taking interrupts in 100 ms: the suspend is aborted (a normal wake follows).
  A CPU that does not come back from the park in 0.5 s: panic, so the watchdog reboots.
- `piano-sleep-wdt=0` disables the watchdog part (not for daily use).
- Since k27 0063 the watchdog has one owner (`machine_routines.c` `piano_watchdog_*`): this path is a holder from the entry to the
  end of the wake window, as 0056 and the boot guard (`boot-guard.md`) are for the whole boot; the end of the window disables it
  only when nobody else holds it, and the loop pings it whoever holds it, `piano-sleep-wdt=0` included.

#### 3.6 What this does not reach yet: CX collapse and DDR self-refresh

Linux's s2idle on this SoC reaches CX off and DDR self-refresh since Ubuntu v0.8.0. What it took (Ubuntu; kernel.md §2.1, §2.2):
every block dropping its RPMh/clock votes (the APPS RSC, DRV2 at 0x16520000, replays its sleep set only when the CPU subsystem
goes down, and any active vote left in place persists through sleep), the **LLCC ISLAND1 slice (SCID 12) with reserved ways
0x7fffffff and no bonus ways** (else *every* suspend reset the SoC), PDC wake routing for interrupt wakes. In this kernel:

- the CPU side is done (ss3 is requested by the last CPU, OS-initiated, as Linux does);
- the LLCC check is done (read only: `0x26841300` ATTR0 and `0x26841308` ATTR1 through the broadcast base; ss3 is refused while
  it is not reserved); PianoA830 reads the same slice at the start of every GPU boot (one line, read only) and with
  `piano-llcc-island=1` (at `piano-gpu=2`) reserves its ways: ATTR0 0x7fffffff and ATTR1 0 for every bank, ATTR2/ATTR3 only where 0,
  verified through the OR and AND views, refused with nothing written when the LLCC does not answer as v6 or the slice is active,
  put back as found when a write does not read back (`drivers/gpu.md` "The LLCC island"). Kexts ask it with
  `pianopower::llccIslandReady()`; the kernel's own reading is taken once at boot, before any kext. **k27 0064,
  `piano-llcc-island-live=1`** (default off: the boot reading as before): the same two words (ATTR0 0x26841300, ATTR1 0x26841308,
  broadcast base, read only, through the window the boot reading mapped) are read again at each ss3 decision instead: in the idle
  loop only when every other condition of ss3 already holds (the last CPU of all, its deadline, the latency holds: two loads at most
  once per ss3 candidate, `piano_s2idle_policy.h` `piano_pm_pick_domain_island`), and at each suspend's entry for its level (logged:
  `piano-sleep: suspend N: LLCC ISLAND1 read at the entry: ...`). So after PianoA830's programming ss3 is allowed without
  `piano-llcc-island-ok=1`, and a slice that reads not reserved at a decision keeps ss3 out there (cl5 instead). `piano-cpuidle=3` is
  then accepted at boot even with the slice not reserved yet;
- the RPMh counters are logged at every suspend entry and wake: the proof, when the votes are gone;
- the votes are the drivers' (§4); a kernel `rpmh_flush` equivalent (sleep set 0 / wake set restore in the SLEEP/WAKE TCSes,
  refused while an active TCS is busy) is only needed for votes a driver must keep while awake, and only if DRV2's solver bit is
  clear (probe line). The solver bit reads clear on this tablet (`solver config 0x4010100`) and most votes must stay while awake:
  **k27 0086, `piano-sleep-rpmh=1`** is that equivalent (§3.8).

#### 3.7 A driver's cancel of the suspend in progress (k27 0064, `piano-sleep-cancel=1`)

Until 0064 a driver could not stop a sleep (0062's only aborts are its own: a CPU that does not park); a driver that could not go down
put itself back up and the suspend went on without its saving (§4, `PianoPowerContract.h`). 0064 adds a cancel, **off unless
`piano-sleep-cancel=1`**:

- **The call.** `pianopower::cancelSystemSleep(who, why)` (`PianoPowerContract.h`): IOPMrootDomain's `callPlatformFunction(
  "piano-sleep-cancel", false, who, why, NULL, NULL)`, so the kext links with any kernel (before 0064 the root domain answers
  `kIOReturnUnsupported`); or `piano_s2idle_cancel(who, why)` by name with a 0064 kernel. Thread context, from the driver's kOff
  (`setPowerState`) or its PreSleep platform action (`IOPlatformSleepAction`). Answers: `kIOReturnSuccess` (0) this suspend will not
  happen (asked now, or already by an earlier driver: the first one's name and reason are kept, later ones counted);
  `kIOReturnUnsupported` (1) refused, the sleep goes on (`piano-sleep-cancel` not 1, or no `piano-sleep`); `kIOReturnNotReady` (2) no
  system sleep in progress; `kIOReturnBusy` (3) too late (frozen; cannot happen from a running driver).
- **The window** (`piano_s2idle_policy.h`, host-tested): opened by IOPMrootDomain's `willNotifyPowerChildren` for the sleep state (the
  drivers go down next; any earlier request is forgotten), opened again when IOCPUSleepKernel starts, before PreSleep (keeping a
  cancel from a kOff), shut at the freeze (the last point where another thread can run), closed after the suspend and at every
  system-up, so a stale request never reaches the next sleep.
- **What a cancel does**: at the suspend's entry it returns at once (no park, no watchdog armed, no wake source read); during the
  park it releases the parked CPUs exactly as a CPU that does not park does. Then, as for that abort: PostResume (the platform wake
  actions: PianoA830's votes back), every driver's kOn, a full wake with the reason `piano.cancelled` (`machdep.piano_sleep` counts
  it under `cancelled`). Nothing was suspended, so nothing of the drivers' hardware state was lost beyond their own kOff.
- **When to use it**: only for a state the system must not sleep in (a disk link that would not come back, data not yet safe),
  not for a saving lost: a cancel costs the whole suspend (the idle timer sleeps again later).
- **The callers (2026-11-12, opt-in, default off; host-tested, not run)**:
  - **NativeUfs**, `native-ufs-suspend-cancel=1` with `native-ufs-suspend=1` (`drivers/ufs.md` §12.3): from its kOff, after a suspend
    it had to abort and undo, for the aborts a sleep must not happen in (`RootPower.h` `UfsAbort` / `ufsCancelWanted`): a power
    child's veto (the Data store did not sync), I/O in flight (commands past the 1000 ms drain, a foreign doorbell), the cache not
    synced, a link that cannot enter Hibern8 (fatal status, AHIT stuck, the UIC refusing, the enter failing); not a precondition (the
    transport not up or quarantined, a panic: the disk is no worse asleep). Line `NativeUfs: power: suspend N aborted (WHY): asked
    the kernel to cancel this sleep (native-ufs-suspend-cancel=1): cancelled, nothing is suspended (...)`; without the argument
    `... a sleep that should not happen; native-ufs-suspend-cancel=1 would ask the kernel to cancel it`.
  - **PianoA830**, `piano-gpu-suspend-cancel=1` with `piano-gpu-suspend=1` (`drivers/gpu.md`): from the kOff thread call, after a
    failed slumber entry (the recovery had the GPU; waited for up to 3 s, possibly still running), before the acknowledgement; busy,
    lost or off only lose the GPU's share (`A830SuspendMachine::cancelWanted`). Line `PianoA830: gpu suspend #N: cancel of the
    sleep: taken, nothing is suspended (a normal wake follows)`.
  - Test switches for an unattended proof with nothing going down: `native-ufs-suspend-abort-test=N` (suspend N aborted as I/O in
    flight before anything is held or touched), `piano-gpu-suspend-fail-test=N` (suspend N counts as a failed entry, the GPU not
    touched, its suspend off for the boot as after a real failure). Test C2 in §6.
- **Test**: `piano-sleep-cancel-test=N` makes the kernel ask, through IOPMrootDomain's function as a driver would, at PreSleep of
  suspend N (C0 refused without `piano-sleep-cancel=1`, C1 honoured; §6).

Lines:
```
piano-sleep: a driver may cancel the suspend in progress (piano-sleep-cancel=1): during its kOff or PreSleep, IOPMrootDomain's "piano-sleep-cancel" or piano_s2idle_cancel()
piano-sleep: piano-sleep-cancel-test=2: suspend 2 is cancelled at its PreSleep by the kernel's test caller
IOCPUSleepKernel enter (piano: suspend-to-idle)
piano-sleep: suspend 2 cancelled by piano-sleep-cancel-test: the test argument names this suspend (piano-sleep-cancel=1): nothing is suspended, the system wakes
piano-sleep: suspend 2 cancelled before the park by piano-sleep-cancel-test (the test argument names this suspend): nothing suspended, a normal wake follows
IOCPUSleepKernel exit (piano: cancelled)
```
(during the park instead: `piano-sleep: suspend N cancelled during the park by WHO (WHY): the CPUs released, nothing suspended`);
refused: `piano-sleep: WHO asks to cancel the suspend (WHY): not honoured (piano-sleep-cancel=0): the sleep goes on (refusal N)`
(or `no system sleep in progress`, `too late (the CPUs are frozen)`; the first 16 of a boot, then every 64th). `machdep.piano_sleep`:
`...; wakes: ... keyboard 0 cancelled 1; driver cancels on (1 cancelled, 0 refused); LLCC island ...; rpmh ...`.

#### 3.8 The DRV2 sleep / wake sets (k27 0086 / 0087, `piano-sleep-rpmh=1`)

Default off. Stage 1 (empty sets) ran on a RAM boot on 2026-11-29: three timer sleeps, `ss3` entered for the whole 30 s each,
no refusal, both sets disarmed after every wake, the firmware's `apss` sleep count moving with the `ss3` entries. Why: with `piano-sleep-state=1` the CPU subsystem never powers down, and with any state
nothing wrote the APPS RSC's SLEEP / WAKE TCSes, so every ACTIVE vote (the drivers' and the boot chain's) stayed in force through
a sleep and the AOP's `aosd` / `cxsd` / `ddr` counters never moved. As Linux's rpmh-rsc does when the system domain goes down:

1. **The table.** A driver whose hardware is really down registers what one of its DRV2 resources shall be while asleep and after
   the wake, during its kOff or its PreSleep platform action: `piano_rpmh_sleep_vote(owner, address, asleep, awake)`, or without
   linking the kernel `IOPMrootDomain::callPlatformFunction("piano-rpmh-sleep-vote", false, owner, address, asleep, awake)`
   (Success; Unsupported = the argument is off; NotReady = no sleep in progress; Busy = too late; BadArgument = not an ARC / VRM /
   BCM address, a value its accelerator does not take, or asleep == awake; NoSpace = 32 entries; ExclusiveAccess = another owner has
   the address). The entries are for the suspend in progress only: 0064's window, and a new sleep starts with an empty table.
2. **The gate**, after the freeze, on the boot CPU, interrupts masked: `piano-sleep-state=3`; CPU_SUSPEND in OS-initiated mode;
   `piano-llcc-island-live=1` and the island slice reading reserved at that moment (the override `piano-llcc-island-ok` does not
   count); DRV2 mapped and as expected (version 3, the DRV's TCS count covering TCS 0-6, hardware solver off, no sleep / wake TCS in
   AMC mode); no ACTIVE TCS busy (STATUS not 1, CONTROL not 0 or commands armed: a transfer in flight or one that timed out and
   was left); no sleep / wake TCS armed by someone else (`piano-sleep-rpmh=2` replaces such a set); the table fitting.
3. **The flush.** Both sets disarmed; each entry's command at the same position of sleep TCS 3-4 and wake TCS 5-6 (registration
   order, 16 commands a TCS; the sleep set's commands without a response, the wake set's with one (k27 0087, as Linux's rpmh-rsc:
   the wake set is complete before the CPUs run again); every write read back; the wake set armed before the
   sleep set. Then the boot CPU's loop asks PSCI for `ss3`; the parked CPUs ask for their cluster's state at most. Before
   the first request one parked CPU of every other cluster is woken once more and asks for its cluster's state again: in
   OS-initiated mode that state is granted only to the CPU that is really the last of its cluster to suspend, and one that was
   DENIED while the CPUs parked would otherwise stay in its CPU state for the whole sleep (Linux's idle loop comes round again;
   a parked CPU's timer is masked).
4. **Any doubt:** nothing is written, the loop stays at `cl5`, and the wake prints the reason.
5. **After the wake**, still frozen, both sets are disarmed: a set written for one suspend cannot play at another power-down of
   the CPU subsystem. A disarm that does not read back ends the flushes for the boot.

Stage 1 registers nothing: both sets are empty and `ss3` is asked with every vote in place (the system state, its timer wake
and the watchdog under Gunyah, with no rail, clock or bus vote changed). The stages after it add entries owner by owner (DDR
first, then the rails and bus votes, then XO with interrupt wakes through the PDC), each only when its hardware is down.

**Stage 2, the DDR** (`piano-gpu-sleep-ddr=1`, default 0, with `piano-gpu-suspend=1`; not run on a tablet yet): PianoA830's host
SH0 / MC0 / ACV are DRV2's only DDR votes, so at its PreSleep, after the suspend's votes went down (§4, PianoA830), it registers
them: asleep no bandwidth (valid 0, x = y = 0, as Linux's sleep bucket of a keepalive BCM), after the wake the word in force (the
keepalive minimum); ordered by clock domain (VCD), the commit bit on the last of each. Only when every DDR user it can see is
down: the GPU in its full slumber, the display's scan-out stopped (`pianopower::displayScanout`), the USB gadget disconnected
(PianoDwc3 publishes `piano-usb-quiesced` at its kOff: true only after a soft disconnect that halted the core, so
`piano-sleep-usb=0` on the debug link) and no USB host stack (`piano-usbhost` 0), the DDR vote at the keepalive minimum. Else no
entry and one line why. Lines: `PianoA830: gpu suspend #N: sleep set: the DDR registered: 2 of 2 entries (address asleep/awake:
0x50000 0x40000000/0x60004001, 0x50004 ...)` or `... the DDR NOT registered: <reason> (scanout ..., USB gadget ..., piano-usbhost
..., DDR ... kB/s)`, and the kernel's `piano-sleep: suspend N: rpmh sleep vote by PianoA830: ...` per entry. Until the display
stops its scan-out at sleep (M5, the panel sleep, whose wake is on HOLD) the scan-out runs through every sleep and the DDR is
never registered: that is the gate working, not a failure.

Lines: at boot `piano-sleep: the DRV2 sleep / wake sets are written at each suspend's freeze (piano-sleep-rpmh=1): ...`; at a
suspend's entry the read-only pre-check `piano-sleep: suspend N: rpmh sets (piano-sleep-rpmh=1): V votes registered; pre-check:
flushed: ... | <reason>: ...` (printed while the console still can: a hang in `ss3` leaves no later line); after the wake
`piano-sleep: suspend N: rpmh sets: flushed: V votes in sleep TCS 3-4 and wake TCS 5-6 (...); ss3 asked A, entered E (T ms in
it), denied D, rejected R; both sets disarmed after the wake`, or `... rpmh sets: no flush, cl5 at most: <reason>: ...`, and
`piano-sleep: suspend N: parked CPUs 0xfe: cl5 entered C, denied D; CPUs 0x40 asked for their cluster's state again after the
flush`. Reasons:
`sleep-state`, `psci`, `island-not-live`, `island-not-reserved`, `unmapped`, `layout`, `solver`, `busy-tcs`, `foreign-set`,
`full`, `write`, `stale-set`. `machdep.piano_sleep` ends with `; rpmh sets on (1): votes V, flushes F, refused R (<reason> n, ...
last <reason>), disarms D; ss3 asked A, entered E, denied D, rejected R, T ms` (`; rpmh sets off` without the argument).

`machdep.piano_rpmh_tcs` (root, read only, on any boot of this kernel): `drv2 id ... solver config ... config ...: N TCSes, M
commands each; irq enable ..., status ...; layout ok`, one line per TCS (`tcsN active|sleep|wake|fast-path: status, control,
wait, enable` with `(idle)` / `(busy)` / `(armed)`), one per command that is armed or has an address, the table (`sleep votes:
...`, `voteN owner addr sleep wake`), the last suspend's pre-check and flush (`sets: ...`), and the AOP's DDR statistics block
(`aop ddr stats: ...`). `machdep.piano_rpmh_subsys` (PianoPower; root, read only): the sleep statistics the subsystems publish
in SMEM (`subsys name=apss|adsp|adsp_island|cdsp|modem|soccp|gpu|display ... count=... accumulated_ms=... asleep_now=...`).
`piano-sleep-wdt-test=N`: suspend N's loop does not ping the Gunyah watchdog (with a timer above 32 s: a reset means the watchdog
counts in the suspend's state, a timer wake that it does not).

#### 3.9 Scheduled wakes and dark wake (k27 0088, `piano-sleep-sched=1`); the orderly shutdown at critical battery

Default off; host-tested, not run on a tablet yet. Why: powerd's maintenance / sleep-service / auto-wake calendar and pmset's
relative wake reach IOPMrootDomain's PM settings, which relays them only to a registered settings controller (on a Mac the RTC
driver's), and there was none, so nothing scheduled was ever serviced and a suspend lasted until a key, the cover or a test timer;
and every wake was forced full (3.3). macOS's mechanisms stay as they are; this is the platform side:

1. **The controller.** PianoPolicy (level 2, `piano-sleep-sched=1`, and only when the kernel answers the query) registers
   `registerPMSettingController` for `WakeByCalendarDate`, `MaintenanceWakeCalendarDate`, `SleepServiceWakeCalendarKey` and
   `WakeRelativeToSleep` (`package/PianoPolicy/PmSchedule.h`); each setting goes to the kernel through
   `IOPMrootDomain::callPlatformFunction("piano-sleep-sched", false, kind, value)`: 1 AutoWake, 2 Maintenance, 3 SleepService (UTC
   seconds), 4 WakeRelativeToSleep (seconds after the next suspend's entry), 5 the battery check (every N s while asleep: PianoPower);
   value 0 clears, kind 0 is a query (Success: on; Unsupported: off or an older kernel; BadArgument; NotReady: a time already past).
   A setting the kernel took answers Success, so IOPMrootDomain's `recordRTCAlarm` records it as on a Mac.
2. **The deadline.** At each suspend's entry the earliest armed wake becomes the loop's timer when it comes strictly before 0062 /
   0082's (absolute calendar time, no 600 s cap; `osfmk/arm64/piano_sleep_sched_policy.h`). A calendar time already past is
   dropped, a fired one used up; WakeRelativeToSleep is used up by the next suspend whatever its outcome; the battery check stays.
   A key or the cover first: the calendar alarm stays for the next sleep.
3. **The wake.** That wake is reason `rtc`: IOPMrootDomain's wake branch (0062) sets the wake reason `rtc`, claims it, and publishes
   the WakeType of the setting that armed it (`kPowerEventPublishWakeType`, as `claimSystemWakeEvent("rtc")` does on a Mac) and
   does not call `requestUserActive`: Maintenance and SleepService stay dark wakes (capabilities CPU + Network; the stock dark wake
   sleeps again once nothing holds it, sleep reason Maintenance / SleepServiceExit), WakeRelativeToSleep is an Alarm (a full wake
   unless `darkwake` has `kDarkWakeFlagAlarmIsDark` 0x100, as stock), AutoWake publishes none (powerd decides), the battery check
   none. Properties `piano-wake-reason` = `rtc`, `piano-wake-kind` = `maintenance` | `sleepservice` | `relative` | `autowake` |
   `battery-check`. Every other wake is 0062's full wake as before.
4. **The orderly shutdown at critical battery** (L3's fallback; `docs/drivers/charging.md` "Critical battery"): PianoPower asks
   `callPlatformFunction("piano-critical-shutdown", false, who, why, grace)`; the kernel sends `kIOPMMessageRequestSystemShutdown`
   (powerd's own shutdown), then after the grace (default 60 s) and only if no shutdown has begun (`kern.willshutdown`; then 120 s
   more) `reboot_kernel(RB_HALT)`: processes signalled, disks synced, volumes unmounted, power off through PSCI (0069). (NULL, NULL)
   cancels a standing request in its grace. Hibernation (`standby`, `hibernatemode`, `autopoweroff`) stays unsupported.

Lines: at boot `piano-sleep: scheduled wakes on (piano-sleep-sched=1): ...`; per setting `piano-sleep: scheduled wake maintenance at
T (UTC s, in S s)` (and PianoPolicy's `scheduled wake N: MaintenanceWakeCalendarDate (a calendar date (UTC)) -> maintenance T:
armed`); at a suspend's entry `piano-sleep: suspend N: scheduled wake KIND in S s: the loop's timer (reason rtc)`; after it
`piano-sleep: suspend N: woke after S s by rtc (scheduled wake KIND); ...` and `piano-sleep: scheduled wake (KIND): wake reason
rtc, WakeType of MaintenanceWakeCalendarDate; no user-active request: a dark wake`. `machdep.piano_sleep_sched`: `on; now T UTC s;
armed: autowake - maintenance T (in S s) ...; sets, clears, refused, past; fired: ...; stale: ...; last wake KIND`.
`machdep.piano_sleep_sched_test` (root): S schedules a Maintenance wake S s from now, -S a SleepService one, through
`setMaintenanceWakeCalendar` (powerd's path for its maintenance schedule), to test the controller end to end.
`machdep.piano_sleep` counts the new reason (`rtc N`). Host tests: `tooling/k27/piano-pm/test_piano_sleep_sched_policy.c`
(through `tooling/k27/test-piano-pm.sh`), `tooling/k27/test-piano-sleep-sched.py <xnu>` (the dark wake's and the re-sleep's stock
mechanisms unchanged, no user-active request on the scheduled path), `package/PianoPolicy/tests/sched_host.cpp`.

### 4. The driver contract (`package/include/PianoPowerContract.h`)

Every piano driver: two IOKit power states (off, on), `pianopower::join(this)` in `start()` (PMinit, the platform expert's
`PMRegisterDevice`, `registerPowerDriver`, `changePowerStateTo(on)`, as NativeGopDisplay does), `setPowerState` synchronous
(return `kIOPMAckImplied` within 1 s, or a time in µs and `acknowledgeSetPowerState()` within 30 s), `PMstop()` in `stop()`.
In **off**: no activity that costs power, every RPMh / bandwidth vote, clock and GDSC it holds released or at its floor, no access
to a block whose clocks it gated, GIC lines it attached masked at their source (ArmCpu has no detach or mask) unless they are its
wake line. In **on**: back as before, hardware state read again (the cover, USB-C, the charger may have changed while frozen).
While suspended nothing of the driver runs and `mach_absolute_time()` stands still. The kernel offers
`piano_cpuidle_latency_hold/_release`, `piano_sleep_enabled()`, `piano_s2idle_last_reason()` (linked by name: a kext calling
them needs a 0061/0062 kernel, which `build-native-image.sh` pins with `K27_KERNEL`), and since 0064 the cancel of §3.7
(`pianopower::cancelSystemSleep`, through IOPMrootDomain: no link dependency).

The following table records the original division of work among drivers.

| Driver | off | on | Also |
|---|---|---|---|
| NativeGopDisplay | already registered: stop the VBL timer (it re-arms itself every frame, even with the display off) | restart it | panel DCS off/sleep-in later (display work) |
| PianoBacklight | already: BL_EN off through NativeGopDisplay's power-state hook (system sleep included); keep it so | already | never HWEN low |
| PianoA830 | **built (`piano-gpu-suspend=1`, default 0; host-tested, not run)**: the submission gate shut, quiet within 500 ms, P1's full slumber (the GMU's GX/CX/DDR votes dropped through its RSC, GMU interrupts masked, CX GDSC off); its host votes only in the platform sleep action (PreSleep: after every driver's kOff): DDR to the keepalive minimum (the display's floor while the panel scans, `pianopower::displayScanout`), CX/MX to NOM_L1 (0 with `piano-gpu-suspend-rails=0`); a failure leaves the GPU up as it was (busy, lost) or recovered (a failed entry, then no GPU suspend for the boot): never half down | the platform wake action (PostResume) puts the votes back (rails first), kOn opens the gate and wakes the GPU, the wake timed against 100 ms | the ADSP is PianoPower's: no LPASS votes; the LLCC island is PianoA830's (§3.6); joins the power tree once the GPU runs |
| PianoTouch | done 2026-11-11 (host-tested, not run; `drivers/touch.md` §16): frames stopped (the facts give the controller no sleep command), contacts released, the latency hold released, gpio162 masked at the pin, the thread parked; acknowledged within 600 ms | restart asynchronously: a read-only probe, the download again only if the firmware was lost (at most twice), the reference learned again | `piano_cpuidle_latency_hold(2000)` over each read burst (while busy); the display off (`piano-display-power`): muted, one frame per 500 ms |
| PianoKeyboard | 0x25 = 0 and the MCU sleep line (gpio3) as on panel blank; gpio97's enable off; with the cover open and `piano-sleep-wake` bit 16: gpio95 INTR_CFG raw status + rising edge (enable off), INTR_STATUS cleared | sleep line released, ≤100 ms for gpio97, drain, 0x25 = 1; gpio95 INTR_STATUS cleared; the hall read again and reported | lid → clamshell already (`piano-keyboard-lid=2`) |
| PianoInput | nothing to power; its thread just stops | read the keys again (the kernel swallowed the waking press) | with `piano_sleep_enabled()`: a short press (< 1.5 s, on release) → `receivePowerNotification(kIOPMSleepNow)` instead of the HID Power usage; a long press as today |
| PianoDwc3 | with a host attached and `piano-sleep-usb=1` (theirs to add): nothing (the console survives; logs flow after the wake); else link to U3/suspend; **never touch QSCRATCH with the glue clocks off** (Ubuntu: SoC reset) | restore | a cable to a host keeps the HS PHY out of L2: measure without it |
| PianoPower | hand charging back as Ubuntu v1.1.0 (the source type's 5 V limits, CP stopped) — level 2 only; the gauges' I2C idle | re-send the full charger state (#18), read the port again | level 1 (read only): nothing; built with `piano-power-policy=1` (charging-policy.md §8), joined only then |
| PianoWifi | **built** (from `piano-wifi>=2`, where something is first powered): the scan stopped, the virtual device deleted, the copy engine's rings disabled, WLAN_EN low and PERST# asserted; the rails stay voted (Bluetooth shares them) | nothing: the Wi-Fi path stays off until the next boot (`drivers/wifi.md` §10.14) | the ladder's own thread is asked to stop and waited for (2 s), never raced, so `setPowerState` answers with a 4 s deadline and acknowledges when it is done; later: the PCIe link down / root port D3 and an RF clock vote if `drivers/wifi.md` §10.3 needs one |
| PianoBluetooth | from level 2 (built, `drivers/bluetooth.md` §8): the running ladder aborted, the UART's commands cancelled, its pins to pulled-down inputs, BT_EN low, its QUP2 vote bits withdrawn, the shared rails put (the helper's own enables withdrawn when Wi-Fi does not own them) | the ladder climbs again (firmware reloaded, ~1 s) | below `piano-bt=2` the radio is never powered; polled, no GIC line |
| NativeUfs | **built with `native-ufs-suspend=1`, host-tested, not run** (`drivers/ufs.md` §12): hold and drain the queue, SYNCHRONIZE CACHE, AHIT 0, the link into Hibern8; any failure undoes it all (link up, NOP OUT, queue released) and the sleep goes on with UFS up (no driver can cancel a system sleep: §12.1). The clocks, GDSCs, ref clocks, supplies and bandwidth votes are **UEFI's**: NativeUfs holds none and gates none yet (§12.2: they stay on) | Hibern8 exit, NOP OUT, AHIT back, queue released; a link that does not come back: 5 logged attempts, then a panic | commands of the sleep window wait and run after the wake; `native-ufs-ahit=MS`: run-time auto-hibernate, opt-in (§12.4) |
| PianoThermal | tsens lower-threshold interrupts masked (when interrupts are used); no SCMI requests | the first zone update re-arms them | cpufreq: nothing |
| PianoAudio | release LPASS_HW_MACRO / DCODEC votes when idle (Linux: 100 ms autosuspend) — **only after the LLCC island is confirmed reserved** | — | the island reset is about exactly this |
| PianoTorch | torch off (four SPMI writes, synchronous in `setPowerState(kOff)`; also `systemWillShutdown`) | stays off (a new request lights it) | level 1: nothing |
| NativeRamBlock | **built with `native-ufs-suspend=1`, host-tested, not run**, only with the Data store open read-write: NativeUfs's power child (off before the link, on after it); under its gate the store's SYNCHRONIZE CACHE (every acknowledged write is FUA already), then new requests held; a failed sync vetoes NativeUfs's suspend (the link stays up) | requests released | volatile Data: no part (nothing of it is on UFS) |
| PianoNullEthernet, ARMPlatformStandIn | nothing | nothing | — |
| PianoSensors | level 4 (joined then): both sensor streams disabled (SNS message 10) before the acknowledgement, at most 800 ms; a stream not off by then has its QRTR port closed (the hub drops it), unless PianoPower asks for quiet | fresh streams if their consumers want them | below level 4 nothing; never the DSP (PianoPower's), docs/drivers/sensors.md §5c.4 |
| NativeRamBlock, PianoNullEthernet, ARMPlatformStandIn | nothing | nothing | — |

**Driver integration snapshot (2026-11-11).** These parts were built, host-tested and linked into the 0063 bring-up KC before
tablet qualification. The ADT default requires `piano-sleep=1` to enable system sleep. A driver answers the first `on` at join
without a hardware transition.

| Driver | In the power tree | off / on as built | Default / opt-in | Page |
|---|---|---|---|---|
| NativeGopDisplay | yes (as before) | the VBL timer stops while the display is off and nothing needs it (2026-11-12, `native-gop-display-vbl=0` keeps it: §1.1); `piano-display-power` always published with a property-change message per change, `piano-display-power-messages` says so | always | `drivers/native-gop-display.md` |
| PianoBacklight | at `piano-backlight=2` | off: the thread clears BL_EN on both ICs (retried twice) and `setPowerState` waits for it (≤ 800 ms), so the backlight is dark before the freeze even when the display hook's request had not run; on: what the display and the lid want, newest code first; HWEN never written | at level 2 | `drivers/backlight.md` §5 |
| PianoKeyboard | yes (answers only once serving) | off: the serving thread parks (no I2C), gpio97 masked when its interrupt is live, gpio95's INTR_CFG latched for bit 16 only as an acting PianoPolicy says (else attached and not closed), INTR_STATUS cleared; with `piano-keyboard-blank=1` first 0x25 = 0 and the sleep line; on: gpio95's latch cleared and its INTR_CFG as found, the hall read again, the MCU unblanked only with the display on or not known | park + latch always; the MCU's sleep `piano-keyboard-blank=1` | `drivers/keyboard.md` §6d |
| PianoInput | yes | off: the poll thread parked between two samples (no SPMI read while the kernel polls the PON); on: the keys read afresh (debounce restarted). The power key's sleep is PianoPolicy's (`policy.md` §5.1), not a direct `kIOPMSleepNow` | always | `package/PianoInput/README.md` |
| PianoDwc3 | at `piano-usb=2` | off: a configured host keeps the gadget (the console survives; the interrupt masked, polled until the freeze), else a soft disconnect; on: the glue's clocks read first (off: never touched again), then a reconnect; every QSCRATCH write guarded (recorded while asleep or unclocked, written after the wake) | kept by default; `piano-sleep-usb=0` always disconnects | `drivers/usb-device-debug.md` §16 |
| PianoPower | with `piano-power-policy=1` (level 2) | as built before (the handover ≤ 2 s, acknowledged within 3 s; the resync at the wake) and now no report (gauges' I2C, Type-C, RTC) from the acknowledgement to the wake; the DSP and the codec unchanged | with the policy | `drivers/charging-policy.md` §8.5 |
| PianoThermal | yes | off: the thread parked at the top of a poll (no SCMI request, no TSENS read in flight); with `piano-thermal-sleep-mask=1` also the threshold-interrupt masks (its hooks); on: the masks back, the thread on (power source re-read) | park always; masks opt-in (no TSENS interrupt is taken natively) | `drivers/thermal.md` §5 |
| PianoTorch | at `piano-torch=2` | as built before (torch off) | – | `drivers/torch.md` |
| PianoSensors | at `piano-sensors=4` (joined once its main thread runs) | off: both sensor streams disabled (SNS message 10) and their answers awaited, acknowledged within 800 ms; a stream not off by then has its QRTR port closed (the hub drops a gone client's requests) unless PianoPower asks for quiet; on: fresh streams if their consumers want them | at level 4 | `drivers/sensors.md` §5c.4 |
| PianoTouch | yes | its own change (the row above, `drivers/touch.md` §16); it reads `piano-display-power`, which NativeGopDisplay now always publishes | – | `drivers/touch.md` |
| PianoBluetooth | at `piano-bt=2` | off (also `systemWillShutdown`): the running ladder aborted at its next poll, then `safeOff` (the UART's commands cancelled, its pins pulled-down inputs, BT_EN low, its own QUP2 vote bits withdrawn, the shared rails put with RELEASE unless Wi-Fi owns them); on: the ladder climbs again from level 2, asynchronously (the firmware reloaded, ~1 s) | at level 2 | `drivers/bluetooth.md` §8 |
| NativeUfs | at `native-ufs-suspend=1`, once the root windows are prepared | off: the queue held and drained (≤ 1 s), SYNCHRONIZE CACHE, AHIT 0, the link into Hibern8; any failure undone (link up and proven by a NOP OUT, the queue released) and the sleep goes on with UFS up; on: Hibern8 exit, NOP OUT, AHIT back, the queue released (5 logged attempts, then a panic); an off before the first on is ignored; clocks/GDSCs/RPMh stay UEFI's | opt-in; `native-ufs-ahit=MS` (run-time auto-hibernate) separately | `drivers/ufs.md` §12 |
| NativeRamBlock | with NativeUfs's, and only with the Data store open read-write (NativeUfs's power child) | off: the store synced under the disk's gate, new requests held (a failed sync vetoes NativeUfs's suspend); on: released | opt-in | `drivers/ufs.md` §12.3 |
| PianoA830, PianoWifi, PianoAudio | not part of this change | see their pages | – | – |

### 4.1 Dark idle: one display-off mode every driver follows (`piano-dark-idle`, 2026-11-29)

Display sleep used to clear BL_EN and stop the VBL tick and nothing else: the panel kept scanning at 120 Hz, the GPU stayed in P0, the
CPU floors and every poller ran as lit (measured 2026-11-29: display sleep saved 0.20 W). `piano-dark-idle=MASK` (boot, default 0) or
`machdep.piano_dark_idle=MASK` (root, live) gives each driver whose bit is set a display-off branch; `machdep.piano_dark_idle_state`
(read only) shows the mask, per bit armed / active / transitions / the last change, and per driver its phase, counters, lit latency and
what it says it did. The portable part and every number are `package/include/PianoDarkIdle.h` (host test
`package/include/tests/dark_idle_host.cpp`); a driver uses `pianopower::DarkIdle` (`PianoPowerContract.h`); NativeGopDisplay's panel
instance owns the mode.

| Bit | Driver (slot) | While dark | Lit again |
|---|---|---|---|
| 0 (1) display | PianoDpu (`dpu`) | its idle refresh's dark state at the 120 Hz VFP family's floor, 10 Hz (whatever `piano_dpu_idle_refresh` says; input does not raise it while dark); `piano-display-scanout` (true while an engine fetches) and `piano-display-scanout-hz` published | the display-on call raises to 120 Hz and waits for it (as before), then the slot reports lit |
| 1 (2) GPU | PianoA830 (`gpu`) | the CX-keeping slumber after 100 ms of quiet (mode 1's `piano_gpu_idle_p1` path, where it may run), the idle votes' DDR bit on and their floor the scan-out's at its published rate (10 Hz: a lower level than the lit 120 Hz level 5), the DCVS service thread parked (60 s) while slumbering | the switch's own slumber time and mask, the DDR vote back at the lit floor, a slumbering GPU woken |
| 2 (4) CPU | PianoThermal (`cpu`) | the external-power floors released (CPU `perfFloorKhz`, GPU `darkGpuPowerState`: governor instead of floor), the governor's tick 250 ms (the warm, clock and fast tiers keep theirs), the firmware level check every 10 s | floors and tick back in the same poll, then the report |
| 3 (8) pollers | PianoPower ADSP thread (`adsp`), policy thread (`charger`), PianoInput (`power-key`), PianoWifi (`wifi`), PianoBluetooth (`bt`) | ADSP slice 200 ms with no reply pending and nothing moved for 1 s (an audio stream keeps 20 ms); policy floor 1 s; power-key idle poll 100 ms; Wi-Fi ASPM L1 asked and its back-off cap 20 ms; Bluetooth back-off cap 10 ms (a live link never backs off) | the lit values, the thread's wait ended at once |

**Order.** Dark follows NativeGopDisplay's display-power message going off. Lit is the **pre-lit point**: in NativeGopDisplay's power
change, before PianoDpu's display-on call (its up-switch) and before the backlight, the block's `dark` is cleared, every dark slot moved
to "leaving" and messaged, and NativeGopDisplay waits up to 100 ms (`kLitWaitMs`) for every slot but PianoDpu's to report lit; then
PianoDpu's display-on call (120 Hz verified), the display-power message, the backlight. So the GPU's DDR vote is back at the lit floor
before the panel scans at 120 Hz; a PianoDpu up-switch at any other time (a setting written, a failure's recovery, a mode call) raises the
GPU's vote itself first (`DarkIdle::scanoutRaise`, PianoA830's `piano-gpu-scanout-raise`). The pollers' branches are a word each: their
callbacks switch them and end the thread's wait at once. A wait that ends at its bound is counted (`lit_timeouts`, the slots in
`last_timeout_slots`, the driver's `late`); the backlight then goes on anyway.

**Wake latency (worst case, added by the mode).** Touch and keyboard: none (their dark polling is their own, `piano-touch`/`piano-keyboard`,
unchanged). Power key: a press is seen when it lasts 100 + 32 + 10 = 142 ms (82 ms lit); a shorter tap can be missed while dark. The
display coming on: the pre-lit wait (the GPU's thread: its next look, the votes, a GMU wake; the CPU's: one poll; at most 100 ms) plus
PianoDpu's up-switch from 10 Hz (up to ~0.2 s, as `piano_dpu_idle_dark_hz=10` before). Charger and ADSP events while dark: up to 1 s /
200 ms later (a send or a doorbell burst brings the ADSP back to 20 ms).

**What it does not do.** The panel keeps scanning (10 Hz); stopping it, the panel's sleep, bias and MDSS clocks are M5 (`drivers/dpu-m5-
analysis.md`, HOLD). No system-sleep change (§3). Mask 0 changes nothing: no slot enters, the pre-lit point finds nothing to wait for.

### 5. Policy defaults

The table records the original bring-up defaults and target settings. On the installed daily line PianoPolicy owns the lid and
power-key policy. The `piano-keyboard-lid` path below was used in the early test design. [PianoPolicy](policy.md)

| What | Default | How |
|---|---|---|
| System sleep possible | off | `piano-sleep=1` (kernel; images built with it). Daily profile: only after §6 S1-S4 passed |
| Display sleep after idle | macOS's default | powerd; PianoBacklight turns the backlight off with it |
| System sleep after idle on battery | 5 min (Ubuntu's v0.8.0 choice); none on external power (stock and Ubuntu keep it awake plugged in) | `sudo pmset -b sleep 5 displaysleep 2 hibernatemode 0 standby 0 powernap 0 tcpkeepalive 0; sudo pmset -c sleep 0 displaysleep 10` (no hibernation natively: hibernatemode 0) |
| Lid close | sleep, only after the hall polarity is verified (`drivers/keyboard.md` §10.3); cover-open wake | `piano-keyboard=2 piano-keyboard-lid=2` (PianoKeyboard tells IOPMrootDomain the clamshell; macOS sleeps on close) + `piano-sleep-wake` bit 2. Ubuntu's "closed on external power only locks" needs PianoKeyboard to send kIOPMDisableClamshell on external power (its owner, with PianoPower's source state) |
| Power key short press | sleep / wake | wake: the kernel (bit 1, default); sleep: PianoPolicy at level 2, asked by PianoInput on the release (`policy.md` §5.1, built 2026-11-11); without it the Apple menu or `pmset sleepnow` |
| Volume-down, keyboard, USB-C as wake sources | off | `piano-sleep-wake` bits 8, 16, 4 |
| CPU idle | off; target `piano-cpuidle=2` (ret + cl5) in the daily profile after §6 I1-I2 | `piano-cpuidle=N` |
| The calendar from the PMIC RTC | off (`build-esp.py --rtc-offset N` planned for the daily ESP): every boot starts at 1970 until `settime.sh` | `piano-rtc=1 piano-rtc-offset=N` (k27 0060); §1.2: likely what makes PerfPowerServices spin (`ram-p9-rtc`) |
| PerfPowerServices, audiomxd (the idle spinners of §1.2) | on (stock) until §6.5's A/B | test images: `stage-boot-run.py --disable-job LABEL`; arguments: `PIANO_DENY_EXEC` / `build-esp.py --deny-exec PATH`; installed: `launchctl disable system/LABEL` |
| CPU clock in unattended test images | the fixed Power Saver level (`piano-cpufreq=2`) unless the governor is what is tested, then capped (`build-policy-test-images.sh`, 2026-11-12) | `drivers/thermal.md` §8 item 8 |

Boot arguments of 0062:

| Argument | Default | Meaning |
|---|---|---|
| `piano-sleep=1` | 0 | system sleep is suspend-to-idle; overrides the ADT's sleep-disabled |
| `piano-sleep-state=N` | 1 | the deepest level while suspended: 0 WFI, 1 ret, 2 cl5, 3 ss3 (LLCC island required) |
| `piano-sleep-poll=MS` | 100 | the wake sources' poll period (20..1000) |
| `piano-sleep-wake=MASK` | 1 | 1 power key, 2 cover open, 4 USB-C, 8 volume-down, 16 keyboard |
| `piano-sleep-max=S` | 0 (30 with a test) | automatic wake after S s |
| `piano-sleep-wdt=0` | 1 | no Gunyah watchdog across the suspend |
| `piano-sleep-test=S` | 0 | kIOPMSleepNow S s after boot completed and after each wake ... |
| `piano-sleep-test-count=N` | 1 | ... N times |
| `piano-sleep-cancel=1` (0064) | 0 | a driver's cancel of the suspend in progress is honoured (§3.7); else refused and logged |
| `piano-sleep-cancel-test=N` (0064) | 0 | the kernel's test caller asks to cancel suspend N at its PreSleep (as a driver would) |
| `piano-sleep-rpmh=1` (0086) | 0 | the DRV2 sleep / wake sets are written at each suspend's freeze and `ss3` is asked only after that (§3.8); `=2` also replaces a set found armed; needs `piano-sleep-state=3 piano-llcc-island-live=1`, else every flush is refused and the suspend stays at `cl5` |
| `piano-sleep-wdt-test=N` (0086) | 0 | suspend N's loop does not ping the Gunyah watchdog (a test of its bite while suspended) |
| `piano-gpu-sleep-ddr=1` (PianoA830, with `piano-gpu-suspend=1`) | 0 | at PreSleep SH0 / MC0 / ACV go into the kernel's DRV2 sleep set (asleep no bandwidth, awake the keepalive minimum) when the GPU is down, the scan-out stopped, the USB gadget disconnected and no USB host stack (§3.8 stage 2); needs `piano-sleep-rpmh=1` |
| `machdep.piano_sleep_max_next` (0082, sysctl, root read-write) | 0 | a one-shot timer for the next suspend only: root writes S (10..600) and the next suspend attempt wakes after S s by `timer`, in place of `piano-sleep-max` for that suspend; the attempt uses it up whatever its outcome (woken, aborted, cancelled), 0 clears it, an arm no suspend took within 600 s is dropped; out of bounds EINVAL, without `piano-sleep=1` ENOTSUP (nothing changes); the read gives the seconds armed (0 none). Unset, every suspend has `piano-sleep-max`'s timer as before and `machdep.piano_sleep` reads as before (its `max` stays the boot argument's). The installed profile (`piano-sleep-max=0`) gets unattended sleep tests with it |

Lines (0062): `piano-sleep: system sleep is suspend-to-idle: CPUs down to ret while suspended (OS-initiated), wake mask 0x1 (...),
poll 100 ms`; at boot completion `piano-sleep: the ADT's sleep-disabled is overridden (piano-sleep=1): system sleep is
suspend-to-idle`; then per suspend:

```
piano-sleep: test sleep 1 of 3 (piano-sleep-test): asking IOPMrootDomain to sleep now
IOCPUSleepKernel enter (piano: suspend-to-idle)
piano-sleep: wake sources: power key and volume-down PON APID <a>, cover gpio80 IO 0x.., keyboard gpio95 INTR_CFG 0x.., Type-C APID <t>   (first suspend)
piano-sleep: suspend 1: CPUs down to ret, wake on power-key timer, poll 100 ms, watchdog armed (32 s bite)
piano-sleep: automatic wake after 30 s (piano-sleep-max)
piano-sleep: suspend 1 entry: RPMh sleep aosd .., cxsd .., ddr ..
piano-sleep: suspend 1: woke after 30.0xx s by timer; ~300 polls, 0 IPIs, N spurious
piano-sleep: suspend 1 wake: RPMh sleep aosd .., cxsd .., ddr ..
IOCPUSleepKernel exit (piano: timer)
```
With `sudo sysctl machdep.piano_sleep_max_next=90` (0082) before a sleep: `piano-sleep: the next suspend wakes after 90 s (machdep.piano_sleep_max_next, once; arm 1; dropped if no suspend begins within 600 s)`, and at that suspend's entry `piano-sleep: automatic wake after 90 s (machdep.piano_sleep_max_next, once: cleared; piano-sleep-max 0 s)` in place of the `(piano-sleep-max)` line (a suspend cancelled before the park: `... machdep.piano_sleep_max_next's 90 s used up by the cancelled suspend (cleared)`); `=0` before it: `... cleared (was 90 s) ...`.
and `sysctl machdep.piano_sleep`: `on; state 1, poll 100 ms, wake mask 0x1, max 30 s; suspends 3 (aborted 0), last 30012 ms by
timer, total 90040 ms; wakes: power-key 0 lid 0 usb 0 volume-down 0 timer 3 irq 0 keyboard 0; LLCC island ...; rpmh ...`.

### 6. Test plan (order of risk)

Every test is a RAM boot (nothing written to the tablet; `build-ram-images.py`'s store guard gives other seeds `data-persist=0`)
with `piano-reset-after` as the backstop and every reset into ABL fastboot (0057), the USB console captured on the Mac
(`tooling/native/usb-console.py --capture S`, or the mailbox through `tooling/native/native-loop.sh IMAGE out/ram-pm-dump/...`).
A stuck tablet: power + volume-down for 15-20 s.

**Kernel levels.** The original 2026-11-12 test configuration selected 0060 for RTC, 0061 for idle, 0062 for sleep, 0063 for
the boot guard and 0064 for the live island and driver cancel. The tests below require 0061/0062, with 0064 for C0, C1, L2 and
L3. The 27.3 builder is `tooling/k273/build-k273-image.sh` with `K273_KERNEL`.

**Build** (the original 0061/0062 test configuration; current KC through the k273 wrapper, root-layout caveat in k273-line.md §4):
```sh
tooling/k273/prepare-k27-tree.sh 0062                                      # current 27.3 tree and relinked kernel
tooling/k27/test-piano-pm.sh                                               # host tests
K273_KERNEL=<prepared kernel-k273-0062-...-native.macho> PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k273/build-k273-image.sh   # KC + ADT
tooling/k27/build-pm-test-images.sh            # out/ram-pm-{base,probe,idle1,idle2,idle1pd,idle3,sleep0,sleep1,sleep2,sleepkey,measure}
                                               #   and the storage side's {ufssleep0,ufssleep1,ufsahit,ufsahitsleep,ufsmeasure}
tooling/k27/build-pm-test-images.sh cancel0 cancel llccsleep llccidle3   # 0064's C0, C1, L2, L3 (a 0064 kernel in the KC)
```
(`$K` = `$PIANO_K27_TREE`. Built offline here from an APFS clone of the k27 tree with its own object directory: kernel
sha256 `24940c6dd10bee7d…`, KC with the 14 native kexts `f0a92af1f3696fc4…`, layout check passed; images `ram-pm-probe`
`6581b37722ae39d9…`, `ram-pm-idle2` `f0332cca1569821f…`, `ram-pm-sleep1` `c6e3492ac15a9597…` — rebuild in the main checkout before a
run. For `sleepkey` with the cover: `PIANO_EXTRA_KEXTS=$PWD/out/k27/kext/PianoKeyboard.json` in the KC build.)

| # | Image | Risk | Run | Pass | On failure |
|---|---|---|---|---|---|
| P | `ram-pm-probe` (240 s) | read only (PSCI queries; RSC, AOP and LLCC reads: a fault would be an abort at boot) | unattended | the three `piano-pm:` lines; values recorded in §2.1/§3.6 | a missing line after `piano-pm: PSCI` names the region that faulted: drop that read |
| I1 | `ram-pm-idle1` (900 s) | low: retention returns like WFI | unattended, then 10 min idle at the login window, no cable for the measurement | per-CPU `ret` residency high at rest (> 60 %), `rejected 0`; desktop as usual | `rejected` > 0 with `last error -2`: the param is wrong for Gunyah: back to WFI (`machdep.piano_cpuidle_level=0`) and report |
| I2 | `ram-pm-idle2` (900 s) | low-medium: cluster votes, OSI | as I1 | `PSCI_SET_SUSPEND_MODE(OS-initiated) = 0`; `cl5` entries at rest; few `denied` | `= -3/-1`: rerun with `piano-cpuidle-pc=1` |
| I3 | `ram-pm-idle1pd` (300 s) | medium: the reset-vector path | unattended | `ret` entries with `N through the reset vector` growing, no hang | a hang → reset at 300 s: the resume path is incomplete (keep pd off; it is no saving) |
| I4 | `ram-pm-idle3` (300 s) | medium-high: CPU subsystem state | only if P showed the island reserved | `ss3` entries; RPMh `aosd`/`cxsd` may start counting | reset or stall: keep N = 2 |
| S1 | `ram-pm-sleep0` (600 s) | medium: the whole suspend path, CPUs in WFI | unattended: 3 cycles, 30 s each | three `woke after 30.0 s by timer`, `IOCPUSleepKernel exit`, the desktop back (USB console prompt, login window clock right), `sysctl machdep.piano_sleep` | `aborted: CPUs ... did not park`: the stuck CPU's thread (USB console `ps`); a hang: the watchdog resets in ≤ 32 s, the mailbox has the last line |
| S2 | `ram-pm-sleep1` (600 s) | as S1, in ret | unattended | as S1; fewer spurious returns | as S1 |
| S3 | `ram-pm-sleep2` (600 s) | cl5 while suspended + idle level 2 | unattended | as S1 | stay at S2 |
| S4 | `ram-pm-sleepkey` (1800 s) | attended wake sources | owner: after each test sleep press power (wake within a poll), then close and open the cover (with PianoKeyboard), plug/unplug USB-C, press volume-down | `woke ... by power-key / lid / usb / volume-down`, no immediate re-sleep after the power key, no spurious HID power press | a missed short press: raise `piano-sleep-poll` resolution (lower value) |
| M | `ram-pm-measure` (2400 s) | low (S2-S3 passed) | no cable: unplug at the login window, wait 40 min, plug back, capture | §6.4 | — |
| U1-U6 | `ram-pm-ufssleep0`, `ufssleep1`, `ufsahit`, `ufsahitsleep`, the installed seed with `ufssleep1`'s arguments, `ufsmeasure` | medium (the root disk's link): after S1-S2 | the storage side, `native-ufs-suspend=1` / `native-ufs-ahit=1000`: `drivers/ufs.md` §12.8 has the lines | there |
| L0 | every image above (GPU at `piano-gpu=2`) | read only (four LLCC loads Linux also makes) | unattended | `PianoA830: llcc: ISLAND1 (SCID 12) as found: ATTR0 ... ATTR1 ...: reserved / NOT reserved` and `llcc: island ready / NOT ready`; the values next to P's kernel line | the line before it names the addresses: drop that read, report |
| L1 | `ram-pm-island` (300 s) | medium: LLCC writes under Gunyah (an abort, or a slice changed under its user: PianoPower level 1 keeps the DSP stopped) | unattended | `llcc: piano-llcc-island=1: programmed and read back; ATTR0 0x7fffffff (AND view 0x7fffffff) ATTR1 0 ...` (or `already reserved`), `llcc: island ready` | `REFUSED ...` / `READ-BACK FAILED ... restored`: the slice stays as found, CX-off sleep off; record the line |
| G1 | `ram-pm-gsleep1` (600 s) | medium: the GPU down and its votes lowered across S2's suspends | unattended: 3 cycles, 30 s each | per cycle `gpu suspend #n: GPU down in X ms (... CX GDSC collapsed)`, `IOPlatformSleepAction -> PianoA830`, `gpu suspend: votes down ... CX 0x... -> 0x140`, the kernel's suspend lines, `IOPlatformWakeAction -> PianoA830`, `gpu resume: votes back`, `gpu resume #n: GPU awake in X ms (within the 100 ms bound)`; after each wake the desktop draws (`row0 GPU RUN`) | `REFUSED: still busy`: a client kept the GPU busy (rerun with the screen locked); a hang in the suspend: the watchdog resets, the mailbox ends at the last `gpu` line |
| G2 | `ram-pm-gsleep2` (600 s) | as G1, plus PianoDpu's panel sleep (B1e) | unattended | as G1 with `scanout stopped` and `DDR ... -> 0 MB/s (keepalive minimum)`; the panel back after each wake | `scanout running` after the wait: B1e's own lines (`panel: sleep ...`); raise `piano-gpu-suspend-display-ms` |
| G3 | `ram-pm-gsleep3` (600 s) | high: the rails' votes gone and ss3 while suspended, the island programmed, the UFS link in Hibern8 (`native-ufs-suspend=1`; USB and PCIe have no kOff yet) | attended, only after L1 showed `island ready` and G1/G2 passed | `CX 0x... -> 0 ... (the rails' votes gone)`; the RPMh line at wake: whether `cxsd` / `ddr` moved (the keepalive BCMs and CN0 still hold the DDR without a SLEEP set) | a reset: keep `piano-gpu-suspend-rails` at its default; the mailbox has the last line |
| GM | `ram-pm-gmeasure` (2400 s) | low (G1 passed) | as M | as M; the suspended current against M's (§6.4 step 3) | — |
| C0 | `ram-pm-cancel0` (600 s, 0064) | as S2 | unattended: 3 test sleeps of 30 s, `piano-sleep-cancel-test=2` without `piano-sleep-cancel=1` | `piano-sleep: piano-sleep-cancel-test=2: ... (refused: piano-sleep-cancel=0)` at boot; at suspend 2 `piano-sleep: piano-sleep-cancel-test asks to cancel the suspend (...): not honoured (piano-sleep-cancel=0): the sleep goes on (refusal 1)` followed by that suspend's usual lines and `woke after 30.0 s by timer`; three timer wakes, `sysctl machdep.piano_sleep` `cancelled 0; driver cancels off (0 cancelled, 1 refused)` | the suspend does not happen: the default is not off (report the lines) |
| C1 | `ram-pm-cancel` (600 s, 0064) | as S2 (a cancelled suspend parks nothing) | unattended, as C0 with `piano-sleep-cancel=1` | suspends 1 and 3 as S2; suspend 2: `IOCPUSleepKernel enter (piano: suspend-to-idle)`, `piano-sleep: suspend 2 cancelled by piano-sleep-cancel-test: ...: nothing is suspended, the system wakes`, `piano-sleep: suspend 2 cancelled before the park by piano-sleep-cancel-test (...)`, no `CPUs down to` / RPMh / `woke after` line for it, `IOCPUSleepKernel exit (piano: cancelled)`, the drivers' wake lines (PianoInput, PianoDwc3, PianoThermal ... `wake N`), `piano-sleep: test sleep 3 of 3 in 150 s`; the console continuous; `machdep.piano_sleep` `suspends 3 (aborted 0) ... cancelled 1; driver cancels on (1 cancelled, 0 refused)`; IOPMrootDomain's `piano-wake-reason` `cancelled` (`ioreg -r -n IOPMrootDomain -d 1`) | no wake after the cancel (the console stops): the watchdog is not armed on this path, `piano-reset-after` resets; report the last line |
| L2 | `ram-pm-llccsleep` (600 s, 0064) | L1's (the island's writes) + S2's | unattended: 3 test sleeps of 30 s; `piano-llcc-island=1 piano-llcc-island-live=1`, `piano-sleep-state=1` (no ss3) | the boot line `piano-pm: LLCC ISLAND1 (SCID 12): reserved ways X, bonus ways Y: ...` (the boot reading, before PianoA830), `piano-pm: LLCC ISLAND1 read again at each ss3 decision (piano-llcc-island-live=1) ...`; PianoA830's `llcc: piano-llcc-island=1: programmed and read back ...` (or `already reserved`); at each suspend `piano-sleep: suspend N: LLCC ISLAND1 read at the entry: reserved ways 0x7fffffff, bonus ways 0: reserved (piano-sleep-state < 3: ss3 not asked) (boot reading: NOT reserved)` and the first time `piano-sleep: LLCC ISLAND1 (SCID 12) now reserved: ...`; `machdep.piano_sleep` `LLCC island reserved (live: 3 reads, 3 reserved, last 0x7fffffff/0; boot not reserved)` | the entry reading equals the boot one although PianoA830 says programmed: the kernel reads another view than PianoA830 (report both lines); `REFUSED`/`READ-BACK FAILED` from PianoA830: as L1 |
| L3 | `ram-pm-llccidle3` (300 s, 0064) | medium-high (I4's: ss3 at run time) | unattended, only after L2 showed the entry reading reserved, and I1/I2 passed | `piano-cpuidle: level 3 with the LLCC island slice not reserved now: ss3 waits for it ...` (or, if already reserved at boot, the usual level-3 line), the first summary's `LLCC ISLAND1 (SCID 12) now NOT reserved ...` then, after PianoA830's programming, `now reserved: ... ss3 allowed`; per-CPU lines with `state ss3 entries N` growing, `rejected 0`; RPMh `aosd` may move; no `piano-llcc-island-ok` in the image | reset or stall: keep N = 2 (as I4); ss3 entries stay 0 with `now reserved`: the system state never fits (busy CPUs, PianoTouch's 2000 µs hold): run at the idle login window |
| W1 | `ram-p8-idle` (900 s) | low: only the paces of §1.1 change (PianoPolicy at level 1 sends nothing) | unattended, idle login window, Mac cable; the display sleeps by itself (macOS's timer: ~650 s in `ram-pm-idle1`) | `PianoA830: line ring 2048 x 160 bytes, logger thread running (woken by each line, a look once a second)`; `PianoA830: display power: following NativeGopDisplay's messages; display off: the mailbox looked at every 250 ms (...)`; `PianoA830: mailbox: a look every 100 ms while its doorbell rings ...`, then `PianoA830: gpu mailbox: the render server rings the doorbell: a look every 100 ms, no 1 ms polling (8 requests found after a ring, 0 without)` (or no such line: the plugin does not ring, the poll stays: record which); `PianoPolicy: watching NativeGopDisplay (the display power: a message per change, no tick)`; at the display's sleep `NativeGopDisplay: display off`, `NativeGopDisplay: display off: the VBL tick stopped, nothing queued or to refresh (stop 1; ...)`, PianoPolicy's `inputs: ... display off ...`; the eight `piano-cpuidle: cpuN ...` lines each minute: `ret entries` and residency against `ram-pm-idle1`'s (cpu6/7 ~178k at 34 %), before and after the display's sleep | GPU lines in one-second bursts (the logger printing only at its look): a lost wakeup, report the lines' timestamps; no `woken by each line`: an older KC |
| W2 | `ram-p8-idleold` (900 s) | as W1 | as W1, right after it | W1's KC with every old pace restored (`piano-gpu-logger-ms=1 piano-gpu-mailbox-poll=1 piano-gpu-mailbox-dark-ms=0 native-gop-display-vbl=0 piano-policy-display-tick=1`): `logger thread running (polling: piano-gpu-logger-ms)`, `mailbox: polled as before (piano-gpu-mailbox-poll=1: ...)`, `piano-policy-display-tick=1: ...`, no `VBL tick stopped`; its `piano-cpuidle:` lines next to W1's are the fixes' share (expected close to `ram-pm-idle1`'s) | W2 like W1: the wakeups are elsewhere (§1.1's step after 1-4: a CPU profile) |
| C2 | `ram-p8-cancel` (600 s, 0064) | as C1: a cancelled suspend parks nothing, and the switches keep the UFS link and the GPU up (refused, the one suspend is S2's with both up) | unattended: one test sleep 150 s after boot; `native-ufs-suspend=1 native-ufs-suspend-cancel=1 native-ufs-suspend-abort-test=1 piano-gpu-suspend=1 piano-gpu-suspend-cancel=1 piano-gpu-suspend-fail-test=1 piano-sleep-cancel=1` | at boot `NativeUfs: power: native-ufs-suspend=1: in the power tree; ... and the kernel is asked to cancel the sleep (native-ufs-suspend-cancel=1)`, `PianoA830: gpu suspend: piano-gpu-suspend-cancel=1: ...`; at the sleep (either driver first) `NativeUfs: power: suspend 1 ABORTED by native-ufs-suspend-abort-test=1 (as I/O in flight; nothing held or touched)`, `NativeUfs: power: suspend 1 aborted (I/O in flight (test: native-ufs-suspend-abort-test)): asked the kernel to cancel this sleep (native-ufs-suspend-cancel=1): cancelled, nothing is suspended (1 cancelled, 0 refused)`, `PianoA830: gpu suspend #1: REFUSED (piano-gpu-suspend-fail-test=1: a failed entry, the GPU not touched); ...`, `PianoA830: gpu suspend #1: cancel of the sleep: taken, nothing is suspended (a normal wake follows)`; then `IOCPUSleepKernel enter (piano: suspend-to-idle)`, `piano-sleep: suspend 1 cancelled before the park by NativeUfs (...)` (or `by PianoA830`), `IOCPUSleepKernel exit (piano: cancelled)`, the drivers' wake lines, the console continuous, no `woke after` line; `machdep.piano_sleep` `cancelled 1` | `refused (piano-sleep-cancel=0, ...)` from both: the KC's kernel predates 0064 (then a normal S2 suspend and `woke after 30.0 s by timer`); no NativeUfs line at the sleep: it did not join (its boot `power:` line) |

The GPU's rows come after S1-S2 passed without the GPU's part and after the stall right after a bring-up is understood
(`forensics-2026-11-11.md` §5, R3): G1 adds a GPU transition at every suspend and resume. Build: `tooling/k27/build-pm-test-images.sh
island gsleep1 gsleep2 gsleep3 gmeasure` from the same KC (its PianoA830 has the arguments; nothing changes without them). G2 needs
B1e's own test first (`drivers/dpu.md` §8.3, image e0). Built offline here on the 0063 kernel (KC with the 21 native kexts
`194d9df11531e4de…`, the native kext rule passed): `ram-pm-island` `63fb764808660f96…`, `ram-pm-gsleep1` `3e905a31a23aec0a…`,
`ram-pm-gsleep2` `b0ffdee6ce89a3b4…`, `ram-pm-gsleep3` `c33688c73d62fd49…`, `ram-pm-gmeasure` `11ce4501356874a5…`; rebuild in the main
checkout before a run.

**The next unattended queue (2026-11-12; these follow the pol-*/pm-* images already queued).** One KC: `K27_KERNEL=<kernel-k27-0064-native.macho>
PIANO_EXTRA_KEXTS=$(tooling/k27/build-native-piano-keyboard.sh | tail -1) PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh`,
then `tooling/k27/build-policy-test-images.sh gpuslot` and `tooling/k27/build-pm-test-images.sh cancel0 cancel llccsleep llccidle3`.
Each image's own arguments (on top of its script's BASE; `piano-reset-after` is the run's length, every reset into ABL fastboot):

| Order | Image | Its arguments | Proof (console) |
|---|---|---|---|
| 1 | `ram-pol-gpuslot` (600 s) | `piano-power=1 piano-thermal=2 piano-policy=2 piano-gpu-dcvs-max=607 piano-policy-lpm=1` | `policy.md` §9 P7: `PianoPolicy: PianoA830: 4 GPU ceiling slots ...: Power Saver's ceiling is client 1 ...`, `PianoPolicy: PianoA830: GPU ceiling 342 MHz (Power Saver's GPU ceiling; client 1, the power profile's slot)`, `PianoA830: gpu ceiling 342 MHz (power profile's; slots thermal 0, power profile 342, 0, 0 MHz; the lowest wins; #1)`, `PianoThermal: [Ns] cpufreq: profile Power Saver (PianoPolicy)`, then `ceiling 1785 MHz (on power; profile Power Saver)` |
| 2 | `ram-pm-cancel0` (600 s) | `piano-sleep=1 piano-sleep-state=1 piano-sleep-test=150 piano-sleep-test-count=3 piano-sleep-max=30 piano-sleep-cancel-test=2` | C0: `... asks to cancel the suspend (...): not honoured (piano-sleep-cancel=0): the sleep goes on (refusal 1)`, three `woke after 30.0 s by timer` |
| 3 | `ram-pm-cancel` (600 s) | as 2 plus `piano-sleep-cancel=1` | C1: `piano-sleep: suspend 2 cancelled before the park by piano-sleep-cancel-test (...)`, `IOCPUSleepKernel exit (piano: cancelled)`, `test sleep 3 of 3 in 150 s`, suspends 1 and 3 `woke after 30.0 s by timer` |
| 4 | `ram-pm-llccsleep` (600 s; after `ram-pm-island`, L1) | `piano-sleep=1 piano-sleep-state=1 piano-sleep-test=150 piano-sleep-test-count=3 piano-sleep-max=30 piano-llcc-island=1 piano-llcc-island-live=1` | L2: `piano-pm: LLCC ISLAND1 read again at each ss3 decision ...`, PianoA830's `llcc: piano-llcc-island=1: programmed and read back`, each suspend's `LLCC ISLAND1 read at the entry: reserved ways 0x7fffffff, bonus ways 0: reserved (piano-sleep-state < 3: ss3 not asked) (boot reading: NOT reserved)` |
| 5 | `ram-pm-llccidle3` (300 s; after 4, `ram-pm-idle1`, `ram-pm-idle2`) | `piano-cpuidle=3 piano-llcc-island=1 piano-llcc-island-live=1` | L3: `piano-cpuidle: level 3 with the LLCC island slice not reserved now: ss3 waits for it ...`, then `piano-cpuidle: LLCC ISLAND1 (SCID 12) now reserved: ... ss3 allowed` and `state ss3 entries N` (N > 0) in the per-CPU lines |
| 6 | `ram-p8-idle` (900 s) | `piano-cpuidle=1 piano-policy=1` | W1: `logger thread running (woken by each line, a look once a second)`, `display off: the VBL tick stopped ...` after the display's sleep, the mailbox's doorbell line (or its absence), `PianoPolicy: watching NativeGopDisplay (the display power: a message per change, no tick)`; the per-CPU `ret entries` against `ram-pm-idle1`'s |
| 7 | `ram-p8-idleold` (900 s) | as 6 plus `piano-gpu-logger-ms=1 piano-gpu-mailbox-poll=1 piano-gpu-mailbox-dark-ms=0 native-gop-display-vbl=0 piano-policy-display-tick=1` | W2: the old paces' lines (`polling: piano-gpu-logger-ms`, `polled as before (piano-gpu-mailbox-poll=1 ...)`), no VBL stop; the per-CPU lines next to 6's |
| 8 | `ram-p8-cancel` (600 s; after C1) | `piano-sleep=1 piano-sleep-state=1 piano-sleep-test=150 piano-sleep-test-count=1 piano-sleep-max=30 piano-sleep-cancel=1 native-ufs-suspend=1 native-ufs-suspend-cancel=1 native-ufs-suspend-abort-test=1 piano-gpu-suspend=1 piano-gpu-suspend-cancel=1 piano-gpu-suspend-fail-test=1` | C2: `NativeUfs: power: suspend 1 aborted (I/O in flight ...): asked the kernel to cancel this sleep ...: cancelled`, `PianoA830: gpu suspend #1: cancel of the sleep: taken`, `piano-sleep: suspend 1 cancelled before the park by NativeUfs (...)` (or PianoA830), `IOCPUSleepKernel exit (piano: cancelled)` |

Build of 6-8: `tooling/k27/build-pm-test-images.sh p8idle p8idleold p8cancel` from the same KC (into `out/ram-p8-idle`, `-idleold`,
`-cancel`). The BASEs: pm and p8 images `piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-power=1 piano-power-period=10 piano-usb=2
piano-input=1`; the policy image `piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-usb=2 piano-input=1 piano-power-ps=1
piano-power-period=10 piano-keyboard=2 piano-backlight=2 piano-cpufreq=3`. A failure row of each is in its table above (`policy.md`
§9 for 1).

Built offline 2026-11-12 from an agent worktree, the kernel in a scratch APFS copy of the k27 tree (0053-0063 as the tree has them,
plus `patches/k27/0064`, which `patch -p1` and `git apply --check` take cleanly and which reproduces the built sources byte for byte;
the k27 tree itself untouched): `test-piano-pm.sh --kext` passes against that kernel (the contract's `cancelSystemSleep` compiles as a
kext, 304 imports resolved); `build-native-image.sh` with it and PianoKeyboard: `native kext rule: 24 native kexts linked, none from
outside this repository`, every vtable check 0 problem slots, KC `26489b3f440305cb…`; with the default 0059 kernel 23 kexts link as
before. Images (`verify-ram-images.py` PASS): `ram-pol-gpuslot` `593e2fd733b9335a…`, `ram-pm-cancel0` `9f51ce9959314141…`,
`ram-pm-cancel` `ddb15c2bf07c95e8…`, `ram-pm-llccsleep` `d997ad089a283d63…`, `ram-pm-llccidle3` `40ab2f76044a1c46…`; the longest
command line 824 bytes. The kernel's hash depends on the tree's path (its `__FILE__` strings): build 0064 in the k27 tree and rebuild
the images in the main checkout before a run.

Built offline later on 2026-11-12 from an agent worktree (main `4ba2da3` + this page's §1.1 and §3.7 changes) (`PIANO_A830_METAL=0`, the main
checkout's Turnip stage as the seed, read only): the default build (kernel 0059) `native kext rule: 23 native kexts linked, none
from outside this repository`, every vtable check 0 problem slots, KC `bdeda56baf953d50…`; the test KC with the 0064 kernel
(`01d4ef0ceaea3bfe…`) the same 23 kexts and checks, KC `3eadee4c2bb5180e…`; images (`verify-ram-images.py` PASS) `ram-p8-idle`
`f99aa6972c3a5ed6…`, `ram-p8-idleold` `b02f75cf39d87fc5…`, `ram-p8-cancel` `e44a6ea5decaead8…`, the dump `fda1823f24eb9377…`; the
longest command line (`-cancel`) 961 bytes. Rebuild in the main checkout before a run.

#### 6.4 The measurement (A/B)

PianoPower's line every 10 s (`piano-power=1 piano-power-period=10`, all images): `[Ns] battery: V mV, I mA (discharging), P %
(R/F mAh), ...`; the current is the two packs' sum, negative while discharging. With the cable out (a host keeps the HS PHY out
of L2 and charges or supplies):

1. **Idle desktop, display on** (login window, no input, same brightness): `base` vs `idle1` vs `idle2`, the mean current from
   minute 2 to 9. Also `machdep.piano_cpuidle_level` 0 → 2 → 0 in one boot from the USB console (one line per change), which
   removes the boot-to-boot noise.
2. **Display off**: `pmset displaysleepnow` in each, the same window. With PianoBacklight (`PM_EXTRA=piano-backlight=2`) this
   is the backlight's share.
3. **Suspended**: `measure`: the lines stop during the suspend; the average current asleep is the remaining-capacity difference of
   the last line before and the first after, divided by the time asleep (`woke after S s`): `ΔmAh × 3600 / S` mA. 30 min at
   300 mA is 150 mAh, well above the gauge's resolution; with CX collapse (§3.6) a longer window is needed.

Expected (inferred; to be replaced by the numbers): idle with the display on, `idle2` 5-15 % below `base` (more once DVFS and the
interrupt work cut the wake-ups); display off another 0.5-1.5 W; suspended, a fraction of the display-off idle (no thread wakes,
CPUs parked), still hundreds of mW while the rails keep their votes; with §3.6 done, tens of mW and `cxsd`/`ddr` accumulating with
the time asleep.

#### 6.5 The idle-load A/B (P11, P9: 2026-11-12)

§1.2's question, unattended at the idle login window on the Mac's cable, 900 s each: what PerfPowerServices and audiomxd cost, and
whether the clock jump is PerfPowerServices' cause. `tooling/k27/build-p9-test-images.sh [base off rtc deny gov diag]` packaged
the original 27.0.1 test images; **for any new run, build the KC and base image through `tooling/k273/build-k273-image.sh` with
`K273_KERNEL` (27.3 only)** rather than the retired k27 path. The historical configuration was a KC with 0061 (the 0064 kernel), the Turnip stage's seed and trust cache. Every image is pm-idle1's profile
(`piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-power=1 piano-power-period=10 piano-usb=2 piano-input=1
piano-cpuidle=1`) plus `pc-sample=30 exec-log=1 sample-name=PerfPowerServices,audiomxd sample-period=300`, and its seed's boot job
runs `tooling/k27/cpu-reports.sh` (staged by `tooling/k27/stage-boot-run.py`, Data volatile): the two daemons' launchd jobs and
overrides, the busiest processes every 5 minutes, and the CPU-resource reports spindump writes for them, all on the console as
`cpu-reports:` lines. The order of the queue is the table's.

| # | Image | Change against base | Pass (console) | On failure |
|---|---|---|---|---|
| A | `ram-p9-base` (required) | none: the reference | as pm-idle1: `piano-cpuidle: cpu6 ... state ret ... residency ~34%` (cpu0/1 ~50 %); `pc-sample: task PerfPowerServices kernel 0.. user 12...`; `caught burning CPU` for both; `cpu-reports: job: <pid> ... com.apple.PerfPowerServices` (the label observed on 27.0.1; use the current 27.3 report's label), `cpu-reports: ps 5 min:` with PerfPowerServices near 100 %; `cpu-reports: report PerfPowerServices_....cpu_resource...` and its `| ` lines: the `Path:` (the executable `deny` names) and the **heaviest stack**, the function that spins; the same for audiomxd | no `cpu-reports:` line: the boot job did not run it (`/dev/console` not mirrored: then rebuild with `stderr-log=1` and the reporter's lines arrive as `fd1:`); no report but the burning lines: spindump did not write one, `sample:` lines (pc, lr, frames, the region) are the fallback |
| B | `ram-p9-off` (required; the fix's A/B partner) | `com.apple.PerfPowerServices` and `com.apple.audiomxd` disabled in the seed's override database | `cpu-reports: override: "com.apple.PerfPowerServices" => disabled` (and audiomxd); no `job:` line, no exec of either (`exec-log`), no `caught burning CPU`, neither in `pc-sample: task`; **per-CPU idle up**: the eight `piano-cpuidle:` lines' `ret` residency against A's (expected: cpu0-2 and cpu6/7 well above A's 30-50 %, the sum over the eight cores at least one core more idle), fewer `ret entries` on cpu6/7 if audiomxd's message loop was theirs; the login window as in A (`NativeGopDisplay: ... non-black`, 0 WindowServer exits, no new `Denying core dump` names) | the login window stops or a daemon waits (no SecurityAgent, WindowServer exits): a client of the disabled services blocks; record which, keep the daemon and try `deny` |
| C | `ram-p9-rtc` (`P9_RTC_OFFSET` from `tooling/native/rtc-offset.py`) | `piano-rtc=1 piano-rtc-offset=N`: the calendar right from the start (k27 0060) | `piano-rtc: count N + offset M = X, 2026-... UTC: the calendar starts there`; no `settime:` change; **PerfPowerServices**: no `caught burning CPU`, small in `pc-sample` and `ps`, its first instance not exiting (no `exit: pid 87 PerfPowerService status 0`) → §1.2's clock hypothesis holds and the fix is the RTC calendar; audiomxd as in A | PerfPowerServices spins as in A: not the clock; A's report names the loop |
| D | `ram-p9-deny` (optional) | `PIANO_DENY_EXEC=/usr/libexec/PerfPowerServices,/usr/libexec/audiomxd` | `k27-deny-exec=/usr/libexec/mobileactivationd,/usr/libexec/PerfPowerServices,/usr/libexec/audiomxd` in the boot args; `exit: pid N xpcproxy status 0x4e00` about every 10 s, no exec of either daemon; idle residency as B's (the respawn attempts are the difference) | an exec of the daemon: the current 27.3 path differs (A's report `Path:` line): fix `EXECS` |
| E | `ram-p9-gov` (optional; after B) | B + `piano-thermal=1 piano-cpufreq=3 piano-power-ps=1` (on the cable: Balanced's 3532 / 4089 MHz ceiling, pol-observe's condition) | `drivers/thermal.md` §8 item 8: `cpufreq d0 NCC0: now 384 MHz ...` mostly (busy avg a few %), `own work N us/s` small, no `polling every 10 ms` at rest; `thermal limit` lines only above 90 C | cluster 0 high with B's idle figures: the governor itself (report its lines) |
| F | `ram-p9-diag` (optional, 600 s, not a measurement) | A + `iokit-log=PerfPowerService,audiomxd sc-trace=PerfPowerService,audiomxd` | the services both daemons look up (`iokit: audiomxd services: ...`), the failing calls with their paths (`sc: audiomxd N err E ...`) | a console flood (the spin is such calls): its first lines are the answer |

Capture with `usb-console.py --capture 940` per image (P7: the capture must cover `piano-reset-after` plus the boot). Reading:
`python3 tooling/native/boot-timeline.py <capture>.times.txt --execs | grep -E 'PerfPower|audiomxd|login'`; the residency is the
last four `piano-cpuidle:` blocks of each run (the display may sleep after ~650 s; compare like with like); `grep -a 'cpu-reports:'
<capture>.txt` gives the reports.

Built offline 2026-11-12 from an agent worktree (`PIANO_A830_METAL=0`: the main checkout's Turnip stage, `out/turnip-a830/stage`,
seed identity `f61764674739968c`, as `ram-pm-idle1` had; one KC for these and the policy images: the 0064 kernel
`01d4ef0ceaea3bfe…`, this page's PianoThermal and PianoKeyboard (`PIANO_EXTRA_KEXTS`, inert here), 24 native kexts, the native kext
rule passed, `8abff49adba7c86d…`; ADT `66161d6588895ed3…`). Seeds: `report` `018414d76e2f9c67`, `off` `cdb5dc165f4ce5a1` (the
Turnip stage's trust cache unchanged). Images (`verify-ram-images.py` PASS, Data volatile, no `-v`, longest command line 878
bytes): `ram-p9-base` `e841ee0bfe4bb0b6…`, `ram-p9-off` `9382144d99d72171…`, `ram-p9-rtc` `1beefb86f6486dc1…` (`P9_RTC_OFFSET`
from that night's rtc run by `rtc-offset.py`), `ram-p9-deny` `dbc1dd5dc09e7449…`, `ram-p9-gov` `b62db2500d6a368d…`, `ram-p9-diag`
`6efaaf5a673285fd…`, the dump image `ram-p9-dump` `c4d62771c314faaa…`. The kernel's hash depends on the k27 tree's path: rebuild in
the main checkout before a run if the queue's other images are built there.

### 7. Risks and limits

- **A broken idle or suspend path hangs the tablet**: everything is opt-in; the watchdog covers the suspend path; test images
  reset on their own. The idle path has no watchdog of its own: a CPU that never returns from CPU_SUSPEND shows as a stall until
  `piano-reset-after`'s reset (0056's watchdog bites if the timer stops).
- Gunyah facts are from its public source; the Qualcomm parts (StateID validation, the watchdog handler, the production
  configuration) are not public: the probe and I1/I2 settle them.
- The poll-based wake misses a power-key press shorter than a poll period; PianoInput's 32 ms debounce means it never saw such
  presses as presses either.
- A driver that keeps polling hardware it powered off, or touches a gated block on wake before it is clocked, can fault: each
  driver's `on` must re-enable before access (§4).
- The SPMI observer channel of the PON (and the Type-C block) is shared with PianoInput (PianoPower): the kernel waits for a
  command in flight before its own; during the freeze it is the only reader. A read racing PianoPower at the suspend entry can
  give one wrong value in a log line.
- Time: an RTC alarm wake (Linux's rtcwake) is not offered: `piano-sleep-max` is the timer, and `machdep.piano_sleep_max_next`
  (k27 0082) a one-shot one for the next suspend. powerd's scheduled wakes (`pmset schedule/relative wake`, DHCP renewals) are
  still not serviced.
- The GPU's suspend (§4): its host votes are the system's only CX/MX/DDR votes, lowered at PreSleep while drivers outside the power
  tree may still run and while UFS (its link in Hibern8 at most, its clocks on: `drivers/ufs.md` §12.2), USB and PCIe stay clocked:
  the rails' default floor is NOM_L1 for that reason, and `piano-gpu-suspend-rails=0` is safe only once those are gated. A GPU that
  cannot go down normally stays up and the sleep goes on without its share. The 0064 opt-in cancel covers a failed GPU entry as
  described in §3.7.
- Not done: RPMh sleep/wake sets (kernel; SH0/MC0/CN0's keepalive minimum persists through the sleep without them), PDC wake
  routing, PSCI SYSTEM_SUSPEND (needs CPU_OFF/ON in ArmCpu), macOS dark wakes (every wake is full; a cancelled suspend wakes fully
  too). Built, not run (0064, opt-in): the kernel's re-read of the LLCC island at each ss3 decision (§3.6, tests L2/L3) and a
  driver-initiated cancel of a suspend (§3.7, C0/C1); its two callers (NativeUfs, PianoA830) are opt-in too (C2).

### 8. Files

`patches/k27/0061-*.patch` (`osfmk/arm64/piano_pm.c`, `piano_pm.h`, `piano_pm_policy.h`; hooks in `cpu.c`, `arm_init.c`;
`machdep.piano_cpuidle*` in `bsd/dev/arm64/sysctl.c`), `patches/k27/0062-*.patch` (the suspend in `piano_pm.c`; `IOCPU.cpp`,
`IOPMrootDomain.cpp`, `clock.c`, `machdep.piano_sleep`), `patches/k27/0064-*.patch` (the live island and the cancel in
`piano_pm.c`/`piano_pm.h`, `osfmk/arm64/piano_s2idle_policy.h`; the window's hooks in `IOCPU.cpp` and `IOPMrootDomain.cpp`, its
platform function there), `tooling/k27/piano-pm/` (the policy headers `piano_pm_policy.h` and `piano_s2idle_policy.h`, their host
tests, a contract check driver), `tooling/k27/test-piano-pm.sh`, `tooling/k27/build-pm-test-images.sh`, `package/include/PianoPowerContract.h`
(on every kext's include path through `build-native-kext.py`), `package/include/PianoDisplayFollow.h` (the display's state by
NativeGopDisplay's messages, §1.1), `package/PianoA830/board/PianoGpuIdle.h` (the mailbox server's pace; `board/tests/test_gpu_idle.cpp`).
The watchdog's owner and the boot guard: `patches/k27/0063-*.patch`,
`boot-guard.md`. The GPU's part: `package/PianoA830/adreno830/A830Suspend.h` (its host test `tests/test_a830suspend.cpp`), the gate in
`A830PowerState`, the steps in `Adreno830Start.cpp`, `Sm8750RpmhHostRailsSet`, the IOKit side and the LLCC island in
`package/PianoA830/board/PianoA830.cpp` with `PianoLlccIsland.h` (`board/tests/test_llcc_island.cpp`); the images L1, G1-G3, GM in
`tooling/k27/build-pm-test-images.sh`. The idle load (§1.2, §6.5): `tooling/k27/build-p9-test-images.sh`, `tooling/k27/stage-boot-run.py`
(a staged seed with files, boot-job commands and launchd overrides added), `tooling/k27/cpu-reports.sh` (on the tablet), the deny list in
`tooling/bootimg/build-ram-images.py` (`deny_exec`, `PIANO_DENY_EXEC`) and `tooling/persist/build-esp.py --deny-exec`; PianoThermal's
side in `package/PianoThermal/Governor.h` (CoreLoad), `Cluster.h` (the ceiling, the clock tier) and `drivers/thermal.md` §8 item 8.
