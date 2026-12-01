
Measured 2026-11-11 06:50 (owner pressing, live over the USB console): vol+ (PM8550 GPIO6, active low) down/up -> consumer
reports accepted (handleReport 0); vol- (PON bit 6, PON [10] 0x50) down/up; power (PON bit 7, 0x90) down/up (masked in that run
with piano-input-mask=6, so not reported to macOS). 0 read errors.

Battery (2026-11-11, not run yet): the poll adapts, 10 ms while a key is down or changing and for 1 s after, every
piano-input-idle ms otherwise (default 40; 0: the old 10 ms); presses of 82 ms or more are still caught (Buttons.h PollPlan,
host-tested). Stage 3 also logs the PON and GPIO6 interrupt registers once, read only. Every minute: `PianoInput: idle: N
wakeups in 60 s, irq 0 (...)`. The PMIC-arbiter interrupt path (SPI 746 through the PDC) is described in docs/power-irq.md 2.4.
2026-12-01 (host-tested, not run; the private evidence notes rank 2): `piano-input-irq=1` is the default -- the
keys are PMIC interrupts and the arbiter's summary line (PDC pin 1 -> SPI 746, level high) is attached: the PON/GPIO6 key
interrupts enabled and the per-APID accumulators turned on over the owner channels (each write read back; the chnls window
0x0c500000, the PianoPower write shape), the handler clears the asserted accumulator word and kicks the poll thread, which
samples, clears the PMIC latch (LATCHED_CLR 0x14, Linux's pon_pwrkey ack) and runs the same debounce, power key and reports as
polled. While the interrupt is live the 10/40 ms idle polling is retired: at rest the thread waits on it, at most 100 ms
(Buttons.h kIrqGuardMs -- the guard is the poll that stands in if the line never delivers, and three latched key edges it never
answered put the old loop back; a storm on the line does the same). `piano-input-irq=0` is the read-only polled form exactly as
before. The wake-up line reads `idle: N wakeups in 60 s, irq M (the PMIC periph summary: ...)`.
2026-11-12 (opt-in, host-tested, not run): `piano-input-dark=MS` (at most 200) stretches the idle period while the display is off
(NativeGopDisplay's `piano-display-power`, followed through its messages); a press of MS + 42 ms is always caught then, a shorter
tap can fall between two samples (buttons_host `testDarkPolling`), hence 0 by default until short presses in the dark are tested.

Power key and system sleep (2026-11-11, host-tested, not run; docs/policy.md 5.1, docs/power.md 4). With a PianoPolicy service
there (`piano-policy=N`), the power key is held back (`PowerKey.h`): a press still down after 1.5 s is a long press, the HID Power
usage down then and up at the release (PianoPolicy is not asked); released before, PianoPolicy is asked on the release
(`callPlatformFunction("piano-policy-power-key", heldMs)`): taken, nothing reaches macOS; not taken (level 1, no system sleep,
`piano-policy-powerkey=0`), the Power usage down and up at once. Without PianoPolicy, or with the power key masked
(`piano-input-mask`), the key is reported as it happens, exactly as before. Lines: `power key: PianoPolicy found: ...` (at the
first press after it appeared), `power key: short press N ms: PianoPolicy took it` / `...: macOS's (HID Power usage)`, `power key:
held 1500 ms: a long press, ...`. PianoInput is in the power tree (`pianopower::join`): `setPowerState(off)` parks the poll thread
between two samples, so no SPMI read is in flight while the kernel (k27 0062) polls the PON through the same observer channel
(`sleep N: the poll thread is parked ...; power key presses ...`); on wakes it (`wake N: polling again; the keys are read afresh
...`): the debounce starts over, a key down then is reported only after it has been up once, a press in progress is forgotten
(the release goes to macOS if it had the press). Host tests: `tests/buttons_host.cpp` `testPowerKey` (no PianoPolicy, taken, not
taken, long press, the 1.5 s threshold, other keys meanwhile, masked, PianoPolicy appearing mid-press, a sleep during a long press
and a key held through the wake).

Simulated presses (2026-11-24, host-tested, not run; private analysis 20261124-keys-lid): `piano-input-sim=1` registers
`machdep.piano_input_sim` (root writes `ms | keys << 16`, 50..10000 ms; keys 0 = the power key, 2 vol+, 4 vol-; reads the number of
presses accepted). The simulated keys are OR'ed into the decoded PMIC sample, so the press takes the debounce, `PowerKey.h`
(PianoPolicy's short press, the HID Power usage for a long one) and the HID report like a real one (`KeySim.h`, `buttons_host`
`testKeySim`). A real press adds only the PON / GPIO6 read and, while suspended, the kernel's power key wake. Lines: `sim N: power
down for M ms (machdep.piano_input_sim) ...`, the key edges with `, simulated (machdep.piano_input_sim)`; refusals `sim: value ...
refused: ...` (EPERM without the argument, EBUSY while one runs, EINVAL otherwise). Without the argument the sysctl does not exist.

## Goals 6 and 9 offline button safety suite

Run `python3 scripts/ci/self-tests.py --only package/PianoInput/tests/` from the repository root. The ASan/UBSan suite in
[`tests/input_buttons_safety_host.cpp`](tests/input_buttons_safety_host.cpp) feeds GPIO6 and PON samples through the live
headers' debounce, power-key policy and one-byte Consumer Control reports. It checks bounce, rapid presses, both chord release
orders, stuck-key release on resume, and a `piano_input_sim` value of `150` waking the display without interrupting physical
volume input. The suspended path uses the kernel's portable wake policy to check physical Power and RESIN edges.

PianoInput emits a report when its state changes. The host-only consumer models volume repeat with a one-entry queue,
coalesces missed ticks, and cancels pending repeats on volume changes. Opposing volume keys pause repeat until one releases.
Power bits leave the volume repeat schedule alone.

**Physical button verification remains HOLD.** On-device GPIO/PMIC behavior, firmware chord handling and macOS repeat still
require hands-on verification. The daily profile stays at `piano-input=2`.
