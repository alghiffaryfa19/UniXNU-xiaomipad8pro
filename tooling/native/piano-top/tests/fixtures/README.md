Fixtures: real captured strings from the tablet, used verbatim by the parser selftests of
piano-top (`piano-top --selftest --fixtures tests/fixtures`) and PianoMonitor.app
(`PianoMonitor --selftest --fixtures <this dir>`).

cpufreq-sample1.txt  machdep.piano_cpufreq_state, full: 20261201-chgfast/live-samples/sample-1.txt
                     (the private evidence notes on the capture host): two clusters, res_ms, the fo,
                     power_state and env sections.
gpu-sample1.txt      machdep.piano_gpu_state, full: the same capture.
policy-sample1.txt   machdep.piano_policy: the human status line (shown as-is, never parsed).
truncated-dtab.txt   the same cpufreq sysctl as 20261130-combined16/run-c16t-1704/d-tab.txt's
                     capture `cut` truncated it (~360 chars): the parsers must keep the fields
                     before the cut and leave the rest missing.
ireg-s1.txt          the ioreg subtree shape of the PianoPower service (PianoCharge dict on the
                     parent, the AppleSmartBattery node below): 20261201-chgfast s-1 (on AC, not
                     charging, packs discharging; the u64-wrapped negative amperages).
ireg-s4.txt          s-4: PD 5 V attach in flight (InputMW 0, MiPPS set-start).
ireg-s5.txt          s-5: charging on USB 5 V - composed to the pad1 piano-top line the parser bug
                     came from (batt 70 % +5.2 W chg | in 8.4 W USB 5 V): PianoNetPowerMW +5200
                     (+ charging), InputMW 8400, so the system estimate is 8.4 - 5.2 = 3.2 W.
                     Not a tablet capture.

The four power-*.txt fixtures are synthetic. They cover net pack charge, a weak
5 V / 80 mA charger with wrapped negative pack readings, discharge on battery
with only average current, and an attached charger with InputMW unavailable.
