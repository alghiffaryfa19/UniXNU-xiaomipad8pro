# Thermal and CPU frequency: TSENS, protection, SCMI performance: PianoThermal

## Daily status (2026-11-27)

- **Installed v13.1y12u.** High Power is the daily default. The Android-aligned CPU and GPU frequency curves and thermal
  limits were verified on installed v13.1y12l on November 26, with the GPU table up to 1100 MHz. The v13.1y12u install and reboot
  verified the 80/75% charge hold and Charge Pump OFF (`CPControl=2`, no `machdep.piano_power_cp_arm`).
  [Daily install](../results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [November 26 install results](../results-2026-11-26.md#install)
- **Board temperatures.** PianoThermal supplies PianoPower with readings from **11 PMIC ADC thermistors**, including battery,
  charger and connector temperatures. All 11 channels were verified on the tablet by November 13.
  [Hardware backlog, B6](../BACKLOG-hardware.md#2-backlog-b1b15)
- **Energy Modes.** Low Power, Automatic and High Power set via `pmset` reached the power and thermal policy on installed
  v13.1y12l on November 26. The recorded v13.1y12u 5 V check exercised High Power → Low Power → High Power. The System
  Settings picker still needs live verification on both power sources.
  [5 V charging and Low Power results](../results-2026-11-27.md#live-5-v-usb-c-charging-and-low-power-check) · [Hardware backlog, B5](../BACKLOG-hardware.md#2-backlog-b1b15)

## Sensor faults

- A CPU cluster needs a fresh, plausible TSENS reading from every zone in its cooling map. A missing zone selects the
  cluster's slowest level. The normal recovery timer starts when the complete set reads below the release threshold.
  Only new TSENS polls advance the CPU ladder. Wake restarts the cooldown dwell and the critical confirmation interval.
  At `piano-thermal=2`, incomplete TSENS coverage holds the configured passive GPU ceiling even when the remaining zones
  read cool. A fault alone never triggers critical shutdown.
- ADC sample age includes time spent suspended. The charging API and CPU skin policy retain their three-period freshness
  window, and the GPU APIs retain two periods. Only fresh, plausible, enabled channels count. Virtual skin requires all
  inputs except when a fresh GPIO readback confirms the DSP owns the charger channel. The charger conversion requires
  matching high-impedance readbacks before and after it. ADC publishes each completed round ahead of diagnostic output.
- With CPU skin protection enabled, a fault uses the lowest existing skin steps, 748.8 and 1017.6 MHz, across Energy Modes.
  CPU bursts and launch/input boosts require a valid skin reading. The GPU skin guard caps at 734 MHz or its previous
  lower limit during a skin or XO fault, including a docked/mobile table change. The full-OPP guard refreshes the ADC
  validity masks on every guard round. A legacy macOS GPU thermal policy also holds its existing lower cap during an
  incomplete TSENS poll.

## B5 Energy Mode verification

PianoPower publishes `ExternalConnected` through `IOPMPowerSource`. powerd owns the selected Energy Mode per source and posts
`com.apple.system.lowpowermode` and `com.apple.system.highpowermode`. The policy agent checks that the two flags are stable
across consecutive reads and commits them together through `machdep.piano_policy_energy`. PianoPolicy sends
`piano-thermal-profile` to PianoThermal and writes GPU ceiling slot 1 in PianoA830.
IOPMrootDomain carries system power notifications. The selected mode reaches the drivers through the agent.
[Energy Mode plumbing](../policy.md#12-energy-mode-the-applesmc-stand-in-step-e1-2026-11-22) · [System power contract](../power.md) · [CPU and GPU ceilings](gpu-dvfs-thermal.md#energy-mode-transitions-and-the-budget-actually-enforced)

The expected readback below applies on AC and battery with the daily profile rule (`piano-policy-profile=2`) and full CPU OPP table.

| System Settings | `pmset` `powermode` | LPM / HPM | CPU profile and scene | GPU slot 1 |
| --- | ---: | --- | --- | --- |
| Low Power | 1 | 1 / 0 | 1, Power Saver with the normal skin table | 342 MHz |
| Automatic | 0 | 0 / 0 | 2, Balanced with the normal skin table | Cleared |
| High Power | 2 | 0 / 1 | 3, nolimits skin scene | Cleared |

- The CPU host tests cover all six directed transitions on both sources at cool, warm, hot and stale skin inputs. Low Power and
  Automatic share normal-scene hysteresis. The High Power table monitors its 51/50 °C band even while another scene is selected.
  A latched High Power skin step blocks boosts until its clear threshold. Mode changes also preserve the separate 95/87 °C die
  ladder. Low Power wins when both mode flags are set.
  [Thermal host tests](../../package/PianoThermal/tests/thermal_shutdown_stress_host.cpp)
- The GPU host tests cross both power sources with both the docked and mobile skin tables. Entering High Power preserves GPU
  hysteresis and the lower stale-ADC cap. A 160 MHz PianoThermal slot wins over the 342 MHz Low Power slot. Clearing the passive
  slot leaves the Low Power slot or the GPU skin guard in force, according to the selected mode.
  [GPU host tests](../../package/PianoA830/board/tests/test_gpu_dvfs_thermal.cpp)
- The battery mapping fixture checks source reporting on dock and undock with positive, idle and negative pack current. The mock
  picker verifies active `pmset -g` reporting, both saved `pmset -g custom` preferences, the notification and driver readbacks,
  thermal ceiling precedence, and preference restoration through the unattended workflow.
  [Power source host tests](../../package/PianoPower/tests/battery_host.cpp) · [Picker host tests](../../tooling/native/piano-gui-checks/tests/test_energy_picker.py)

### B5/B6 host audit (2026-11-28)

- Separate flag writes and reads could expose an intermediate Energy Mode. Malformed notification values could also be
  interpreted as Automatic, and a transient read or write failure could leave the driver stale. The agent checks the two
  values, retries failed synchronization, and reconciles after subscribing and on source changes. The individual sysctls
  remain available for diagnostics and older builds. PianoPolicy atomically claims the retained power-source and keyboard
  service pointers when publication callbacks overlap. The daily setting stays High Power. The `pmset` defaults job manages
  sleep and display timers, with powerd retaining both saved Energy Mode preferences. [Power mode contract](../policy.md#12-energy-mode-the-applesmc-stand-in-step-e1-2026-11-22)
- The CPU driver previously reset skin hysteresis on a scene change and could use a cached cool poll to release a die step.
  Scene histories now persist, and a firmware level readback above the effective cap triggers a corrective request. Repeated
  SCMI refusals back off ordinary changes for one second after 20 consecutive refusals or a transport failure. A successful
  level request clears the streak. Both clusters' ceiling requests have priority during recovery, including an unacknowledged
  increase that could have taken effect. Boot-boost thermal steps and report-mode restoration use the current ceiling. A
  confirmed shutdown requests both CPU minima before halting. The full table samples battery capacity when it takes effect,
  on wake, and when the measured source changes with the Android-reference ceiling armed. Bursts can expire or close at the
  skin threshold between load decisions. The first post-wake CPU load sample starts a new window.
  [Thermal regression fixture](../../package/PianoThermal/tests/thermal_shutdown_stress_host.cpp)
- GPU votes can see a switchover between the external slot and an internal guard cap. HFI and wake read both limits together,
  and a critical park requested before DCVS startup remains in force after startup. Legacy TSENS faults and stale full-OPP
  ADC inputs keep conservative caps. A vote timestamp that precedes a concurrently published heartbeat does not falsely expire
  the newer heartbeat, and each guard round releases its IOKit matching dictionary. The 160 MHz passive slot beats the 342 MHz
  Low Power slot when active, and clearing either slot preserves the other votes and the internal guard.
  [GPU regression fixture](../../package/PianoA830/board/tests/test_gpu_dvfs_thermal.cpp)
- The charging policy now accepts the PMIC ADC's full plausible range of −40–125 °C. Previously a valid battery sample
  at 90 °C or higher could be discarded while a cool pack gauge still counted. The battery NTC's hot, cold, current and
  warm-float limits require a fresh NTC release. Connector and charger holds also apply to charge-pump admission and exit. Shutdown
  preserves charging thermal stops and caps during the 5 V handoff. The existing 80/75% hold and daily Charge Pump OFF setting
  still apply. The buck retains its existing lower-current fallback when an
  optional board sensor is unavailable. [Charging regression fixture](../../package/PianoPower/tests/policy_host.cpp)
- Critical confirmation still requires at least two fresh readings spanning 1 s at or above the configured threshold.
  An unobserved interval longer than the greater of 100 ms and twice the fast poll period restarts confirmation. The
  critical-state GPU park and CPU minimum requests precede the optional halt. The GPU park remains latched for the boot.
  For log-only operation, a complete fresh TSENS set below the clear point is required for state recovery.

The host matrices exercised 6,750 CPU cases and 864 GPU cases with ASan, UBSan and compiler warnings treated as errors.
The CPU fixture includes a simultaneous mode change, critical confirmation and ADC/TSENS timeout on each power source.
The host arm64e kexts linked against the macOS 27.3 collection, with no unresolved imports or driver vtable mismatches.
[CPU matrix](../../package/PianoThermal/tests/thermal_shutdown_stress_host.cpp) · [GPU matrix](../../package/PianoA830/board/tests/test_gpu_dvfs_thermal.cpp)

### Unattended and hands-on checks

1. Record `pmset -g batt`, `pmset -g`, and both saved modes from `pmset -g custom`. Confirm the daily charge hold is 80/75%
   and Charge Pump is OFF. Keep the power source steady for each pass, including on AC when the battery is idle or discharging.
2. For the command-line pass, use `sudo pmset -c powermode <mode>` on AC or `sudo pmset -b powermode <mode>` on battery.
   Check the readbacks below after each change. For the unattended GUI pass, use the opt-in `gui-energy-picker` action with
   the installed desktop and Accessibility prerequisites. It checks propagation within 15 seconds, then checks fresh readbacks
   after restoring both saved preferences. [Unattended picker procedure](../tools/gui-checks.md#battery-energy-mode-picker)
3. For the hands-on pass, open **System Settings → Battery**, open the picker for the active source and select **Low Power**,
   **Automatic** and **High Power**, starting with a mode other than the current one. Verify `pmset -g` under `Currently in use`,
   that only the active source's saved preference changes, and that both `notifyutil -g` mode states and the matching
   `machdep.piano_policy_lpm` / `machdep.piano_policy_hpm` values match the table. Check `machdep.piano_cpufreq_state` for the
   CPU profile and compare the written slot in `machdep.piano_policy` with the cap in `machdep.piano_gpu_state`. A lower thermal
   cap is valid in every mode.
4. Restore and verify the original preferences on AC and battery, quit System Settings, and repeat on the other source. Record
   the picker result for each source. The host audit leaves the installed picker result pending.

## Historical bring-up notes

The design, boot arguments, test plans and measurements below describe the builds under test at the time.

Status: code, 2026-11-11. `package/PianoThermal` is built, host-tested (`thermal_host: all passed`; the sensor map checked against
the DT: 47 sensors) and linked into the native KC (kernel 0059: `com.unixnu.driver.PianoThermal: linked, ... 374 pointers`, none
from outside this repository), inert without `piano-thermal` / `piano-cpufreq`; **`piano-thermal=1 piano-cpufreq=3` ran on the
tablet 2026-11-12 in the thermal probes `ram-pol-observe` and `ram-pol-suspend` (§8 item 8)**; the level 2 protection steps and the
sleep hooks have not run. Template: `README.md`. B6, the eleven
PMIC board thermistors (battery, charger, connectors, skin, ...) and `piano_thermal_board_temps()` for charging safety: §12
(`piano-thermal-adc=1`, host-tested, linked; **ran on the tablet 2026-11-12**, §12.10; all 11 channels by 2026-11-13, [results-2026-11-13.md](../results-2026-11-13.md)). 2026-11-11 (host-tested, linked, not run): PianoPolicy's
`"piano-thermal-profile"` (§5, `docs/policy.md` §5.2) and the power-tree join for system sleep (§5, `docs/power.md` §4).
2026-11-11 (host-tested, linked, not run): the TSENS upper/lower threshold interrupts behind `piano-thermal-irq=1` (§13; default
off; native SPI delivery under Gunyah unproven, the batched test §13.8 settles it). 2026-12-01 (K11 audit rank 8): the path is
**default on** — on unless `piano-thermal-irq=0` (§13): the interrupts, a 5 s base poll at rest (`piano-thermal-irq-poll-ms`),
every failure, missed or stormy interrupt still today's polling for the rest of the boot; `piano-thermal-irq=0` is the A/B.

### 1. Purpose and gate

The native system had no temperature readout and no CPU frequency control. The GPU login screen already reached 57 C (PianoA830's own
reading; its DCVS holds 160 MHz from 70 C), the tablet is used daily in a charging stand, and the battery drains fast. PianoThermal
gives (a) the SoC's temperatures on the console and in the IORegistry, (b) a conservative protection policy, (c) the CPU clusters'
performance level over SCMI, a fixed "battery" level for an A/B test against the battery current, and a load-based governor with
Ubuntu's power-profile caps. Gates daily use and any session long enough to heat the SoC (plan R4); battery life (open question 1).

### 2. Hardware facts

Sources: DT = `out/inputs/piano-boot.dtb` (Ubuntu's running DT); UH = `docs/ubuntu-history/device.md` §2.6, §2.7, §3.4; TSV2 = Linux
`drivers/thermal/qcom/tsens-v2.c`, CPUCP = Linux `drivers/mailbox/qcom-cpucp-mbox.c` (Ubuntu's tree; GPL, as the specification
only); SCMI = Arm DEN0056; A830 = Adreno830 `Sm8750Tsens` (13T, SM8750); K90 = the REDMI K90 XNU port's `annibale_cpufreq.c`
(SM8750); pins in `package/PianoThermal/UPSTREAM`.

| Item | Value | Source | State |
|---|---|---|---|
| TSENS | four `qcom,sm8750-tsens` / `qcom,tsens-v2`: TM `0xc228000`/`0xc229000`/`0xc22a000`/`0xc22b000`, SROT `0xc222000`..`0xc225000` (0x1000 each), 15/7/16/9 sensors, IRQs "uplow" SPI 771-774 / "critical" SPI 484-487 (level high, the GIC; uplow when the path is live — on unless `piano-thermal-irq=0` (§13); critical never) | DT | verified (`check-tsens-irq.py`) |
| Sensor map | tsens0: aoss0, cpu-0-{0..5}-{0,1} (1..12), cpuss-0-{0,1}; tsens1: aoss1, cpu-1-{0,1}-{0,1} (1..4), cpuss-1-{0,1}; tsens2: aoss2, gpuss0-7 (1..8), modem0-3, camera0-1, video; tsens3: aoss3, nsphvx0-2, nsphmx0-3, ddr. Cooling maps: cpu-0-* → cpu0's policy, cpu-1-* → cpu6's, gpuss* → the GPU | DT thermal-zones | verified (`check-thermal-map.py`) |
| Stock trips | the nine CPU hotspots (cpu-0-0-0, cpu-0-2-\*, cpu-0-4-\*, cpu-1-\*) passive 105 C / 5 C (polling 10 ms while passive), the seven others cpu-0-* 118 C / 8 C; hot 120, critical 125; gpuss* passive 105, critical 125; others hot 120, critical 125; PMIC temp-alarms passive 95, hot 115 | DT, UH | verified |
| Heating | one prime-core load: a zone 34.5 → 91 C in 0.26 s (~200 C/s); stock (4.32 GHz) holds these zones at a median 102.4 C, never above 105.5 C | UH | measured on Ubuntu |
| Readout | TM_Sn_STATUS `0xa0+4n`: [11:0] signed deci-C, VALID bit 21 (MIN..MAX status 16-20); thresholds `0x20+4n` (lower [11:0], upper [23:12]), critical `0x60+4n`; TRDY `0xe4`; SROT HW_VER `0x0`, CTRL `0x4` (EN bit 0, SENSOR_EN [18:3], temperature format bit 21) | TSV2 | status word verified on SM8750 (A830, K90); SROT/thresholds inferred |
| Access | Ubuntu's tsens driver reads both ranges at EL1 under the same Gunyah stage 2 | DT, UH | inferred |
| Board NTCs | 11 `generic-adc-thermal` sensors on the PMK8550 ADC5 gen3 (xo, msm, flash, wifi, display, backlight, conn2, battery, conn, quiet, charger1), monitoring only on Ubuntu | DT, UH | verified; read by B6 with `piano-thermal-adc=1` (§12: a conversion is a write to the ADC's SDAM) |
| CPU clusters | cpu0-5 (MPIDR Aff1 0..5, `E`), cpu6-7 (Aff2 1, `P`); `power-domains` "perf" = SCMI perf domain 0 / 1; no `qcom,cpufreq-hw` node, no CPU OPP table (the levels come from the firmware) | DT, `dts/piano.dts` | verified |
| SCMI | `arm,scmi`, `protocol@13` (perf); `mboxes` CPUCP channel 0 (tx), 2 (rx); `shmem` `0x17b4e000` + `0x200` (tx), `+0x200` (rx) | DT | verified |
| CPUCP mailbox | `qcom,sm8750-cpucp-mbox`: reg 0 rx `0x16430000`, reg 1 tx `0x17830000`; doorbell = tx + `0x100 + 8*ch + 4` = `0x17830104` (any value) | DT, CPUCP | verified (source); hardware-verified on K90 |
| Levels | K90: perf 4.0 with level indexing, "NCC0" 16 levels 384-3532.8 MHz, "NCC1" 16 levels 1017.6-4320 MHz, sustained 4089.6 MHz (above it: boost); Ubuntu's minima 384 / 1017.6 MHz | K90, UH | **needs-boot** on piano (`piano-cpufreq=1` logs them and the level the boot stages left) |
| Profiles | Ubuntu (schedutil): Power Saver cpu0-5 ≤ 1785.6, cpu6-7 ≤ 1958.4 MHz, GPU ≤ 342; Balanced 3532.8 / 4089.6 MHz (boost off), GPU ≤ 1100; Performance 3532.8 / 4320 (boost) | UH | verified (Ubuntu, on the device) |
| Votes | none: TSENS is always-on; SCMI perf is the CPUCP's; PianoThermal takes no GCC/RPMh lock | | verified (code) |

### 3. Ubuntu as the specification

`tsens-v2.c` + `tsens.c` (`get_temp_tsens_valid`: VALID retry, `tsens_hw_to_mC`: sign-extend 12 bits, x100 for v2), the zones'
step_wise governor (one cooling step per polling interval at/over the trip, back under trip - hysteresis); `qcom-spmi-adc5-gen3.c`
+ `qcom-vadc-common.c` for the NTCs (B6, §12: the conversion protocol and the codes; the curve is derived, not taken);
`scmi-cpufreq.c`, `arm_scmi/perf.c` and `shmem.c` for the perf domains (DESCRIBE_LEVELS paging, level indexing, polled transfers,
levels above sustained = boost); `qcom-cpucp-mbox.c` for the doorbell; TuneD profiles for the caps (§2).

### 4. UniXNU template to build on

No UniXNU kext reads TSENS or drives SCMI for piano. Taken (facts, no code): A830's status decode (PianoA830 uses it for the GPU
sensors), K90's SCMI addresses and polled transport on the same SoC, UniXNU-sheng `CpuFreqProbe.cpp`'s mode ladder and governor
shape (SM8550 EPSS: not piano's registers). PianoThermal is new code (GPL-2.0-or-later), portable parts host-tested: `Tsens.h`
(map, decode, poll), `Policy.h` (state machine), `Cluster.h` (a cluster against its trips), `Scmi.h` (transport, perf codec),
`Governor.h` (fixed/governor/thermal limit).

### 5. IOKit family / ABI

`PianoThermal : IOService` on `IOPlatformExpertDevice` (personality in `tooling/k27/kext/PianoThermal.json`), one kernel thread.
Properties: `TemperaturesDeciC` (dict: cpu0/cpu1/gpu/nsp hottest), `SensorsDeciC` (data: int16 [4][16], -32768 = no reading),
`ThermalState`, `PeakDeciC`, `CpuFreq` (cluster0/1 MHz), `piano-thermal`, `piano-cpufreq`. GPU: at passive
`callPlatformFunction("piano-gpu-ceiling", khz)` on PianoA830's registered service (reversible, cleared below passive; no link
dependency; §10.5, in PianoA830 since 2026-11-11), else and at critical PianoA830's exported
`adreno830_dcvs_park()` (lowest level and bus for the rest of the boot); `adreno830_thermal_state()` (read). All are no-ops while
PianoA830 is inert. The GPU's own caps stay PianoA830's (its default 342 MHz = Power Saver's GPU maximum). Not used, on purpose: IOPMrootDomain's `kIOPMOverTemp` (an emergency *sleep*: no sleep natively),
`systemPowerEventOccurred(kIOPMThermalLevelWarningKey)` (the root domain's thermal warning, which makes it prefer sleep and treat full
wake as unsustainable), `shutdownSystem()` (kIOReturnUnsupported in k27); macOS thermal pressure is a userspace notification: no
clean KPI. The shutdown is the kernel's own halt path `reboot_kernel(RB_HALT)`: processes signalled, disks synced and unmounted,
IOKit's shutdown notifications (IOPMrootDomain `handlePlatformHaltRestart`), PSCI SYSTEM_OFF (k27 0053).
CPU load: XNU's per-processor idle time from `processor_info(cpu_to_processor(i), PROCESSOR_CPU_LOAD_INFO)` (recount, 1/hz s ticks:
±10 ms per 100 ms tick), busy = (wall - idle - PianoThermal's own time on that core) / wall, the busiest core per cluster
(`Governor.h` CoreLoad; since 2026-11-12: the thread's polls, SCMI waits and load reads are timed and left out, the window that
holds the per-core clock measurement makes no decision, and a tick without a busy figure is no decision instead of a 0 % one).
Power source: the `IOPMPowerSource`'s `ExternalConnected` (PianoPower with `piano-power-ps=1`), unknown = battery caps. Polling
tiers (`Cluster.h` pollTier): base 1 s (the governor's 100 ms tick when it runs); 250 ms once the hottest sensor reaches 70 C;
10 ms (Linux's passive polling) while any sensor is within 10 C of its trip (cpu-* zones: of the 90 C ceiling, so from 80 C), a
cluster is thermally limited, or a cluster runs above 2.5 GHz (where a prime-core load heats at ~200 C/s) while the hottest sensor
is at 70 C or more; above 2.5 GHz and cooler, every 100 ms (the `clock` tier: the governor's own tick, so no wakeup of its own;
one such period adds at most ~22 C at that rate, under 92 C from under 70 C). Before 2026-11-12 the fast-clock rule was 10 ms at any
temperature: 100 wakeups a second whenever the governor sat above 2.5 GHz. With `piano-thermal-irq=1` the upper-threshold interrupt
stands in for the warm tier and the fast-clock rules while every sensor is under 85 C, and the base relaxes to 5 s (§13.4). The idle states (PSCI cpuidle) are another driver's: not touched.
**Suspend hooks** (for the suspend driver; docs/power.md's contract when it lands): `int piano_thermal_suspend_prepare(void)` masks
every sensor's lower-threshold interrupt (`TM_UPPER_LOWER_INT_MASK` 0x10 bits 0..n-1, clears pulsed 1→0 at 0x0c; Linux
08e750858038) and, while PianoThermal does not service the uplow interrupt itself, the upper ones (bits 16..) too; critical
untouched; returns the controllers masked, -1 if already prepared. `void piano_thermal_suspend_finish(void)` restores the masks
found. Also as `callPlatformFunction("piano-thermal-suspend-prepare", int *result)` / `"-finish"` on the PianoThermal service. They
map the controllers themselves (work without `piano-thermal`) and are the kext's only TSENS writes.
**System sleep** (2026-11-11; `docs/power.md` §4, `Governor.h` SleepPlan, host-tested): PianoThermal is in the power tree
(`pianopower::join` in `start`). `setPowerState(off)` parks the thread at the top of a poll (no SCMI request, no TSENS read in
flight; the clusters stay at their level, nothing to power), and with `piano-thermal-sleep-mask=1` calls
`piano_thermal_suspend_prepare()`; `on` calls `piano_thermal_suspend_finish()` for what that off masked (not when another caller
had prepared first) and runs the thread again: the first zone update is at once, the power source is read again at the next CPU
tick. Default `piano-thermal-sleep-mask=0`: the threshold interrupts are left as found, since no TSENS interrupt is taken natively
(its SPI has no handler and stays disabled at the GIC); the contract's rule is "masked when interrupts are used". The ADC thread
(§12) is not parked (a conversion in flight at the freeze is a read error after the wake, §12.5). Lines: `system sleep: in the power
tree (0): the thread parks while suspended`, `[Ns] sleep: the thread is parked (no SCMI, no TSENS); threshold interrupts as they
are (piano-thermal-sleep-mask=0)`, `[Ns] wake N: polling again`. With `piano-thermal-irq=1` the interrupts are used, so a sleep
masks as with `piano-thermal-sleep-mask=1`, and while that path is live the hooks mask only the lower ones (Linux's rule, §13.6).
**The power profile** (2026-11-11; `docs/policy.md` §5.2, `Governor.h` Profile, host-tested): `callPlatformFunction(
"piano-thermal-profile", false, (void *)(uintptr_t)mode, ...)` on this service, any thread: 0 the caps by the power source (as
before), 1 Power Saver whatever the source (the `-bat0/-bat1` ceilings), 2 Balanced whatever the source (`-ac0/-ac1`), 3 High
Power (§14, 2026-11-22); else
`kIOReturnBadArgument`, and `kIOReturnUnsupported` without CPU frequency control (`piano-cpufreq` < 2). An atomic the governor reads
every tick: the power source it hands `Governor::tick` / `enforce` becomes battery for 1, external for 2 (a lower ceiling applies at
once); the fixed level (mode 2) has no power caps and ignores it. One line per change (`[Ns] cpufreq: profile Power Saver
(PianoPolicy)`), the property `piano-thermal-profile` (0/1/2, with `piano-cpufreq` >= 2), and the 30 s report names it (`ceiling
1785 MHz (on power; profile Power Saver)`).
**Board thermistors** (B6, §12, `piano-thermal-adc`): a second kernel thread `piano-thermal-adc`; properties
`BoardTemperaturesDeciC` (dict: batt, charger, conn, conn2, msm, quiet, xo, wifi, display, backlight, flash; working channels only),
`BoardAdc` (dict: each channel `ok` / `no reading yet` / `off: <why>`), `BoardAdcState` (`off`, `starting`, `running`,
`stopped: <why>`), `piano-thermal-adc`; for charging safety `int piano_thermal_board_temps(struct piano_board_temps *)`
(`package/include/PianoBoardTemps.h`) and `callPlatformFunction("piano-thermal-board-temps", struct piano_board_temps *)` (§12.7).

### 6. Boot args

| Argument | Default | Effect |
|---|---|---|
| `piano-thermal=N` | 0 | 0 off (probe declines, nothing mapped); 1 readout: loads only; 2 readout + protection |
| `piano-thermal-shutdown=1` | 0 | at level 2's critical state: halt (`reboot_kernel(RB_HALT)`); 0 logs only |
| `piano-thermal-warm=<C>` / `-margin=<C>` | 85 / 10 | warm (a log line); critical = stock critical (125) - margin, held 1 s |
| `piano-thermal-poll-ms` / `-log-s` / `-delay` | 1000 / 30 / 0 | base poll and policy period; report period; start delay (s) |
| `piano-thermal-warm-poll=<C>` / `-warm-ms` | 70 / 250 | the warm tier: from this hottest reading, poll this often |
| `piano-thermal-fast-ms` / `-fast-mhz` | 10 / 2500 | the fast tier (near a trip or the ceiling, limited, or a cluster above this clock from `-fast-temp` up); also the thermal limit's step |
| `piano-thermal-fast-temp=<C>` / `-clock-ms` | 70 / 100 | 2026-11-12: a cluster above `-fast-mhz` polls at the fast tier only from this hottest reading up, else every `-clock-ms` (5..100) |
| `piano-thermal-gpu-mhz` | 160 | the reversible GPU ceiling at passive (when PianoA830 offers it) |
| `piano-thermal-clock=0` / `-srot=0` | 1 / 1 | skip the per-core clock measurement / the SROT reads; since 2026-11-12 the measurement (it binds a thread onto every running core) waits while the display is off (NativeGopDisplay's `piano-display-power`), `piano-thermal-clock=2` measures then too (before) |
| `piano-cpufreq=N` | 0 | 1 report (SCMI messages, nothing set); 2 fixed level; 3 governor. Implies `piano-thermal=1` |
| `piano-cpufreq-cap=<MHz>`, `-cap0`, `-cap1` | 1785 / 1958 (Power Saver) | mode 2: each cluster at the fastest level ≤ cap (and ≤ sustained); mode 3: a hard ceiling when given. A cap admits its whole MHz (1785 admits 1785.6) |
| `piano-cpufreq-bat0/1`, `-ac0/1` | 1785/1958, 3532/4089 | mode 3 ceilings on battery or power unknown (Power Saver) / on external power (Balanced) |
| `piano-cpufreq-hispeed0/1`, `-min0/1` | 1500/1800, 0 | mode 3: level at ≥ 90 % busy; floor |
| `piano-cpufreq-tick-ms` | 100 | mode 3 load decision period (20..1000) |
| `piano-cpufreq-boost=S` | 0 | (2026-11-14, `docs/boot-time.md` §11) the boot boost: every cluster that allows LEVEL_SET at its sustained level (3532.8 / 4089.6 MHz) from the start until S s of uptime (0..3600), the cluster thermal limit (`piano-cpufreq-hot`, 90 C) on top in every mode, then the mode's own level; implies `piano-cpufreq=1` (whose clusters then go back to the level the boot stages left: ~2.0 / ~1.0 GHz on 2026-11-14's boots). Ran on the tablet 2026-11-15 (probe ufs5): the clocks were the boot-time lever, but the 120-s boost peaked 97.3 C against the 92 C line (the cluster limit's ladder traded levels against an all-core ramp and its release let the peaks re-climb), so the boost now carries its own back-off (`-step` / `-end` below). Lines: `cpufreq: boot boost: ...` and `cpufreq: boot boost back-off: ...` at the start, `domain N: boot boost at M MHz (uptime T ms)`, `domain N: boost: capped at N C: M MHz` per step, `boost: N C ends the boot boost (the thermal back-off, ...)`, `domain N: boot boost over at S s of uptime / at N C: ...`. Host test `thermal_host` testBoost |
| `piano-cpufreq-boost-cap=<MHz>` | 0 | the boost no faster than that (both clusters) |
| `piano-cpufreq-boost-step=<C>` / `-end=<C>` | 88 / 90 | (2026-11-15, ufs5r3) the boost's own thermal back-off, absolute C on the hottest CPU sensor of both clusters (Cluster.h `cpuHottest`): at `-step` the boost's own cap steps one level down per `piano-thermal-fast-ms` — never up again in that boot, unlike the cluster limit, which releases — and at `-end` the boost is over at once (every domain takes its boost-over transition on that poll). `-step=0`: the end alone. Host test `thermal_host` testBoost |
| `piano-cpufreq-hot` / `-release` / `-cut` | 90 / hot - 5 / 125 - margin | cluster thermal limit (modes 2, 3), absolute C for every cpu-* zone; since 2026-11-12 a 90 C ceiling by default, at every `piano-thermal` level (P9: §8 item 8), never above a zone's stock passive trip (105 / 118 C: a higher value is that trip); `-hot=0`: the stock trips with their hysteresis (the old default) |
| `piano-thermal-adc=N` | 0 | B6 (§12): 0 off (no SPMI access); 1 the eleven board thermistors on the PMIC ADC (writes: the ADC SDAM's conversion bytes); 2 the same with each round's raw codes. Implies `piano-thermal=1` |
| `piano-thermal-adc-s` | `-log-s` (30) | the ADC round period, 5..3600 s (the first round right after the start survey, after `-delay`) |
| `piano-thermal-sleep-mask=1` | 0 | a system sleep also masks the threshold interrupts (the suspend hooks, §5); 0: the thread is parked only |
| `piano-thermal-irq=0` | 1 (the interrupts; 0: today's polling) | §13: the TSENS upper/lower threshold interrupts (SPI 771-774), default on since 2026-12-01 (K11 rank 8): a proof on each controller at the first poll, then the interrupts; any failure, missed or stormy interrupt: today's polling for the boot. Needs `piano-thermal` ≥ 1 (or an argument that implies it); a system sleep then masks as with `-sleep-mask=1` |
| `piano-thermal-irq-up=<C>` / `-down=<C>` | 85 / 70 | the window of every sensor: up 50..104, down 30..up - 5 |
| `piano-thermal-irq-poll-ms` | 5000 | the base poll at rest (1000..60000); 0: only the report's polls (`-log-s`); never the governor's tick |
| `piano-thermal-irq-hold-ms` | 1000 | the fast tier after an upper interrupt (100..10000) |
| `piano-thermal-irq-test=N` / `-test-s` | 0 / 120 | the synthetic test (§13.8): per controller the hottest sensor's upper threshold N tenths of a degree above its reading (1..200), for that many seconds (10..600), then its window back |

### 7. Kernel archive / component

Native kext `com.unixnu.driver.PianoThermal`, listed in `configs/k27-native-kexts.txt` after PianoA830 (named as a library: its GPU
hooks). Build: `tooling/k27/build-native-piano-thermal.sh` (host tests, the DT map check when `out/inputs/piano-boot.dtb` and dtc
exist, objects, import check); `build-native-image.sh` maps it. Breadcrumbs: `piano_thermal_state`, `piano_thermal_hottest_deci`.
B6 adds `tests/adc_host.cpp` and the ADC map check (`tooling/k27/check-adc-map.py`) to that script and `PianoThermalAdc.cpp` as the
kext's second object; it exports `piano_thermal_board_temps`. The uplow interrupt (§13) adds `package/common/tests/run.sh`,
`tests/uplow_host.cpp` and the interrupt table check (`tooling/k27/check-tsens-irq.py`) to that script and `PianoThermalIrq.cpp` as
the third object (it imports `armcpu_spi_attach` / `armcpu_spi_count` from the kernel).

### 8. Hardware test plan

All RAM boots with the cable, owner present. Every level is off by default, so a bad image is fixed by its arguments.

1. **Level 1** (read only):
   `PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-thermal=1" tooling/k27/build-native-image.sh`
   then `tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img`. Expected (numbers are examples):
   ```
   PianoThermal: start: piano-thermal=1 piano-cpufreq=0 shutdown=0 poll 1000 ms, log every 30 s, warm 85 C, critical margin 10 C, ...
   PianoThermal: level 1: readout only: loads, nothing written
   PianoThermal: tsens0 cpu0 @0xc228000: version 2.x.y (0x...), ctrl 0x...: enabled, 15 sensors enabled (DT 15, matches), result temperature
   PianoThermal: tsens0 cpu0: TM int-en 0x..., up/low status 0x0, critical status 0x0, trdy 0x1; hardware thresholds: critical ..., upper ...
   PianoThermal: scmi: tx channel @0x17b4e000 (read only): status 0x1 (free), flags 0x0, length ..., last header 0x...
   PianoThermal: running: the sensors every 1000 ms (every 20 ms near a trip), the policy every 1000 ms, a report every 30 s
   PianoThermal: [0s] cpu0 41.2 C (s7 cpu-0-3-0), cpu1 43.0 C (s3 cpu-1-1-0), gpu 45.1 C (s4 gpuss3), nsp 39.8 C (s8 ddr); peak 43.0 C (cpu1 s3); state normal
   PianoThermal: [0s] reads: 1 polls, 47 loads, 0 without VALID, 0 implausible, 0 stale stand-ins
   PianoThermal: [0s] clock (dependent adds, MHz): cpu0/0 1017 ... cpu6/1 4320 cpu7/1 4320
   PianoThermal: [30s] ... ; a830 52.0 C          (once PianoA830's DCVS runs)
   ```
   Pass: four controllers enabled with the DT's sensor counts, plausible readings that rise with load, a830's value close to the
   gpu line. The clock line answers "did the boot stages leave the prime cores fast?" without any message.
2. **piano-cpufreq=1** (report): the same command with `piano-thermal=1 piano-cpufreq=1`. Expected: `cpufreq: SCMI performance
   protocol 4.0, 2 domains`, per domain `"NCC0"... 16 levels (MHz): ...` and `at boot N MHz (level i of 16[, at or above sustained:
   the boot stages left it fast])`, every 30 s `cpufreq d0 NCC0: now N MHz (boot N MHz); ...` and `scmi: N messages, 0 failed`.
3. **A/B for the battery** (on battery, screen on, idle desktop, 15 min each; PianoPower's `[30s] battery: ... mA` is the measure):
   ```sh
   PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-thermal=1" tooling/k27/build-native-image.sh
   for m in "report:piano-cpufreq=1" "saver:piano-cpufreq=2" "gov:piano-cpufreq=3"; do
     PIANO_RESET_AFTER=900 PIANO_EXTRA_ARGS="piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-usb=2 piano-power=1 piano-thermal=2 ${m#*:}" \
       python3 tooling/bootimg/build-ram-images.py --fd out/fd/piano-uefi-A-bundled.fd --fd-name A-bundled --kc out/k27/kc-k27-native.bin \
       --trust out/turnip-a830/stage/kernel.macho.trustcache --seed out/turnip-a830/stage/scratch-data.img --adt out/adt/piano-k27.adt \
       --utc "$(date +%s)" --out "out/ram-cpufreq/${m%%:*}"
   done
   ```
   Expected in `saver`: `cpufreq: domain 0: fixed at the fastest level <= 1785 MHz (and <= sustained): 1785 MHz; thermal limit: stock
   trips ...` (domain 1: 1958), the 30 s lines `now 1785 MHz`; in `gov`: `governor every 100 ms ...`, `power source: on battery` (or
   `power unknown (battery caps)`), residency mostly at the slowest level when idle (`384 MHz 9x%`). Compare the mean battery
   current of the three sessions; a lower cap (`piano-cpufreq-cap=1000`) is a fourth point.
4. **Level 2** (protection) once level 1 shows sane readings: `piano-thermal=2`. Nothing visible below 85 C. Lines: `state normal ->
   warm: ...`, `polling every 10 ms: a sensor is within 10 C of its trip`, `[30s] polling: base ... ms, warm ... ms, fast ... ms`,
   `PASSIVE: ... GPU capped at 160 MHz ...` (or `GPU parked ...; PianoA830 has no reversible ceiling`), `critical threshold met ...`,
   `CRITICAL: ... NOT shutting down (log only)`. `piano-thermal-shutdown=1` only after a session showed no wild readings.
5. **System sleep and the suspend hooks** (with the suspend driver's first s2idle test, `docs/power.md` §6 S1): each suspend
   `[Ns] sleep: the thread is parked (no SCMI, no TSENS); ...` and after the wake `[Ns] wake N: polling again`, the 30 s lines
   continuing. With `piano-thermal-sleep-mask=1` also `suspend prepare: lower and upper threshold interrupts masked on 4 controllers:
   tsens0 0x...->0x7fff7fff tsens1 ...->0x7f007f ...`, after the wake `suspend finish: ... back on 4 controllers`. A sleep that
   still ends at once with these lines points at another wake source; fewer than 4 controllers: a mapping failed.
5a. **The profile** (`docs/policy.md` §9 P4, PianoPolicy at level 2 with `piano-cpufreq=3`): on power `sysctl -w
   machdep.piano_policy_lpm=1` → `cpufreq: profile Power Saver (PianoPolicy)` and the next 30 s lines `ceiling 1785 MHz (on power;
   profile Power Saver)` (cluster 1: 1958); `=0` → `cpufreq: profile by the power source (PianoPolicy)`, `ceiling 2400 MHz (on
   power)` (the policy images cap the governor at 2400 / 2438 MHz since 2026-11-12, item 8; uncapped it reads 3532).
6. **Board thermistors** (B6): one RAM boot with `piano-thermal=1 piano-thermal-adc=1` (and `piano-power=1` for the gauges'
   temperature to compare); the procedure, the expected lines and what failures mean: §12.8.
7. **The uplow interrupt** (`piano-thermal-irq=1`): two RAM boots, the synthetic test and the governor; §13.8.
8. **The governor at an idle login window** (P9 of 2026-11-12). Found: `ram-pol-observe` and `ram-pol-suspend` (`piano-cpufreq=3`,
   `piano-thermal=1`, the Mac's cable, so Balanced's 3532 / 4089 MHz ceiling) held cluster 0 at `now 3532 MHz ... 99%`, `busy avg
   94-96% max 100%` for the whole 15 minutes, cpu0 102-103 C, peak 105.8 C, the stock 105 C trip the only limit, and the packs at
   -620 to -987 mA on the cable (`logs/usb-console/20261112-025216`, `-030826`). Cause (**verified** against `ram-pm-idle1` and
   fast1's profile, `power.md` §1.2): real load. PerfPowerServices spins a core in every boot, and the governor's busy figure is
   the busiest core of the cluster, so one spinning thread anywhere on cluster 0 reads ~100 % at any clock and pins the cluster at
   its ceiling (schedutil does the same). The governor's own work was not the cause: a 10 ms poll is 47 device loads (tens of µs,
   **inferred**; the report now prints the measured `own work N us/s`), well under 1 % of one core against a 94-99 % reading, and
   the clock measurement runs once in 30 s; but the 10 ms tier ran for as long as the clock was above 2.5 GHz, 100 wakeups a second. Changed
   (host-tested, `thermal_host`): the 90 C ceiling at every level (one level down per 10 ms from 90 C, up per second under 85 C;
   never above the stock trip), the own time left out of busy and the clock-measurement window dropped, the fast-clock rule fast
   only from 70 C (100 ms below), and the policy images no longer run the governor uncapped (`build-policy-test-images.sh`: the
   fixed Power Saver level, the governor only for P4/P7 and capped at 2400 / 2438 MHz). The test: `ram-p9-gov` (`power.md` §6.5:
   the governor with the spinners off, `piano-power-ps=1` on the cable as in pol-observe) should show cluster 0 near the bottom of its table (`384 MHz` mostly, `busy avg` a few %),
   `own work` under a few ms/s, `polling: ... clock N ms` only while above 2.5 GHz, and with a real load the 90 C ceiling's lines
   (`thermal limit N MHz (N limited polls ...)`) before any sensor passes 92 C; a hotter reading than that is a failure (report
   the polling line: the tier was not fast).

Failure meanings: `NOT MAPPED` (no mapping: nothing read from that controller); `NOT ENABLED` / `DIFFERS` (the boot stages left
TSENS off or partly configured: readings will lack VALID); `ADC CODES` (result format is codes: the decode is wrong); many `without
VALID` or `implausible` (stale controller); `NO READING ... protection is blind` (no usable sensor for 5 s); `scmi: ... status 0x0
(BUSY)` at level 1 (a message left in flight: `piano-cpufreq` will time out); `cpufreq: SCMI performance protocol: no answer (-100
channel never free | -101 no answer)` (the CPUCP does not serve the channel natively: nothing changed); `level ... refused` (the
firmware's own limits; after 20 the domain is left alone); a hang right after `running:` (a core that never takes the bound
thread of the clock measurement: boot with `piano-thermal-clock=0`).

### 9. Fallback

Without the arguments nothing is mapped. The hardware's own protection stays: TSENS critical thresholds (logged at level 1) and the
CPUCP's limits management; PianoA830's own GPU rule (160 MHz from 70 C) is independent of this kext. Without `piano-cpufreq` the
clusters stay at the level the boot stages left (open question 1).

### 10. Open questions

1. Which levels did the boot stages leave? (`piano-cpufreq=1`; NCC1 at 4.32 GHz would be a battery drain modes 2/3 remove.)
2. Does the CPUCP serve SCMI natively under Gunyah at EL1 as on K90? (`piano-cpufreq=1`.)
3. Are the TSENS hardware thresholds (critical / upper) programmed by the boot stages? (level 1's threshold line.)
4. **The upper-threshold interrupt**: implemented 2026-11-11 behind `piano-thermal-irq=1` (§13), as proposed here (lower 70 C /
   upper 85 C on every sensor, the handler masking and waking the thread, today's tiers until every sensor is under 70 C, a 5 s
   base at rest, the suspend hook keeping upper armed), with the lower interrupt ending the hot phase, a proof at the start, and
   a fallback to polling. Open: does Gunyah deliver SPI 771-774 natively (§13.8)?
5. **PianoA830: a reversible DCVS ceiling** (implemented 2026-11-11 as proposed, host-tested in `test_a830idle`; the board logs
   `PianoA830: gpu ceiling N MHz (...)` and `gpu ceiling cleared`, the first 8 changes then every 10th, 100th, ...; a ceiling set
   before S10 applies when the DCVS starts). Behaviour without a caller:
   identical (the ceiling is 0 = none).
   - `A830Dcvs.h`, under `ADRENO830_MACOS`, marked "UniXNU-piano": `extern "C" void adreno830_dcvs_set_ceiling(uint32_t khz);`
     (0 clears; lock-free, any thread) and in `A830Dcvs`: `uint32_t externalKhz_ = 0;` (atomic), `uint8_t externalCeiling_ = 0;`,
     `void setExternalCeiling(uint32_t khz)` (store, then `env_.wake(env_.context)`).
   - `A830Dcvs.cpp`: in `serviceTick`, next to the park block: load `externalKhz_`; the wanted level is
     `khz ? max(levelAtMost(khz), 1) : 0`; when it differs from `externalCeiling_`, store it and `updateWakeTargets()`. In `ceiling()`:
     `c = min8(knobCeiling_, thermalCeiling_); if (externalCeiling_) c = min8(c, externalCeiling_);` (the vote path already clamps
     to `ceiling()`, so the next window drops at once). Optionally an `A830ThermalExternal` flag in `adreno830_thermal_state` and an
     "X" on the DCVS row.
   - `board/PianoA830.cpp` `callPlatformFunction`: `"piano-gpu-ceiling"` with `param1 = (void *)(uintptr_t)khz` →
     `adreno830_dcvs_set_ceiling(khz)`, `kIOReturnSuccess` (needs `registerService`, done at `piano-gpu=2`).
   - `UPSTREAM`: the two files' new sha256 and the change's line. PianoThermal needs no change: it already asks for it (falls back
     to the park while the answer is kIOReturnUnsupported) and clears it below passive.
6. The PMIC NTCs: B6, §12 (`piano-thermal-adc=1`; its own open questions in §12.9). The PMICs' temp-alarm stages (their
   temp-alarm@a00 peripherals) are still unread.
7. Does `reboot_kernel(RB_HALT)` power the tablet off natively (PSCI SYSTEM_OFF under Gunyah)? (one deliberate test, owner present.)
8. Is ±10 ms idle accounting enough for the governor, or does it need recount's mach-time idle (a k27 helper)? (the `gov` session's
   residency and the touch feel.) 2026-11-12: the 94-99 % readings of P9 were not this (§8 item 8: a real spinner); an idle core reads
   up to 10 % from the quantisation (host-tested), harmless with the 80 % target.

### 11. Licence note

New code, GPL-2.0-or-later (`package/PianoThermal/LICENSE`). Linux (GPL) and the K90 port (APSL) were read for facts only; no code
was copied. The SCMI layouts are from Arm's public specification. B6 (§12): Linux's ADC5 gen3, VADC-common, SDAM, pinctrl-spmi-gpio
and PMIC-arbiter sources were read as the specification only; the thermistor curve is computed from the part's three published
parameters (§12.3), and Linux's resistance table is neither copied nor stored (`check-ntc-curve.py` reads it from a Linux tree at
run time to compare). §13: Linux's `tsens.c` / `tsens-v2.c` (the interrupt fields, the enable/disable sequences, the violation bits,
the trip clamp, the suspend rule) were read as the specification only; no code was copied.

### 12. B6: the board thermistors (PMIC ADC5 gen3)

Status: code, 2026-11-11. `Ntc.h`, `AdcChannels.h`, `PmicAdc.h`, `BoardTemps.h` (portable), `PianoThermalAdc.cpp` (the kernel
side, the kext's second object) and `package/include/PianoBoardTemps.h` (the API); host-tested (`adc_host: all passed`), the map
checked against the DT (`check-adc-map: 11 channels, 4 thermistor pins, the arbiter EE and the SDAMs match the DT`), linked into the
native KC (kernel 0059: `com.unixnu.driver.PianoThermal: linked, ... 435 pointers`, 17 native kexts, none from outside this repository); inert
without `piano-thermal-adc`; **not run on hardware**.

#### 12.1 Purpose and gate

The battery's, the charger's and the two connector thermistors for charging safety (B4, PianoPower), the two skin thermistors (msm,
quiet) for the thermal policy, later the menu bar's battery temperature. Ubuntu exposed all eleven as monitoring-only thermal zones
(v0.7.0). A conversion is a write (to the ADC's SDAM, the PMIC's shared memory with its PBS sequencer), so it is opt-in:
`piano-thermal-adc=1`, default off; without it nothing of the SPMI arbiter is even mapped.

#### 12.2 Hardware facts

Sources: DT = `out/inputs/piano-boot.dtb`; KD = the Ubuntu kernel's `sm8750-xiaomi-piano.dts` (piano/dev, pinned in `UPSTREAM`);
G3 = Linux `qcom-spmi-adc5-gen3.c` + `qcom-adc5-gen3-common.h`; VC = `qcom-vadc-common.c`; ARB = `spmi-pmic-arb.c`; all GPL, read as
the specification only.

| Item | Value | Source | State |
|---|---|---|---|
| Arbiter | SPMI PMIC arbiter v7, `qcom,ee = 0`; core 0x0c400000 (version, APID count, APID map +0x2000), cnfg 0x0c42d000 (owner table), EE 0's observer channels 0x0c440000 + 0x20·APID, read/write channels 0x0c500000 + 0x1000·APID (writes only for the APID's owner EE) | DT, ARB | verified: PianoPower and PianoInput read this way; k27 0057 and PianoDwc3 write SDAM 0x7100 this way on the tablet |
| ADC | PMK8550 (SID 0) `adc@9000` "qcom,spmi-adc5-gen3", reg <0x9000 0x9100>: two SDAMs; SDAM 0 = PPID 0x090, its channel 0 does the immediate conversions; interrupts on peripherals 0x90/0x91 (not used: polled) | DT, G3 | verified (DT, source); needs-boot |
| SDAM 0 bytes | 0x45 HS (0x01 ready, bit 7 busy), 0x46 STATUS1 (bit 7 fault, bit 0 EOC), 0x4a EOC_STS (bit 0 channel 0), 0x4b EOC_CLR, 0x4e CONV_ERR_CLR, 0x4f SID (bus [6:5], SID [4:0]), 0x50 PERPH_CH (bit 7 a conversion, else a status clear), 0x51 TIMER_SEL (1 immediate), 0x52 DIG_PARAM (calibration [5:4], decimation [3:2]), 0x53 FAST_AVG (bit 7 enable), 0x54 the ADC channel, 0x55 DELAY_CTL ([3:0] settle), 0x5c/0x5d the result, 0xe5 CONV_REQ (the SDAM's PBS trigger) | G3, `qcom-spmi-sdam.c` | verified (source) |
| Encodings | decimation {85, 340, 1360} → 0..2; settle {15, 100, 200, 300, 400, 500, 600, 700, 1000, 2000, 4000, 8000, 16000, 32000, 64000, 128000} µs → 0..15; one sample; calibration 1 = ratiometric | G3 | verified (source) |
| Codes | Gen3 ratiometric: code = 2^14·R/(R + 100 k), 0x8000 = no data; Gen4: code = 0xffff·R/(R + 100 k), 0x8000 valid (mid-scale) | G3, VC (Gen4: Ubuntu's own K:5812ec75bb03) | Gen3 source-verified; Gen4 verified on the tablet 2026-11-12 (adc1: batt 0x699c = 70.2 kΩ = 32.6 °C against the gauges' 33.0 °C) |
| Thermistors | 100 kΩ NTC to ground on a 100 kΩ pull-up inside the PMIC (the `*_100K_PU` channels), ratiometric, 1:1; Linux's curve is "NTCG104EF104" | DT, VC | verified (DT); the part from Linux |
| Pins | PM8550 GPIO 2, 3, 4 and PMIH0108 GPIO 6 high-impedance (the ADC node's pinctrl); PMIH0108 GPIO 12 carries charger1_therm but belongs to another EE, which keeps it high-Z (KD's comment) once its firmware runs: before the DSP's charger firmware starts the channel reads the pin's load, not the board (§12.10) | DT, KD; tablet 2026-11-12 | verified (source); the reading's dependence on the DSP verified on the tablet; the pin's state needs-boot (read at start and before each charger conversion) |
| Zones | battery, charger1, conn, conn2, skin-msm, skin-quiet, xo, wifi, display, backlight, flash: `generic-adc-thermal`, no trips | DT | verified |

The channel map (`AdcChannels.h`, in the board line's order; `check-adc-map.py` compares every column but the role with the DT):

| Name | DT label | DT reg | PMIC (SID) | ADC channel | ADC | Decimation / settle | Zone | Role |
|---|---|---|---|---|---|---|---|---|
| batt | pmih010x_batt_therm | 0x744 | PMIH0108 (7) | 0x44 AMUX1_THM_100K_PU | Gen4 | 340 / 15 µs | battery | charging: battery |
| charger | pmih010x_charger1_therm | 0x74d | PMIH0108 (7) | 0x4d AMUX4_GPIO_100K_PU (GPIO 12) | Gen4 | 340 / 15 µs | charger1 | charging: charger |
| conn | pmih010x_conn_therm | 0x747 | PMIH0108 (7) | 0x47 AMUX4_THM_100K_PU | Gen4 | 340 / 15 µs | conn | charging: connector |
| conn2 | pm8550_conn_therm2 | 0x14b | PM8550 (1) | 0x4b AMUX2_GPIO_100K_PU | Gen3 | 1360 / 200 µs | conn2 | charging: connector 2 |
| msm | pm8550_cpu_therm | 0x144 | PM8550 (1) | 0x44 AMUX1_THM_100K_PU | Gen3 | 1360 / 200 µs | skin-msm | board (skin) |
| quiet | pmih010x_quiet_therm | 0x74a | PMIH0108 (7) | 0x4a AMUX1_GPIO_100K_PU | Gen4 | 340 / 15 µs | skin-quiet | board (skin) |
| xo | pmk8550_xo_therm | 0x044 | PMK8550 (0) | 0x44 AMUX1_THM_100K_PU | Gen3 | 1360 / 200 µs | xo | board |
| wifi | pm8550_wifi_therm | 0x146 | PM8550 (1) | 0x46 AMUX3_THM_100K_PU | Gen3 | 1360 / 200 µs | wifi | board |
| display | pm8550_display_therm | 0x149 | PM8550 (1) | 0x49 AMUX6_THM_100K_PU | Gen3 | 1360 / 200 µs | display | board |
| backlight | pm8550_backlight_therm | 0x14a | PM8550 (1) | 0x4a AMUX1_GPIO_100K_PU | Gen3 | 1360 / 200 µs | backlight | board |
| flash | pm8550_flash_therm | 0x145 | PM8550 (1) | 0x45 AMUX2_THM_100K_PU | Gen3 | 1360 / 200 µs | flash | board |

#### 12.3 Scaling: from a code to degrees, derived (`Ntc.h`)

1. Resistance: R = 100 kΩ · code / (full scale − code), full scale 2^14 (Gen3) or 0xffff (Gen4), rounded to the ohm.
2. Temperature: Steinhart–Hart, 1/T = a + b·ln R + c·(ln R)^3, through three points fixed by the part's published parameters,
   R25 = 100 kΩ, B25/50 = 4250 K, B25/85 = 4311 K (a B value fixes R(T) = R25·exp(B·(1/T − 1/T25))): (25 °C, 100000 Ω),
   (50 °C, 33194.6 Ω), (85 °C, 8871.7 Ω). The solution a = 8.58857e-4, b = 2.05943e-4, c = 8.13564e-8 K⁻¹ is stored × 2^50
   (`adc_host --ntc` prints the derivation; the test solves it again in double precision and compares).
3. Integer only (the kext uses no floating point): ln R in Q32 (R = 2^k·m, ln m = 2·atanh((m − 1)/(m + 1)) by its series, within
   1e-8 of the library's), the polynomial in 128-bit products, one 64-bit division; within 0.001 °C of the formula in double from
   1 kΩ to 10 MΩ (tested); colder at higher resistance, negative above ~355.6 kΩ, 25.000 °C at 100 kΩ.
4. Plausible: −40..125 °C (the part's range; the extrapolation outside it is not trusted), else the channel is disabled.

How good: against the vendor's resistance–temperature data of the part (Linux's `adcmap7_100k`, 168 points, −40..127 °C;
`tooling/k27/check-ntc-curve.py <linux tree> out/native-kexts/PianoThermal/host-tests/adc_host` reads it at run time, nothing of it is
kept here) the curve is within **0.004 °C from 0 to 60 °C**, 0.12 °C below 0 °C and 0.46 °C above 60 °C, when the table's
temperatures are read as °C × 1024. Read as milli-degrees, as Linux returns them, the same data are 1.4 °C off in 0..60 °C and
3.5 °C at the top, and the part would miss its own R25 (100 kΩ sits at "25600"): **Linux, and so Ubuntu's v0.7.0 readings, report
these channels 2.4 % high** (25.6 °C at 25 °C, 51.2 °C at 50 °C). To compare with an Ubuntu reading, divide it by 1.024. The part's
tolerance (±1 % R25, ±1 % B) is worth about ±0.3 °C near room temperature; one Gen3 code is 0.005 °C, one Gen4 code 0.0013 °C.

#### 12.4 The conversion (`PmicAdc.h`), the state machine the host test drives

Start (reads only): the arbiter must be v7; the APID of PPID 0x090 (an entry owned by EE 0 wins); its owner must be EE 0, else OFF
with nothing written. Only then is that one APID's read/write channel page mapped and writing enabled. Then (reads) SDAM 0's
TYPE/SUBTYPE, size register, HS, STATUS1, EOC_STS, its 7 command bytes and CONV_REQ, and the five thermistor pins' TYPE, MODE_CTL and
EN_CTL (high-Z = EN_CTL bit 7 clear).

One conversion of channel c:

| Step | Access | Bound / error |
|---|---|---|
| 1 ready | read HS until 0x01, then CONV_REQ until 0 | 20 ms (Linux 15 ms), else **handshake** |
| 2 stale status | read STATUS1..EOC_STS; a fault bit: status clear via CONV_ERR_CLR, wait ready, read again; an EOC bit: status clear via EOC_CLR, wait ready, read again | still set: **faultStuck** / **eocStuck** |
| 3 command | read 0x4f..0x55; write (one 7-byte write) SID = bus << 5 \| SID, PERPH_CH = 0x80, TIMER_SEL = 1, DIG_PARAM = (found & 0xc3) \| 1 << 4 \| decimation << 2, FAST_AVG = 0x80, the channel, DELAY_CTL = settle; read back | differs: **configMismatch** |
| 4 trigger | write CONV_REQ = 1 | |
| 5 end | read STATUS1..EOC_STS: a fault → status clear via CONV_ERR_CLR, **convFault**; EOC_STS bit 0 → done | 600 ms (Linux 501 ms), else **convTimeout** |
| 6 result | read 0x5c/0x5d (little-endian) | |
| 7 status clear | write EOC_CLR = 1, PERPH_CH = 0, CONV_REQ = 1 (Linux's) | the next step 1 waits for it |
| 8 scale | §12.3; Gen3 0x8000 **invalidData**; 0 or a negative Gen3 code **shorted**; at or above full scale **open**; outside −40..125 °C **implausible** | |

Waits spin at 100 µs for their first millisecond, then sleep 1 ms per poll; every arbiter transaction waits at most 1000 × 1 µs
(Linux's) and ends done, failure/denied/dropped, or **spmiTimeout**. Step 2 and step 3's read-back are not in Linux: a poll without
the interrupt would take a stale EOC for its own, and the read-back proves the SDAM holds the command before the PBS is triggered.

Writes, all of them: bytes 0x4b, 0x4e, 0x4f..0x55 and 0xe5 of SDAM 0x9000, through its own APID's read/write channel. `writable()`
is that allowlist, and `Bus::write` refuses anything else before a store (`refused`); the arbiter's core and owner table are never
written; everything else (the survey, the pins, every other PMIC peripheral) is an observer read. Per conversion about 21 reads and
5 writes (the model: 20.8 and 55 a round). The host model audits every write and fails on one outside the allowlist, on another
APID, on core/cnfg, or on a trigger written while one is pending.

#### 12.5 Errors

| Error | Scope | After it |
|---|---|---|
| notArbiterV7, noApid, notOwned, spmiFailed / spmiDenied / spmiTimeout, handshake, eocStuck, faultStuck, configMismatch, refused | the shared machinery | the ADC **stops** for the boot: every channel off, `BoardAdcState` `stopped: <why>`, the API STOPPED |
| convTimeout, convFault, invalidData, open, shorted, implausible | one channel | that channel is **disabled** for the boot (`BoardAdc` `off: <why>`), the others go on |

A PBS that drops a conversion costs that channel (600 ms, once); a PBS that wedges costs the channel, then the next channel's
handshake stops everything (at most ~620 ms). Nothing is retried: a disabled channel is unknown, and the charging rules treat it so.

#### 12.6 The kernel side (`PianoThermalAdc.cpp`)

A thread of its own (`piano-thermal-adc`), so a slow conversion never delays the TSENS polling (10 ms near a trip). It starts after
`piano-thermal-delay`, surveys, converts at once, then every `piano-thermal-adc-s` (default `piano-thermal-log-s`, 30 s; 5..3600).
Each round: the board line, the API snapshot, the properties; the first round also the raw codes (every round with
`piano-thermal-adc=2`) and a statistics line (again every 10th round and with any change). Boot arguments: §6; properties: §5.
The hook in `PianoThermal.cpp` is four small hunks: the include, `piano-thermal-adc` implying `piano-thermal=1`, `start()` calling
`adc::hookStart`, and the `"piano-thermal-board-temps"` platform function. Cost: 11 conversions every 30 s, mostly asleep in 1 ms
polls (the first round's statistics line gives the real duration).

#### 12.7 Charging safety: the API for PianoPower

`package/include/PianoBoardTemps.h` (C and C++):

```c
struct piano_board_temps { uint32_t version, state, valid, disabled; int32_t milli_c[4]; uint32_t age_ms[4]; uint32_t period_ms, rounds; };
int piano_thermal_board_temps(struct piano_board_temps *t);   /* t->version = PIANO_BOARD_TEMPS_VERSION; the valid count, -1 bad argument */
/* or, without a link dependency, on IOService::serviceMatching("PianoThermal"): */
svc->callPlatformFunction("piano-thermal-board-temps", false, &t, nullptr, nullptr, nullptr);   /* kIOReturnSuccess / BadArgument */
```

Indices: 0 battery (batt), 1 charger, 2 connector (conn), 3 connector 2 (conn2). `state`: OFF (no `piano-thermal-adc`), STARTING,
RUNNING, STOPPED. A temperature counts only with its bit in `valid` (a working channel, at most three periods old); `disabled`
names the channels lost to an error. Lock-free (a sequence count around a copy of the last round), any thread, never blocks, no
SPMI access. Linking needs PianoThermal named as a library in PianoPower's descriptor and listed before it (today it is listed
after); the platform function needs neither.

How B4 takes it (`docs/drivers/charging-policy.md`, `package/PianoPower/ChargePolicy.h`; a proposal for its owner, the numbers
below not stock-verified):
- these readings may only make charging more conservative than the policy without them and the DSP's own JEITA window, never
  less; missing = unknown, never cool (the policy's "none" branch: 500 mA);
- battery: the batt NTC joins the derating's t, "the warmest of the firmware's 0x202a and the two packs", as a third source, and
  the coolest-pack checks as a third reading (in `PianoChargeInput`: `t_ntc_dc` and a `PIANO_CHG_IN_NTC` valid bit, filled by
  PianoPower from `piano_thermal_board_temps()` each cycle); the NTC and the packs more than 10 °C apart is logged, and the warmer
  counts;
- connectors: the policy keeps the input limit off the battery temperature on purpose (a warm battery is not left to carry the
  system); a hot connector is the input current's own heating (contact resistance, a damaged cable, lint), so here the input limit
  is what to lower: conn or conn2 at or above 60 °C → ICL 100 mA (as at detach) until both are under 50 °C, logged;
- charger at or above 85 °C → ICL 500 mA until it is under 75 °C.

#### 12.8 Hardware test (one RAM boot; unattended is fine, nothing is driven)

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=300 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-thermal=1 piano-thermal-adc=1 piano-power=1" tooling/k27/build-native-image.sh
tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img
```

Expected (numbers are examples; the codes match the temperatures shown):
```
PianoThermal: adc: piano-thermal-adc=1: the PMIC ADC5 gen3 (PMK8550 SDAM 0x9000, PBS) for the 11 board thermistors, a round every 30 s; writes: ...
PianoThermal: adc: spmi arbiter version 0x7..., N APIDs; SDAM 0x9000 (PPID 0x90): APID n (1 map entries), owner EE 0 (ours)
PianoThermal: adc: SDAM 0x9000: type 0x.. subtype 0x.., size register 0x..; HS 0x1, STATUS1 0x0, EOC_STS 0x0, CONV_REQ 0x0; command bytes ... (idle)
PianoThermal: adc: thermistor pins (DT): pm8550 gpio2 high-Z (mode 0, en 0); pm8550 gpio3 high-Z (mode 0, en 0); pm8550 gpio4 high-Z (mode 0, en 0); pmih0108 gpio6 high-Z (mode 0, en 0);
PianoThermal: adc: thermistor pin (the firmware's): pmih0108 gpio12 high-Z (type 0x10, mode 0x.., pull 0x.., en 0); a reading on it counts only while it reads high-Z
PianoThermal: adc: channels (DT reg, ADC): batt 0x744 g4, charger 0x74d g4, conn 0x747 g4, conn2 0x14b g3, msm 0x144 g3, ...
PianoThermal: adc: running: a round every 30 s
PianoThermal: [0s] adc: charger: pmih0108 gpio12 (the firmware's) high-Z (type 0x10, mode 0x.., pull 0x.., en 0): its thermistor counts
PianoThermal: [0s] board: batt 31.2 C, charger 33.0 C, conn 30.1 C, conn2 30.4 C, msm 35.2 C, quiet 31.0 C, xo 36.0 C, wifi 34.1 C, display 33.3 C, backlight 33.8 C, flash 32.9 C
PianoThermal: [0s] adc raw (code, kOhm): batt 0x6db6 74.9 charger 0x689f 69.1 conn 0x70e1 78.8 conn2 0x1c01 77.7 msm 0x18a5 62.6 ...
PianoThermal: [0s] adc: round 1: 11 conversions, 0 failed, N us each on average, N us at most; 11 of 11 channels on; 0 stale status clears; N SPMI reads, 55 writes
PianoThermal: [30s] board: ...
PianoPower: [30s] battery: ... 30.9 C ...
```

Pass: owner EE 0 and an idle SDAM; eleven readings between 15 and 50 °C at idle that move slowly; at 20..35 °C raw codes of about
0x6300..0x9000 (Gen4) and 0x1800..0x2400 (Gen3), the Gen4 readings agreeing with their Gen3 neighbours (that settles the Gen4 full
scale); batt within 3 °C of PianoPower's gauge temperature; msm and quiet rising under load; conversions of milliseconds in the
statistics line; no DISABLED or STOPPED line. Then a session with `piano-thermal-adc-s=5` to watch the battery while charging.

Failure meanings: `OFF: SDAM 0x9000's APID belongs to another EE` (not this processor's to write: nothing written, B6 needs another
route); `(BUSY or not an ADC SDAM ...)` and then `STOPPED ... handshake` (another master uses SDAM 0, or the PBS is wedged since the
boot stages); `STOPPED ... command bytes read back differ` (not memory-like: a wrong APID or a protected SDAM); `DISABLED: no end of
conversion` on every channel (the PBS does not post EOC_STS without its interrupt enabled: poll STATUS1's EOC, or take the SDAM
interrupt); Gen4 channels far from their Gen3 neighbours while those are sane (the Gen4 full scale is not 0xffff); one channel
`open` / `shorted` (its thermistor or pin: see its pin's `ENABLED`); all readings about 2.4 % below Ubuntu's (expected, §12.3).

#### 12.9 Risks and open questions

1. Gen4's full scale (0xffff) and 0x8000-is-valid come only from Ubuntu's own Gen4 patch. The full scale is settled (2026-11-12:
   the batt code gives the gauges' temperature); 0x8000 as valid has not been seen yet.
2. Polling instead of the interrupt: the PBS is expected to set EOC_STS whatever the interrupt enables (Linux's handler reads the
   same bit); unproven. Fallbacks: poll STATUS1 bit 0 as well (one line in `convert`), or the SDAM interrupt once the PDC/GIC
   helper lands. The SDAM may raise its interrupt at every EOC: nothing enables that APID's interrupt in the arbiter natively, and
   XNU enables no SPI it has no handler for, so nothing fires.
3. Another master on SDAM 0 (a boot stage, a DSP firmware): the handshake and the stale-status checks catch it, and the result is
   a stop, never a fight. Ubuntu used SDAM 0 from EE 0 the same way.
4. Observer channels are per APID and not locked across kexts: PianoPower's start reads TYPE/SUBTYPE of every SID 7 peripheral,
   PMIH0108 GPIO 6 and 12 included, which this survey reads once; a simultaneous read could garble one survey value (no write is
   involved). No other kext reads the SDAM's APID.
5. Suspend: a round may be in flight when s2idle begins (the PMIC stays on: harmless); the suspend contract should pause the ADC
   thread (a flag checked before each conversion) once docs/power.md's hooks land.
6. The pins are only read: a pin found driven makes its channel suspect and is reported, not fixed (GPIO writes are outside B6's
   write rule; GPIO 12 is another EE's anyway).
7. The PMICs' temp-alarm stages and the ADC's own threshold monitoring (ADC_TM, SDAM 1) stay unused; the latter would let the PBS
   watch a threshold without polling (a later step, after one good run).

#### 12.10 The charger thermistor and the DSP's pin (2026-11-12, queue5 P12)

**Seen** (USB console, read only): with `piano-power=1` (the DSP's charger firmware never started; adc1) the charger channel read
0x2f3e-0x2ded, 22.6-21.8 kΩ, **59.5-60.8 °C** at an idle board for the whole run, while batt read 32.6-34.6 °C against the gauges'
33.0-36.7 °C. With `piano-power=2` (powerP2) the same channel read 60.4 °C in the [7s] and [37s] rounds, the DSP booted right after
the [37s] round, and the [67s] round read **32.3 °C** (batt 33.5 °C), 32-33 °C from then on. PianoPower's `board temperatures
running, valid 0xf: ... charger 32` line came after the [67s] round: both drivers read the same snapshot and agreed at every
moment; what looked like a disagreement was the time of the reading. The decode, pull-up and scaling are right (the batt channel,
same ADC and pull-up, gives the gauges' temperature); the channel map matches the DT (`check-adc-map.py`).

**Inferred:** PMIH0108 GPIO 12 (another EE's, left out of the DT's pinctrl) is set high-impedance by the DSP's charger firmware when
it starts; before that the pin loads the thermistor node, e.g. in its reset state as an enabled digital input with a 10 µA
pull-down, which with the thermistor at the battery's 70 kΩ and a 1.8 V reference reads within 1 % of the code seen. The pin's
state was never on the console: the start line listed five pins and the console cuts a line at 255 characters, right before
GPIO 12's state.

**Fix:**
- PianoThermal (`AdcChannels.h` `kPinGates`, `PmicAdc.h` `Board::round`): GPIO 12 is read (TYPE, MODE_CTL, DIG_PULL_CTL, EN_CTL; reads
  only) before each charger conversion, and the reading counts only while the pin reads high-Z; otherwise the channel stays
  enabled, not valid (the API's valid bit 1 clear, `BoardAdc` `held: ...`, the board line `charger - (gpio12)`, the raw line the
  code with `(pin)`), tried again next round. Each change of the pin's state is a line. The firmware's pin has its own start line.
  Host-tested (`adc_host`: the pin enabled with the tablet's code 0x2f3e held out, then high-Z counted, then unreadable held out).
- PianoPower (`ChargeLink.h` `chargerReadingCounts`): the charger thermistor joins the rules only from a reading taken after
  charger_pd came up (each up again moves the mark): independent of the pin inference. A dropped reading is logged once per up
  (`policy: the charger thermistor's reading (N C) was taken N ms before charger_pd came up: not used ...`). Host-tested
  (`power_host`: an 86 °C reading older than the up does not cut the input, the next one does).

Lines:
```
PianoThermal: adc: thermistor pin (the firmware's): pmih0108 gpio12 ENABLED (type 0x10, mode 0x.., pull 0x.., en 0x80); a reading on it counts only while it reads high-Z
PianoThermal: [7s] adc: charger: pmih0108 gpio12 (the firmware's) ENABLED (...): its thermistor reads the pin's load, not the board: not valid (the DSP's charger firmware takes the pin)
PianoThermal: [7s] board: batt 33.7 C, charger - (gpio12), conn 27.4 C, ...
PianoThermal: [67s] adc: charger: pmih0108 gpio12 (the firmware's) high-Z (...): its thermistor counts
```
A pin that reads high-Z while the channel still reads ~60 °C before the DSP is up disproves the inference (then PianoPower's mark
is what keeps the rule off it; report the pin line and the raw codes).

### 13. The uplow interrupt: on unless `piano-thermal-irq=0`

Status: code, 2026-11-11; default on since 2026-12-01 (K11 audit rank 8). `TsensIrq.h` (portable: the facts, the threshold encoders,
the handler's decision, the state machine), `PianoThermalIrq.cpp` (the kernel side, the kext's third object) and a hook of a few
lines in `PianoThermal.cpp`; host-tested (`uplow_host: all passed`, every scene under three models of the controller's status latch),
the interrupt table checked against the DT at every build (`check-tsens-irq: 4 controllers: uplow/critical SPIs, level high, GIC
parent match the DT`), linked into the native KC (kernel 0059: `com.unixnu.driver.PianoThermal: linked, ... 490 pointers`; `native
kext rule: 21 native kexts linked, none from outside this repository`); **not yet run on the tablet**: native SPI delivery under
Gunyah is unproven, and the batched test (§13.8) is built to settle it at the first boot — until then every failure, missed or
stormy interrupt falls back to today's polling for the rest of the boot, and `piano-thermal-irq=0` restores it from the start.

#### 13.1 Purpose

Battery. The thread polls every TSENS sensor every 1 s at rest, every 250 ms once the hottest reaches 70 C, and every 10 ms near a
trip or while a cluster runs above 2.5 GHz (§5); the last alone is 100 wake-ups/s for as long as the boot stages leave the prime
cores fast (`piano-cpufreq=1` reports, sets nothing). Those tiers exist because a 1 s poll can step over a whole heating ramp
(~200 C/s). The upper-threshold interrupt says at once when any sensor crosses 85 C, so while every sensor is under it the warm tier
and the fast-clock rule are not needed and the base poll can be 5 s; the lower-threshold interrupt says when the hot phase is over.

#### 13.2 Facts

Sources: DT = `out/inputs/piano-boot.dtb`; TSV2 = Linux `drivers/thermal/qcom/tsens.c` + `tsens-v2.c` (Ubuntu's tree, GPL, the
specification only); PI = `docs/power-irq.md` §2.1.

| Item | Value | Source | State |
|---|---|---|---|
| Lines | "uplow" tsens0..3 = SPI 771 / 772 / 773 / 774 (`<0 0x303..0x306 4>`), "critical" SPI 484-487 (`<0 0x1e4..0x1e7 4>`), level high; the nodes inherit the root's `interrupt-parent`, the GICv3 | DT | verified (`check-tsens-irq.py`) |
| PDC | SPI 771-774 are the outputs of PDC pins 26-29 (`qcom,pdc-ranges` first range <0 745 51>); with the GIC as the nodes' parent the PDC is never programmed for them (Linux's PDC domain only sees interrupts parented to it), so the firmware's PDC setting passes them | DT | inferred; nothing here touches the PDC |
| Interrupt registers | TM_INT_EN 0x04 [2:0]: v2's separate critical, upper and lower enables (which bit is which is not stated; Linux writes 7); TM_UPPER_LOWER_INT_STATUS 0x08, _CLEAR 0x0c, _MASK 0x10: sensor n's lower interrupt at bit n, its upper at bit 16 + n | TSV2 | spec |
| Thresholds | TM_Sn_UPPER_LOWER_THRESHOLD 0x20 + 4n: lower [11:0], upper [23:12], signed deci-C; v2 clamps trips to -40..120 C | TSV2 | spec; the readout's decode is verified on SM8750 (§2) |
| Semantics | a threshold is violated while TM_Sn_STATUS bit 17 (LOWER) / 18 (UPPER) is set (Linux reads those, not 0x08); enable = mask bit 0; disable = mask bit 1, then the clear bit 1 and 0; set_trips writes the window, then unmasks; before system suspend every lower interrupt masked, the upper ones armed (08e750858038) | TSV2 | spec |
| Delivery | ArmCpu's `armcpu_spi_attach` (INTID = SPI + 32: 803-806), level, routed to the boot CPU, priority 0xa0, one handler per INTID, no detach and no mask (a storm is stopped with GICD_ICENABLER) | PI | the attach verified (kernel symbols); delivery **needs-boot** |

#### 13.3 Design

- **The window.** Every sensor that has a reading at the first poll gets lower 70 C / upper 85 C (one TM_Sn_UPPER_LOWER_THRESHOLD
  write each, bits [31:24] as found). An armed sensor is *low* (upper unmasked, lower masked) or *high* (the reverse): an upper
  interrupt makes it high, a lower one low again; after the arming only the masks change. A sensor without a reading at the start
  stays masked and is polled as today.
- **The proof**, per controller, before anything relies on the line: every up/low interrupt masked and cleared, the SPI attached,
  TM_INT_EN set to 7 when found otherwise, then the controller's hottest sensor gets an upper threshold 5 C under its reading and
  must interrupt within 250 ms, then a lower threshold 5 C above it, the same; then its window. Any failure: off for the boot. The
  proof costs two interrupts per controller at the start and shows, in the log, that the hardware compares, masks and clears as
  read, and that the hypervisor delivers each line.
- **The handler** (primary interrupt context, the boot CPU, under a spin lock the thread takes with interrupts off): every
  interrupt that is up and unmasked (its TM_Sn_STATUS bit, or latched in 0x08) is masked and its clear pulsed, which drops the
  level line; a latched status of an interrupt already masked is cleared; the bits are recorded and the thread woken. Nothing of
  ours up: a stray for PianoIrq.h's storm guard (more than 2000 in 100 ms disable the line at the GIC).
- **The thread**, each poll: takes the records; an upper interrupt on a low sensor makes it high and holds the fast tier (10 ms)
  for 1 s, after which today's tiers apply until it is low again; a lower interrupt on a high sensor makes it low. An interrupt
  against the reading (upper with the sensor under 70 C, lower with it over 85 C) is spurious and re-armed. Masks are written
  against the register (the handler changes it on its own); a bit about to be unmasked has its clear pulsed first (a stale latch);
  a bit recorded but not yet processed stays masked.
- **Rest** = every armed sensor low, no unarmed sensor at 70 C or more, no fast hold, no test, nothing suspect. Safety: under 85 C
  nothing in the policy acts (warm is 85, passive 105/118, critical 115 C); 85 C is 20 C under the lowest passive trip, and at
  200 C/s the fast hold reaches the near-trip tier (95 C) within ~50 ms of the interrupt.
- **Misses**: an armed sensor 2 C past its threshold with no interrupt is suspect: the fast tier at once (when it is a rise), 50 ms
  of grace, then a miss, and the poll changes its state itself. Three misses in a row (an interrupt in between resets the run).
- **The fallback** triggers on three misses in a row, more than 40 late or spurious threshold interrupts in 10 s ("stormy"), a
  line's stray guard, or a failed proof or attach. It logs once, masks every up/low interrupt, restores the thresholds and
  TM_INT_EN, and disables the lines at the GIC. Polling resumes for the rest of the boot and `UplowIrq` says `off: <why>`.
- **Never written**: the critical thresholds (0x60 + 4n), the critical interrupt registers (0x14-0x1c), SROT, the PDC. The hardware's
  own protection stays as the boot stages left it.

#### 13.4 The tiers

| Uplow state | Poll tier | Base |
|---|---|---|
| off (`piano-thermal-irq=0`), starting, fallen back | today's (§5) | today's (1 s, or the governor's 100 ms tick) |
| at rest | fast only for a thermally limited cluster; the warm tier and the fast-clock rule stand down | 5 s (`-poll-ms`; 0: the report period), never the governor's tick |
| an upper interrupt (or a suspect rise) | fast (10 ms) for `-hold-ms` (1 s) | today's |
| a sensor high, a test running, a sensor suspect, an unarmed sensor at 70 C or more | today's | today's |

The thread's wait at rest is the uplow path's (`PianoThermal::pollWait` hands over to it): an interrupt ends it at once, and so does
the system-sleep park request (it also kicks that wait). The 30 s report and the policy run as before, on the iterations there are.

#### 13.5 Boot arguments

`piano-thermal-irq=0` turns the path off for the boot (without the argument it is on: needs PianoThermal running: `piano-thermal`
≥ 1, or `piano-cpufreq` / `piano-thermal-adc`, which imply it), `-up` / `-down` (85 / 70 C), `-poll-ms` (5000), `-hold-ms` (1000),
`-test` / `-test-s` (0 / 120): §6.

#### 13.6 System sleep and the suspend hooks

With the path live (the default; `piano-thermal-irq=0` off) the power-tree sleep (§5) masks as with `piano-thermal-sleep-mask=1` (the contract's rule: masked when
interrupts are used). While the path is live, `piano_thermal_suspend_prepare()` is the path's own: every lower interrupt masked and
its clear pulsed, the upper ones left as the states have them (armed for every low sensor: overheating still interrupts), no lower
interrupt unmasked until finish; a high sensor that cools meanwhile goes low by the poll, without a miss; `finish` writes the path's
masks again. Not live (off, starting, fallen back): the hooks' own path as before (lower and upper masked, the masks found put
back). A suspend that began while the path was starting keeps every lower interrupt masked through an arming that happens meanwhile,
and its finish writes the path's masks instead of the older ones found. Lines: `system sleep: in the power tree (0): the thread
parks while suspended, the threshold interrupts masked (piano-thermal-irq=1: the lower ones while it is live)`, then per sleep
`suspend prepare: lower threshold interrupts masked on 4 controllers, the upper ones kept armed (the uplow interrupt is serviced):
tsens0 0x7fff->0x7fff ...` and `suspend finish: the uplow interrupt masks are back (lower armed for the sensors above 85.0 C)`.

#### 13.7 Build and host tests

`tooling/k27/build-native-piano-thermal.sh` runs `package/common/tests/run.sh` (PianoIrq.h), then `tests/uplow_host.cpp` against a
model of the four controllers (thresholds compared with each sensor's temperature, the status bits, mask, clear, TM_INT_EN, a status
latch that is absent, of the unmasked interrupts, or of every violated threshold) and of a level line that calls the handler while
it is up, attached, enabled at the GIC and delivered, and never while the thread holds the lock:

- the encoders (window word, clamp, the bits), the handler (masks exactly what is up and unmasked, pulses its clear; a stray; a
  latched masked status cleared);
- the start: the quiet masks, TM_INT_EN 0 → 7 (found 7: untouched), the proof on each controller, the windows (bits above kept,
  an unusable sensor untouched), a hot sensor armed high, the masks; a second start refused;
- the tiers on interrupts: rest (warm → base, the fast-clock rule gone, a limited cluster still fast, base 5000), nothing inside
  the hysteresis, the upper interrupt (high, the fast hold, base back to 1000), today's tiers after the hold, the lower interrupt
  (rest again); an unarmed sensor at 72 C keeps the warm tier; the governor's tick never relaxed;
- misses: 1 C past is not suspect, 3 C past is (fast at once), the miss after the grace, a delivered interrupt resetting the run,
  three in a row → `OFF (3 missed interrupts in a row)` once, all masked, the windows and TM_INT_EN back, lines disabled, today's
  tiers, nothing more logged; the hooks then -1;
- proofs that fail (a line never delivered; an attach refused; nothing mapped: no write at all);
- interrupt bursts: 132 accepted crossings in 7.2 s keep the path live through cooldown. A stuck line trips the stray guard
  (including at attach), and stuck status or repeated late records trip the machine's storm guard;
- suspend: lower masked with upper armed, a cool-down while suspended (no interrupt, no miss), an overheat while suspended (the
  upper interrupt, lower kept masked), finish, a fallback while suspended, the caller's own suspend around a start;
- the synthetic test: PASS, a missed one, no crossing in time, the summary, the windows back, rest afterwards;
- a record that lands between the step's take and its mask write stays masked and is processed next step; and in every scene
  the model refuses any write outside TM_INT_EN, the up/low clear and mask, and the thresholds 0x20 + 4n.

With the DT, `tooling/k27/check-tsens-irq.py` compares the SPI table (`uplow_host --map`) with every TSENS node (names, cells,
trigger, inherited parent) and prints which PDC pin feeds each line. The kext's objects link with 0 unresolved imports
(`armcpu_spi_attach`, `armcpu_spi_count`, the spin lock and wait primitives from the kernel).

#### 13.8 The batched tablet test (synthetic, nothing heated)

Heating the SoC to 85 C is not needed and not wanted. The proof at the start already makes each line fire twice by moving a
threshold across the reading; the synthetic test then waits for the *temperature itself* to cross a threshold set just above it:
`piano-thermal-irq-test=N` puts, per controller, the hottest low sensor's upper threshold N tenths of a degree above its reading
for `-test-s` seconds and then restores 85 C. The test starts at PianoThermal's first poll, early in the boot, and the rest of the
boot (WindowServer, the GPU from `piano-gpu-delay`) is expected to warm the hottest sensors by a degree or more, so N = 10 (1.0 C)
should cross without any load (if not, a few seconds of use at the login window will); nothing ever gets hot.

Images (RAM boot only; the GPU profile's seed and trust cache as in §8.3; images are never committed):

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=420 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2" tooling/k27/build-native-image.sh
for m in "uplow-test:piano-thermal=2 piano-thermal-irq=1 piano-thermal-irq-test=10 piano-thermal-irq-test-s=240" \
         "uplow-report:piano-thermal=2 piano-cpufreq=1 piano-thermal-irq=1" \
         "uplow-report-A:piano-thermal=2 piano-cpufreq=1"; do
  PIANO_RESET_AFTER=420 PIANO_EXTRA_ARGS="piano-gpu=2 piano-gpu-delay=20 panic_on_crash_disabled=1 piano-usb=2 piano-power=1 ${m#*:}" \
    python3 tooling/bootimg/build-ram-images.py --fd out/fd/piano-uefi-A-bundled.fd --fd-name A-bundled --kc out/k27/kc-k27-native.bin \
    --trust out/turnip-a830/stage/kernel.macho.trustcache --seed out/turnip-a830/stage/scratch-data.img --adt out/adt/piano-k27.adt \
    --utc "$(date +%s)" --out "out/ram-${m%%:*}"
done
tooling/native/native-loop.sh out/ram-uplow-test/boot-piano-macos-ram-A-bundled.img out/ram-dump/boot-piano-macos-ram-A-bundled.img
```

Then `ram-uplow-report` and its A side `ram-uplow-report-A` (today's polling) the same way, on battery, screen on at the login
window, no input. From `logs/native-runs/*-loop/xnu-console.txt`: `grep -E 'PianoThermal: .*(uplow|idle:|polling)|battery:'`.

Built 2026-11-12 from this change on main fc86525 (KC sha256 `1fe9043ee41df7fc`, kernel `kernel-k27-0059-native` `d475f824a4f234af`;
the GPU profile's seed and trust cache; `PIANO_VMM_PRESENT=0`; all with `panic_on_crash_disabled=1 piano-usb=2 piano-power=1
piano-gpu=2 piano-gpu-delay=20`, reset after 420 s); the macOS RAM image of each is `boot-piano-macos-ram-A-bundled.img`:

| Dir (`out/`) | Arguments added | sha256 (16) |
|---|---|---|
| `ram-uplow-test` | `piano-thermal=2 piano-thermal-irq=1 piano-thermal-irq-test=10 piano-thermal-irq-test-s=240` | `8b91737ed685e152` |
| `ram-uplow-report` | `piano-thermal=2 piano-cpufreq=1 piano-thermal-irq=1` | `2bdbe89fd90f9db1` |
| `ram-uplow-report-A` | `piano-thermal=2 piano-cpufreq=1` (today's polling) | `c706829ed03d29d6` |
| `ram-dump` | the dump image (reset after 1 s, `data-persist=0`) for all three | `717043802bb7d69a` |

Expected in `ram-uplow-test` (numbers are examples):

```
PianoThermal: system sleep: in the power tree (0): the thread parks while suspended, the threshold interrupts masked (piano-thermal-irq=1: the lower ones while it is live)
PianoThermal: uplow: the TSENS upper/lower threshold interrupts (piano-thermal-irq; SPI 771-774, level), upper 85 C / lower 70 C on every sensor; at rest the base poll is 5000 ms (piano-thermal-irq-poll-ms), the warm tier and the fast-clock rule stand down; an upper interrupt polls every 10 ms for 1000 ms; a proof on each controller first, then the synthetic test (piano-thermal-irq-test)
PianoThermal: uplow: tsens0 cpu0: SPI 771 (INTID 803, level) attached (0): readback 0xa003 (group 1 1, enabled 1, edge 0, priority 0xa0), router 0x...
PianoThermal: uplow: tsens0 cpu0: proof on s7 cpu-0-3-0 at 41.2 C: upper 36.2 C -> interrupt in 0 ms, lower 46.2 C -> interrupt in 0 ms (found: mask 0x..., int-en 0x...)
   ... the same for tsens1 (SPI 772), tsens2 (SPI 773), tsens3 (SPI 774)
PianoThermal: uplow: live: 47 sensors armed on 4 controllers (upper 85.0 C, lower 70.0 C; 0 above the upper threshold); masks tsens0 0x7fff tsens1 0x7f tsens2 0xffff tsens3 0x1ff; at rest the base poll is 5000 ms, an upper interrupt polls fast for 1000 ms
PianoThermal: uplow: test: tsens0 s7 cpu-0-3-0 at 41.2 C: upper threshold 42.2 C (piano-thermal-irq-test=10) for up to 240 s; warm the SoC a little (a short CPU load) to cross it
   ... one per controller
PianoThermal: [23s] uplow: test: tsens0 s7 cpu-0-3-0: upper interrupt at 42.3 C after 17.6 s (threshold 42.2 C, from 41.2 C; SPI 771 count 3): PASS; threshold back to 85.0 C
   ... one per controller (PASS, or "no crossing in 240 s (highest ...)")
PianoThermal: [61s] uplow: test: done: 4 passed, 0 missed, 0 without a crossing
PianoThermal: [61s] uplow: at rest again (every sensor under 85.0 C, or back under 70.0 C after a crossing): the base poll is 5000 ms
PianoThermal: idle: 13 wakeups in 60 s, irq 0 (timer 13, kick 0; uplow live at rest, at rest 59 s; SPI 771-774 counts 3 3 3 3; 4 interrupts, 0 misses)
```

Pass: four `attached (0)` lines with readback group 1, enabled 1, edge 0, priority 0xa0; four proof lines with interrupts in a
few ms; `live: 47 sensors armed on 4 controllers`; at least one test PASS (a "no crossing" is the temperature's, not the path's:
repeat with `piano-thermal-irq-test=5`); after the test `idle:` lines of about 12-13 wake-ups a minute with `at rest` near 60 s
and 0 misses; no `uplow: OFF`; the 30 s reports as before.

In `ram-uplow-report` (the boot stages' clocks kept, `piano-cpufreq=1`): if `cpufreq d1 ...: now 4320 MHz` (above 2.5 GHz), the A
side `ram-uplow-report-A` logs `polling every 10 ms: a cluster runs above the fast-poll clock` and `[30s] polling: ... fast 30000
ms`, the uplow side none of that (`idle:` ~12 a minute at rest); the battery current of the two (PianoPower's 30 s lines) is the
measure of what the interrupt saves.

Failure meanings:

- `uplow: OFF (proof: tsensN sS ...: upper threshold ... and no interrupt in 250 ms (status 0x..., int status 0x..., mask 0x...,
  SPI 77x count 0)) at the start`: the line was not delivered. Status bit 18 (0x40000) set means the hardware saw the crossing (the
  write took, the comparison works) and the interrupt did not arrive: Gunyah does not forward SPI 771-774, the PDC pin is not
  passing it, or TM_INT_EN 7 does not enable it; bit 18 clear means the threshold write did not take (compare the `found` values).
  The int status shows whether 0x08 latches (bit 16 + S). Polled from then on: nothing else changes.
- `NOT attached (0x...)`: no ArmCpu slot or the INTID taken (another kext); polled.
- `uplow: OFF (storm: SPI 77x stayed up ...)`: masking does not drop the line (its level comes from elsewhere); the GIC line is off
  and the sensors are polled.
- `uplow: OFF (stormy: ...)` identifies a burst of late or spurious threshold events. `spurious (re-armed)` means the status
  conflicts with the reading. Late events conflict with the armed state and can include opposite crossings for one sensor in
  the same poll batch.
- `MISSED` lines, then `OFF (3 missed interrupts in a row)`: the line stopped arriving after the proof.
- A hang or reset right after an `attached` line: a storm the guard did not stop; drop `piano-thermal-irq`.
- A data abort at the first proof write: the TM range is read-only to this EL1 (Linux writes these registers under the same
  hypervisor, so not expected); drop `piano-thermal-irq`.

#### 13.9 Risks and open questions

1. Delivery under Gunyah (SPI 771-774 are PDC outputs; the HLOS DT names them; Linux takes them): unproven natively. The proof
   decides at each boot; without delivery the cost is one 250 ms wait at the start (the proof stops at the first failure), then
   today's polling.
2. TM_INT_EN's bit order is not in the specification read; the path writes Linux's value (7) only when the boot stages left it
   otherwise, which also sets the critical interrupt's enable: its SPI (484-487) has no handler and stays disabled at the GIC, and
   the critical *thresholds* and mask are not touched. Restored as found on a fallback.
3. TM_UPPER_LOWER_INT_STATUS's latch semantics are not documented; the handler masks on the TM_Sn_STATUS violation bits as Linux
   does, and the host test runs every scene with no latch, a latch of unmasked interrupts and a raw latch.
4. The relaxed base trusts the upper interrupt for every rise under 85 C: a sensor without a reading at the start is not armed and
   keeps today's polling from 70 C; a sensor whose reading stops (VALID lost) keeps its armed interrupt.
5. The handler runs on the boot CPU with a spin lock the thread holds for a few register accesses with interrupts off; a storm on
   CPU 0 is bounded by the guard (2000 entries).
6. Suspend: the upper interrupts stay armed across a sleep while the path is live (Linux's rule); whether one wakes the SoC from a
   deep state depends on the PDC (not programmed here) and the sleep driver.
7. Not done: per-crossing windows (Linux's set_trips moves the window to the next trip; here the window is fixed and only the masks
   change), the critical interrupt, and an interrupt-driven near-trip tier (the 10 ms polls above 95 C stay).

### 14. The stock-level CPU policy: `machdep.piano_cpufreq_perf` (2026-11-22)

The owner's priority of 2026-11-21 (performance first: CPU clocks and DVFS behaviour at the stock Android levels, under the same
thermal limits) and of 2026-11-22 (macOS Low Power Mode is the one performance switch). `Perf.h` (portable, host-tested in
`thermal_host` testPerf), selected at run time by the root sysctl `machdep.piano_cpufreq_perf` (boot default `piano-cpufreq-perf`,
0), only with `piano-cpufreq=3`:

| policy | power caps | hard cap | skin step table | burst | load decisions |
|---|---|---|---|---|---|
| 0 (before) | by the measured power source | `piano-cpufreq-legacy-cap0/1` (2400 / 2438: the v13.1x line's cap0/1) | none | none | 100 ms, 3 ticks down |
| 1 (stock-level) | by PianoPolicy's profile whatever the source (Balanced / Power Saver) | `piano-cpufreq-cap0/1` when given | on (`piano-cpufreq-skin`) | to 2745 / 4089 MHz (`-burst0/1`) | `machdep.piano_cpufreq_perf_tick_ms` (20), downs held `piano-cpufreq-perf-down-ms` (100) |
| 2 (beyond stock) | as 1 | as 1 | off (the sustained 3532.8 / 4089.6 ceilings) | to 3532 / 4320 MHz (`-burst-max0/1`), over sustained only while open | as 1 |

- **Virtual skin**: the stock thermal daemon's sensor from the board thermistors of §12 (batt 500, quiet 131, charger -9, wifi 89,
  msm 232 per mille of 1000, + 1.6 C). When the DSP drives the charger pin, the other four inputs are scaled up to the full
  weight. Readings are the ADC's last round (`piano-thermal-adc-s`, 30 s).
- **Skin step table** (the stock normal scene): cpu0-5 2745.6 MHz from 15 C, 2400 at 37 C, 1996.8 at 39, 1555.2 at 41-44,
  1363.2 at 45, 960 at 46, 748.8 at 48; cpu6-7 3072 from 15 C, 2649.6 at 34, 1958.4 at 37-39, 1689.6 at 39.5, 1401.6 at 40,
  1017.6 at 44; each step leaves only under its own clear point. A sensor fault uses the lowest step.
- **Burst**: macOS gives the kernel no launch/animation hint, so a burst opens at a load onset (the governor wanted more than its
  ceiling on this decision and not on the one before), lasts at most `piano-cpufreq-burst-ms` (1500), the next one needs a new onset
  and `piano-cpufreq-burst-gap-ms` (500); none from the skin boost limit (`piano-cpufreq-skin-boost-limit`, 48 C) and none on Power
  Saver. A sustained load stays on the table's cap.
- The thermal limit (§8 item 8: 90 C ceiling, 10 ms steps) stays on top in every policy. The sensors are still read every 100 ms
  outside the fast tier when the decisions run every 20 ms.
- A level above sustained refused by the firmware (policy 2) turns that off for the boot without counting toward SCMI backoff.
- Lines: `cpufreq: perf policy (machdep.piano_cpufreq_perf, now N): ...` at start, `[Ns] cpufreq: perf policy N (...)` per change,
  `[Ns] perf: policy N (...), tick N ms, ...; skin NN.N C (batt .. quiet .. charger .. wifi .. msm ..); c0 step i cap N MHz, perf cap
  N MHz, N bursts N ms; c1 ...` every 30 s. `machdep.piano_cpufreq_state` (read only): the mode, the tick, the skin and per cluster
  the level, ceiling, perf cap, step, bursts and the residency per level since boot (ms), for before/after windows from user space.
- PianoPolicy `piano-policy-profile=2` (docs/policy.md): Low Power Mode on = Power Saver (profile 1, the GPU ceiling), off =
  Balanced (profile 2) whatever the power source.
- **High Power** (profile 3, 2026-11-22, macOS Energy Mode's third option, docs/policy.md §12): the external-power caps whatever the
  source and, with the perf policy >= 1, the clusters' top levels as the perf cap (`piano-cpufreq-hpm0/1`, 3532 / 4320 MHz), over
  the firmware's sustained level unless a level above it was refused this boot (then sustained, 4089.6 on cpu6-7), no skin table,
  no onset burst; the hard caps (`piano-cpufreq-cap0/1` when given), the boosts and the thermal limit (`piano-cpufreq-hot`) stay on
  top. With policy 0 High Power changes nothing (the measured source's caps). The service publishes `piano-thermal-profiles` = 3
  (PianoPolicy sends 3 only then); `machdep.piano_cpufreq_state` begins `perf=N profile=M above_refused=A/B` and ends each cluster
  with `limit_mhz=N hot_dC=N` (the thermal limit's level, the hottest cpu zone). energy-e23 (2026-11-22): the mode plumbing works
  (High Power ran a 1-thread load in 10.9 s vs 14.5 s Automatic, 20.9 s Low Power); cpu6-7 stayed at the 95 C limit's level
  (2649-3513 MHz, zones 90-95 C most of the time, a few readings above 95 C) with the High Power cap 4320 in place and no refusal:
  the thermal limit, not the mode, set the ceiling (step_wise: down at 95 C, up only under 90 C).

### 15. The full table: `machdep.piano_cpufreq_fullopp` (2026-11-22)

The owner's decision of 2026-11-22 22:43: the CPU on Android's whole frequency table and Android's thermal policy, as the GPU's
full-table line. `Perf.h` (host-tested in `thermal_host` testFullopp), at run time `machdep.piano_cpufreq_fullopp` (root, 0/1;
boot default `piano-cpufreq-fullopp`, 1 since 2026-11-24 gpu/throttle1), acting with `piano-cpufreq=3` and the perf policy >= 1 (§14); 0 = §14 unchanged.

- **Table**: the firmware's 16 + 16 levels (NCC0 384..3532.8 MHz, NCC1 1017.6..4320 MHz, the same lists the stock Android's cpufreq
  policies show); with the full table every level is allowed, 4204.8 / 4320 above NCC1's sustained 4089.6 too (a refusal turns
  that off for the boot, as in §14). The start line `cpufreq: domain N table (MHz:power cost:latency us)` logs the firmware's own
  power cost per level (SCMI DESCRIBE_LEVELS); the CPU voltages are the firmware's and are not visible to the kernel.
- **Scenes** (the stock thermal daemon's CPU rows on the virtual skin of §14): Energy Mode Automatic and Low Power = the normal
  scene (the §14 step table, boosts until 48 C; Low Power keeps the Power Saver caps on top); High Power = the nolimits scene
  (no cap below 51 C virtual skin, 748.8 / 1017.6 MHz from 51 C, clear 50 C, boosts until 51 C). Below a scene's first trigger the
  cap is the table's top (`piano-cpufreq-hpm0/1`).
- **Battery limit** (every stock scene): at or under 3 % 1785.6 / 1401.6 MHz, at or under 1 % 1363.2 / 1401.6 MHz, cleared at 4 %
  / 2 % (PianoPower's `CurrentCapacity`, read every 10 s); no burst or boost while it holds.
- **Silicon rule**: the cpu zones' stock passive trip 95 C (`piano-cpufreq-hot=95`), released under `piano-cpufreq-fullopp-release`
  (87 C: the stock 8 C hysteresis) one level per `piano-cpufreq-fullopp-rise-ms` (100; §14's policies keep `piano-cpufreq-rise-ms`,
  1000); no temperature gate on bursts and boosts beyond the thermal limit itself (`piano-cpufreq-fullopp-gate=1` keeps §14's). The
  critical cut (125 C - margin) and the protection policy stay as they are.
- **Launch clamp** (2026-11-29, `machdep.piano_cpufreq_launch_clamp`, root 0/1, boot default `piano-cpufreq-launch-clamp`, 1; host
  tests `thermal_host` testLaunchClamp): the launch pin (cpu0-5 2745.6, cpu6-7 4089.6 MHz, floor = cap, 1.5 s after an app or
  app-extension exec) is held under the thermal limit instead of being cancelled at its first step: the Governor keeps floor and
  ceiling under the 95 C limit, so cpu6-7 run at min(4089.6, the limit's level) and return to 4089.6 when the limit releases inside
  the window, as the stock launch hint does (min <= max under the kernel's step_wise). Before, any step of the limit (even 4320 ->
  4204.8) cancelled the pin and cpu6-7 fell to the scene's skin step for the rest of the launch (at 40-41 C virtual skin: 4089.6
  for ~0.4 s, then 1401.6 for ~1.7 s of a System Settings pane). Bursts, the input boost and `piano-cpufreq-fullopp-gate=1` keep
  the gate. With the switch on, bursts and boosts also follow the stock boost limit's hysteresis: none from 48 C until the virtual
  skin is under 45 C (nolimits: 51 / 49 C; an Energy Mode change while latched is judged on the new scene's points). No skin step,
  sensor or offset changes. 0 = the rule before.
- **Power states** (2026-11-29; host tests `thermal_host` testPowerStates, testBalanceGate, testBatteryStrict). By the measured
  power source (not the profile's power, which Automatic and High Power report as external on battery too), the battery's balance
  and state of charge, and the Energy Mode: `ac-strong` (external power and the battery not draining, below), `ac-weak` (external
  power with the battery draining, or a source under 5 W), `battery-high` (battery, High Power), `battery-auto` (battery,
  Automatic; also a source not read yet), `low-power` (Low Power, either source), `battery-low` (battery under
  `machdep.piano_cpufreq_battery_strict_pct`, root 0..100, 0 off, boot default `piano-cpufreq-battery-strict-pct` 30: entered under
  30 %, left at 33 %, whatever the mode; the state of charge is the one the battery limit reads, PianoPower's `CurrentCapacity`
  every 10 s). The GPU side uses the same names and takes `ac-strong` from this computation. At or above the strict threshold the
  battery states follow the Energy Mode.
  - Battery balance** (`ac-strong`): read once a second from PianoPower's `PianoCharge` (fresh within 10 s): the net battery
    current = the valid gauges' `Pack0MA` + `Pack1MA` (sample at most 5 s old) and the source's capability (a fresh PD contract's
    `ContractMV` x `SourceMA` or `VBUS` x `AppliedICL`, the larger). A source under 5 W (`piano-cpufreq-ac-min-mw`; a PC USB port
    gives 2.5 W) is never released; a sane source is released at once when plugged. At or above
    `machdep.piano_cpufreq_ac_hold_pct` (root 0..101, default 80) it is always released (near full the charge current tapers to ~0
    and the battery may cover load spikes at the hold). Under it the release drops after 60 s of continuous draining
    (`-ac-window-ms`, counted only under the hold point: every reading under -100 mA, `-ac-deadband-ma`, with no charge or hold
    reading in the window) whose mean is under -300 mA (`-ac-grace-ma`) from `machdep.piano_cpufreq_ac_drop_pct` (default 70) up,
    or under -100 mA below it; charging, holding or a taper at ~0 mA never counts as draining. Dropped, it is released again after
    30 s (`-ac-return-ms`) of readings at or above -100 mA, or at the hold point; a drop within 5 min of the release before it
    doubles the next return hold (up to 5 min), 5 min released resets it.
  - **Performance floor** (`machdep.piano_cpufreq_ac_floor`, root, 0 = off or cpu6-7's floor in MHz up to 3072; boot default
    `piano-cpufreq-ac-floor`, 1958; cpu0-5 `piano-cpufreq-ac-floor0`, 1555): in `ac-strong` (Automatic and High Power;
    `piano-cpufreq-ac-floor-auto=0` keeps it to High Power) and in `battery-high`. The values are the hispeed levels (1958.4 / 1555.2 MHz,
    the level one busy load decision jumps to anyway), so an interaction starts there instead of climbing from 1017.6 / 384
    MHz. `battery-high` also keeps the launch pin, clamped as on power. Cost: idle power while the floor holds (both clusters
    at a higher operating point while idle; DESCRIBE_LEVELS rates a busy cpu6-7 core at 116018 at 1958.4 MHz vs 44022 at
    1017.6 MHz, a relative figure, not a watt model), paid on external power only while the battery is not draining.
  - **Low Power cap** (`machdep.piano_cpufreq_lpm_cap`, root, 0 = the Power Saver caps alone or cpu6-7's cap in MHz, 1017..4320;
    boot default `piano-cpufreq-lpm-cap`, 1958; cpu0-5 `piano-cpufreq-lpm-cap0`, 1555), on top of the Power Saver caps (1785.6 /
    1958.4) in `low-power`, applied last so no pin or burst lifts above it; Low Power keeps no boosts. cpu6-7 1958.4 is the stock
    daily scene's cap at 37-39 C, where a System Settings pane measured about 1.0 s; cpu0-5 1555.2 is its cap at 41-44 C.
    `battery-low` takes the same cap in every mode (the Power Saver caps when the switch is 0), no floor, and no launch pin above
    the cap.
  - `ac-weak` and `battery-auto` keep the policy as it was. In Automatic the normal scene's skin steps stay on top of the floor. Every floor is a Governor floor (never
    above the ceiling) and every cap a minimum, so the 95 C limit, the scene's skin steps (nolimits 51 C: 748.8 / 1017.6), the
    battery limit and the hard caps always win.
- **WALT-like demand** (`machdep.piano_cpufreq_walt`, boot default `piano-cpufreq-walt`, 0; perf policy >= 1): each core's window
  work = busy share x the cluster's frequency in that window, a history of 5 windows, demand = max(latest, mean); the cluster's
  demand is the max over its cores; the governor wants demand / 0.8, hispeed at >= 90 % busy, ups at once, downs held as in §14.
- **Test only** (`piano-cpufreq-sweep=1`): `machdep.piano_cpufreq_sweep0/1` pin a cluster at the fastest level <= the MHz written
  (floor = ceiling; no scene, burst or boost; the power and hard caps and the thermal limit on top; 0 = free);
  `machdep.piano_cpufreq_measure` (write 1) measures each core's clock (dependent adds) at the next poll (`[Ns] sweep: clock N`).
  With the full table or the sweep a LEVEL_GET per cluster every `piano-cpufreq-fw-check-ms` (1000) compares the firmware's level
  with ours (`fullopp: domain N: the firmware reports ...`).
- Lines: `fullopp: machdep.piano_cpufreq_fullopp now N ...` at start, `[Ns] fullopp: on|off, walt on|off` per change, `[Ns]
  fullopp: on, scene normal|nolimits, walt .., battery N % (limit level N), launch clamp on|off, boost limit latch set|clear; c0
  step i cap N MHz, ceiling N MHz, sweep N MHz, fw N MHz (a/b differ), demand N MHz, pin clamped N ms, N cancels; c1 ...` and
  `[Ns] power: state S, charger N mW, battery N mA (mean N), released 0|1 (return N s), floor N / N MHz on|off, Low Power cap N /
  N MHz on|off, battery N % (strict under N %: on|off)` every 30 s; `[Ns] fullopp: boost limit set|cleared at N C skin ...`, `[Ns]
  fullopp: launch clamp on|off ...` and `[Ns] cpufreq: power state S (charger N mW, battery N mA, N %, MODE): floor on|off, Low
  Power cap on|off` per change. `machdep.piano_cpufreq_state` appends per cluster `scene_step= scene_mhz= sweep_mhz= fw_mhz=
  fw_checks= fw_mismatch= demand_mhz= pin_limited_ms= pin_cancels=` (ms the launch pin ran clamped under the thermal limit; launch
  windows the gate refused, 0 with the clamp), a segment `| fo fullopp= walt= soc= soc_level= measures= clk_ms= clk=cpu:MHz,...
  launch_clamp= boost_latch=` and a last segment `| power_state= charger_mw= ac_released= ac_floor= ac_floor0= ac_floor_on=
  lpm_cap= lpm_cap0= lpm_cap_on= soc_pct= battery_strict_pct= battery_strict= battery_ma= battery_mean_ma= battery_mean_valid=
  ac_return_ms= ac_hold_pct= ac_drop_pct=`.

### 16. The hardware safety envelope: `machdep.piano_cpufreq_skin_policy`, `machdep.piano_cpufreq_battery_guard` (2026-11-29)

The owner's direction of 2026-11-29 13:3x: macOS draws more power than Android, so performance may be released beyond the stock
comfort limits as long as the hardware temperatures stay safe. `Envelope.h` (portable, host tests `envelope_host`) replaces the
stock skin steps of §14/§15 as the limiting skin curve; the silicon rules stay as they are.

- **Junction**: unchanged (the 95 C step rule with its 87 C release, the 105 / 115 C emergency rules).
- **Skin touch safety** (`machdep.piano_cpufreq_skin_policy`, root 0/1, boot default `piano-cpufreq-skin-policy`, 1; 0 = the
  stock comfort scenes exactly as before), on the same virtual skin, in every Energy Mode:

  | virtual skin (rising; left 1 C under each trigger) | cpu0-5 | cpu6-7 | stock normal scene there (cpu0-5 / cpu6-7) |
  |---|---:|---:|---|
  | under 42 C | no cap (3532.8) | no cap (4320) | 2745.6 down to 1555.2 / 3072 down to 1401.6 (steps from 34-41 C) |
  | 42 C | 2745.6 | 3072 | 1555.2 / 1401.6 |
  | 43 C | 2400 | 2438.4 | 1555.2 / 1401.6 |
  | 44 C | 1996.8 | 1958.4 | 1555.2 / 1017.6 |
  | 44.5 C | 1555.2 | 1401.6 | 1555.2 / 1017.6 |
  | **45 C ceiling** (left under 44 C) | 748.8 | 1017.6 | 1363.2 / 1017.6 |
  | 47 C emergency (left under 45 C) | 384 | 1017.6 | 960-748.8 / 1017.6 |

  The ceiling: IEC 62368-1 Table 38 gives 48 C (TS1) for a surface held in normal use for more than 1 min and less than 8 h, the
  same for every material (the back is an aluminium unibody); our virtual skin reads 0.5-1.5 C under the stock scale its weights
  were tuned on, plus the estimate's own error: 48 - 3 = 45 C. Bursts and the launch pin end at the ceiling (latched at 45 C,
  cleared under 43 C, instead of the stock 48 / 45 C). A skin fault takes the ceiling rung. In High Power the curve also caps the
  nolimits scene's free band above 42 C (that scene's own cap comes only at 51 C, above the touch limit).
- **Battery** (`machdep.piano_cpufreq_battery_guard`, root 0/1, boot default `piano-cpufreq-battery-guard`, 1), on the warmer of
  the ADC battery thermistor and PianoPower's `PianoCharge` `BatteryTempDeciC` (the charging policy's warmest reading: both gauges,
  that thermistor, the firmware's 0x202a; fresh within 10 s): charge current first (PianoPower's warm band, `piano-power-warm-fcc`,
  1000 mA from 42 C, 500 mA from 45 C; [charging-policy.md](charging-policy.md) §1), then 45 C (left under 43 C) no performance
  release (no frequency floor: ac-strong is taken as ac-weak, battery-high as battery-auto), 48 C (left under 45 C) the Low Power
  cap in every mode and no bursts or boosts, 55 C (left under 50 C) the slowest levels 384 / 1017.6 MHz. No reading at all is
  never cool: the guard holds at least 45 C's step.
- Lines: `envelope: machdep.piano_cpufreq_skin_policy now N ...` at start, `[Ns] envelope: skin policy ...` and `[Ns] envelope:
  battery guard warm|hot|critical|normal at N C (sources)` per change, `[Ns] envelope: skin policy N, c0 rung i cap N MHz, c1 rung
  i cap N MHz (ceiling 45 C); battery N C (sources), guard on|off LEVEL` every 30 s. `machdep.piano_cpufreq_state` ends with `| env
  skin_policy= battery_guard= env_step0= env_cap0= env_step1= env_cap1= batt_mC= batt_valid= batt_src= batt_heat=`.
- **GPU on K2V thermal.** Skin policy 1 selects the handheld or docked GPU envelope. The keyboard cover selects docked automatically.
  Skin policy 0 retains the manual tables. The 45 °C pack threshold still removes the performance floor.
  The GPU pack cap steps at 50/52/54/56/58 °C and composes with the skin cap in every Energy Mode.
  The CPU and charging limits above retain their original thresholds. [Profile selection, GPU rungs and stock comparison](gpu-dvfs-thermal.md#docked-and-mobile-skin-bands)

## Fix-image gate

**HOLD (OWNER-1037).** The audit is host-only. Live System Settings propagation on AC and battery, ADC and TSENS recovery on
the installed system, the ordered CPU/GPU/charger response, physical shutdown, and qualification of higher GPU OPPs remain open.

Path: macOS 27.3's Battery settings or `pmset` selects the source-specific Energy Mode in powerd. The two Darwin notifications
carry its active state to the policy agent, then to PianoPolicy's paired sysctl. PianoThermal applies the profile against SCMI
power, skin and die ceilings. PianoA830 applies the independent ceiling slots and thermal guard before GPU clock/bus votes.
PMIC ADC5 feeds CPU/GPU virtual skin and PianoPower's battery, connector and charger votes. A confirmed TSENS trip requests the
CPU minimum and the GPU park before the optional XNU halt. The pinned Linux/Ubuntu reference supplies the TSENS and ADC register
semantics, cooling maps and hysteresis, and the Android tables supply the scene limits.
[27.3 powerd provenance](../../package/PianoPolicy/UPSTREAM) · [TSENS and ADC provenance](../../package/PianoThermal/UPSTREAM) · [GPU qualification](gpu-dvfs-thermal.md#fix-image-gate)

Checks: ours-OK in host models for the paired flags, CPU scene and die transitions, GPU slot and guard arbitration, ADC pin
ownership and freshness, charger thermal latches, and critical confirmation and recovery. Unknown on hardware for the live
powerd notification timeline, management firmware ACK timing, sleep temperature continuity, and the shutdown path through PSCI.
A failed SCMI transport remains a limit on software clock control. Hardware OPP qualification still requires per-tier
thermal and frequency receipts.

Root cause: split policy snapshots, independent GPU cap reads, unconfirmed or aged sensor evidence, and recovery paths that
could discard an active hold. The findings and the sensor-to-actuator regressions above identify the affected boundaries.

ONE change: carry conservative thermal state across Energy Mode, sensor-validity and sleep transitions, with each actuator
applying its existing limits. Preserve the daily profile and the current GPU qualification gate.
