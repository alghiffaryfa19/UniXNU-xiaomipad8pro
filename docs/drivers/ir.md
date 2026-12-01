# IR transmitter: SE15 / GPIO29 (`PianoIR`)

The emitter is the MOSI line of QUP2 serial engine 7 ("SE15", `spi@89c000`, `xiaomi,piano-ir-spi` in the pinned piano DT),
GPIO29, active high, with no supply of its own. The kext is listed in `configs/k27-native-kexts.txt` and default-off
everywhere: no profile sets `piano-ir`, so without the boot argument the kext is inert (no MMIO maps, no thread).
The userland layer includes the `piano-ir` CLI without a launch job. The Ubuntu port drives the same emitter through LIRC
(`ir-ctl`).

## 1. Hardware

The waveform is the SPI bit stream at 1.92 MS/s: a mark is the carrier built from bits (period round(1920000 / carrier)
samples, the first duty % of them high, the phase restarting at every mark), a space is zero, and each duration rounds to
round(us·1.92) samples. Bits are MSB first inside native 32-bit words and every segment's wire is zero-padded to a 1024-byte
boundary (MOSI idles low between segments). Pins gpio28 MISO, 29 MOSI (the LED), 30 CLK, 31 CS (function 1 `qup2_se7`, 6 mA,
no bias - the DT's `qup-spi7` states); between sends the DT's idle state: gpio28/30/31 plain GPIO at 2 mA bias-disable and
gpio29 a GPIO output driven low (the only IR-off state on this board). Clocks: GCC vote word `0x52010` (bits 0-3 the QUP2
wrapper, 17 s7) under PianoA830's lock word (tag `0x49523031` "IR01") - the owner's power policy is nothing-stays-on: every
send takes the votes and the branch polling around itself and gives the votes back when it finishes (bring-up and unload
leave nothing on either), the s7 RCG `0x1e8b8` programmed to XO 19.2 MHz with no divider before every send (the GENI engine
divides it directly; with DFS on, performance level 0 is programmed the same way). PianoIR's release clears all five bits,
including the wrapper bits PianoBluetooth holds while its SE6 UART is up (piano-bt=3: it votes once at bring-up and withdraws
at UART stop, it does not re-vote per access), so an IR send during active BT traffic gates QUP2 until BT re-brings-up:
piano-bt=3 together with piano-ir=1 is a diagnostic combination, not a supported pairing. The transmit mode is FIFO PIO
always (the spi-geni-qcom fallback rule: even when the engine's FIFO interface reads disabled, IF_DISABLE=1); PianoIR
never arms the SE-internal DMA master and never writes an SMMU entry - the bypassed-`0x423` DMA fetch wedged the machine
on the first real send (2/2 resets, 2026-12-01: the private evidence notes). Linux and Android
run GPI DMA on stream `0x423` translated; that owner mode stays a later gate. Facts and sources:
`package/PianoIR/IrBus.h`, `UPSTREAM`.

## 2. Levels and boot arguments

| Arg | Default | Effect |
|---|---|---|
| `piano-ir=1` | 0 | the only level: the pins, the votes and the five branches, the s7 RCG and its DFS table, SE15's FW/IF_DISABLE/STATUS/HW_PARAM_0 and the QUP2 version once clocked, the SMMU entry of `0x423` (read only); then the transmitter (GENI init in FIFO PIO - no DMA master, no bypass, IF_DISABLE logged and never mode-switching, the 1.92 MS/s clock pick, the pins handed to the engine and put back to the idle state; the votes live only around each send and nothing stays on after bring-up) |
| `piano-ir=N` with N > 1 | 0 | clamped to 1 with a note (PianoIR has one level) |
| `piano-ir-gpi=1` | 0 (absent, 0 or any non-1) | the GPI-DMA lane's opt-in for a FIFO-disabled engine (IF_DISABLE=1, pad2's SE15): DEFAULT OFF - without it the bring-up stays the c17.4b-proven survey-only shape and the log carries `gpi: disabled by default (set piano-ir-gpi=1 to opt in)`. With it, gpiUp first reads `GSI_EE_n_GSI_HW_PARAM_0` (gGpiBase + 0x20000, PA 0x810000) and refuses a window that reads 0 (orphaned/clamped) BEFORE any store - the pad2 early-death (`C175-EARLY-DEATH-RCA` 2026-12-02: gpiUp's first write, PA 0x817010, instant SoC reset) is unreachable either way |

A send takes an odd count of up to 1024 durations (1..500000 us each), pulse first, alternating, pulse last; carrier 30-56 kHz
(default 38 kHz) and duty 1-99 % (default 40, the high share strictly between 0 and the period). The kext splits a wire longer
than one 32768-byte segment into back-to-back segments (the documented deviation from Linux, which refuses instead; the clocks
stay up for the whole call), at most `kMaxSegments = 8` segments (about 1.09 s at 1.92 MS/s) and refuses with -EINVAL beyond.
`machdep.piano_ir_state` (a runtime sysctl OID, never a static `SYSCTL_*` macro) is the level, readiness and the send
statistics. The user client is offered only to an administrator.

## 3. Tool

`sudo piano-ir status` (also without arguments): `machdep.piano_ir_state`.
`sudo piano-ir send-nec ADDR CMD [--repeat N] [--carrier HZ] [--duty PCT]`: an NEC frame (address and command 0..0xff) and N
repeats 110 ms apart - the repeat is the same frame again, the encoder list has no separate NEC repeat code (documented).
`sudo piano-ir send-raw [--carrier HZ] [--duty PCT] D ...`: durations in microseconds, ir-ctl's `+9000 -4500` signs and
`pulse`/`space` words accepted, `-` reads standard input, a trailing space is dropped. Exit 0 sent, 1 failed, 2 usage / no
service. The result is the out.err errno-style code (0, -EINVAL, -ENODEV, -EPERM, -EBUSY, -ETIMEDOUT, -EIO), not an IOReturn
(documented deviation).

## 4. Expected lines (piano-ir=1)

```
PianoIR: start: piano-ir=1, ...
PianoIR: pins as found: gpio28 ... gpio29 ... gpio30 ... gpio31 ...
PianoIR: clock as found: s7 rcg ... (DFS on/off): ... Hz at CLK_SEL 0 ; votes as found: ... ; branches ...
PianoIR: geni: votes ... -> ... (set under the lock, N lock waits); branches on: ...
PianoIR: clock: s7 rcg programmed to XO 19.2 MHz (DFS ..., UPDATE cleared): ... -> 19200000 Hz at CLK_SEL 0
PianoIR: geni: FW ... (protocol 1: SPI), IF_DISABLE ... (FIFO ...), STATUS ..., HW_PARAM_0 ..., QUP ...
PianoIR: smmu: stream 0x423 (read only): ...      (the survey; PianoIR writes no SMMU entry)
PianoIR: geni: init (FIFO, polled): 0; M_CLK_CFG ... DMA_MODE 00000000 SE_IRQ_EN 00000000 DELAY ...; sample 1920000 Hz from 19200000 Hz
PianoIR: votes ... -> ... (released under the lock)        (bring-up leaves nothing on)
PianoIR: pins idle: gpio29 ... dark: GPIO output, driven low ...
PianoIR: stage 4: ready; at most 8 segments per send ...
PianoIR: geni: votes ... -> ... (set under the lock, N lock waits); branches on: ...   (each send re-takes them)
PianoIR: clock: s7 rcg programmed to XO 19.2 MHz ...        (re-programmed before every send)
PianoIR: geni: segment K sent: N bytes in T us, moved N of N
PianoIR: pins idle: ... (after every send)
PianoIR: votes ... -> 00000000 (released under the lock, N waits)   (after every send; without the lock: "cleared without the lock")
```

## 5. Qualification

The host suites check the waveform bit by bit, the splitter (segment boundaries, the oversized-entry splits, the total cap),
the transmit validation, the bus facts against register models and the encoders (the NEC golden frame entry by entry, an RC5
round-trip through the encoder's own convention, the Sony leader and bit structure). Both run under ASan/UBSan from
`tooling/k27/build-native-piano-ir.sh`: `package/PianoIR/tests/ir_host.cpp` and `package/PianoIR/tests/enc_host.c`.
The installed daily configuration keeps the previous build's emission-free bring-up evidence: stream `0x423` bypass, GPIO29
dark, a `64/64` bytes DMA loopback, `piano-ir-state` and zero sends persisted across a disk reboot
[November 27 register and loopback results](../results-2026-11-27.md#se15-infrared-bring-up). That bring-up (level 2, the
loopback, the setProperties sends) predates this single-level redesign; the tablet re-verification of the new level-1 bring-up
and of a real send is open.

Optical IR emission verification remains **HOLD** pending an attended receiver check that also verifies GPIO29 returns low
after a send. The unprivileged-send refusal and an administrator send after sleep/wake also remain open.

## 6. Teardown and failures

GENI is the only transmit path; GPIO bit-banging can leave the emitter high if its thread is preempted, so the driver keeps
GPIO29 driven low whenever GENI is not sending. Every send takes the votes again, polls the five clock branches (they are
off after the previous send's release; a branch that stays off: the send is skipped with -EIO, the next one retries),
re-programs the s7 RCG and gives the votes back when it finishes, on every exit - the clocks stay up only for the call
itself. The engine must be idle before a send (a busy engine: -EBUSY). Every segment's wait is bounded (`irFifoPollLimitUs`:
twice its wire time plus a 100 ms margin, at most ~0.37 s per full-size segment, ~2.98 s for the whole 8-segment send), so
a dead FIFO stops with -ETIMEDOUT and one snap line - never a hang or a reset. A timed-out segment logs the engine's snap
registers (M_IRQ, STATUS, the FIFOs, the DMA LEN_IN words) and the send stops; the engine recovers itself (cancel and
abort). Sleep parks GPIO29 low and releases the votes (`setPowerState(kOff)` acknowledges synchronously - nothing
stays on across the sleep); sends are refused across the sleep with -ENODEV; `kOn` re-votes, re-polls the branches and
re-programs the s7 RCG before letting sends through again, and thread teardown releases the votes before unmapping GCC.
The FIFO staging buffer lives from bring-up to kext stop.

## 7. Piano Remote (the app, 2026-12-01)

`/Applications/PianoRemote.app` (unit `piano-remote-app` in `configs/userland.toml`): the SwiftUI IR-blaster
app over PianoIR's user client. Chinese UI: pick a category (空调/电视机/机顶盒/…) → a brand (Chinese,
English or pinyin search; Chinese brands first) → a code set (try-next-code stepping, 试下一个) or a
button grid; a TV/STB-style layout, a state-based AC panel (power/mode/temperature/fan/swing, the frame
composed by the decoder from the state with per-model capability masks), favourites ("我的遥控器") in
defaults. Sends go through selector 0 (`PianoIrMsg.h`); the user client needs an administrator task, so
an admin user works from Finder, everyone else gets -EPERM. Without `piano-ir=1` the app shows a banner
and refuses to send. No network at runtime.

Data: `irlib.bin` (a resource, ~2 MB) holds the IRext index and binaries (pinned snapshot 20260929, MIT)
plus Flipper-IRDB files pre-expanded into commands (pinned commit d126fb1b, CC0). It is a build output:
`python3 tooling/ir/build-irlib.py --full` writes `out/ir/irlib.bin` (+ `irlib.json` with sources,
hashes, counts); `--mini` builds a small offline fixture container for tests. The IRext decoder
(third_party/irext, MIT, pin 471f9688) and our Flipper parsed/raw encoders (NEC/NECext/Samsung32/SIRC/
RC5/RC6 with Flipper-firmware wire semantics; NEC and RC5 match `package/PianoIR/IrEncoders.h`) are
compiled into the app (tooling/native/piano-remote/engine). Licence texts ride as Resources/LICENCES.txt.

Install/stage: build the data, then stage as usual — `python3 tooling/ir/build-irlib.py --full && python3
tooling/userland/stage.py` (a fresh seed) or `--live` with the carry rules of docs/userland.md §7. The
app exe's CDHash joins the trust cache (the Info.plist and Resources are not trusted).

Host tests: `tooling/ir/test-build-irlib.py` (converter, fixture vectors, byte determinism),
`tooling/native/piano-remote/tests/run-engine-host.sh` (engine goldens, analytic protocol vectors,
round-trips, the IrEncoders.h cross-checks), `tooling/native/piano-remote/tests/run-app-host.sh` (the
bundle builds from the mini container, arm64, ad hoc).

## 7. Piano Remote (the app, 2026-12-01)

`/Applications/PianoRemote.app` (unit `piano-remote-app` in `configs/userland.toml`): the SwiftUI IR-blaster
app over PianoIR's user client. Chinese UI: pick a category (空调/电视机/机顶盒/…) → a brand (Chinese,
English or pinyin search; Chinese brands first) → a code set (try-next-code stepping, 试下一个) or a
button grid; a TV/STB-style layout, a state-based AC panel (power/mode/temperature/fan/swing, the frame
composed by the decoder from the state with per-model capability masks), favourites ("我的遥控器") in
defaults. Sends go through selector 0 (`PianoIrMsg.h`); the user client needs an administrator task, so
an admin user works from Finder, everyone else gets -EPERM. Without `piano-ir=1` the app shows a banner
and refuses to send. No network at runtime.

Data: `irlib.bin` (a resource, ~2 MB) holds the IRext index and binaries (pinned snapshot 20260929, MIT)
plus Flipper-IRDB files pre-expanded into commands (pinned commit d126fb1b, CC0). It is a build output:
`python3 tooling/ir/build-irlib.py --full` writes `out/ir/irlib.bin` (+ `irlib.json` with sources,
hashes, counts); `--mini` builds a small offline fixture container for tests. The IRext decoder
(third_party/irext, MIT, pin 471f9688) and our Flipper parsed/raw encoders (NEC/NECext/Samsung32/SIRC/
RC5/RC6 with Flipper-firmware wire semantics; NEC and RC5 match `package/PianoIR/IrEncoders.h`) are
compiled into the app (tooling/native/piano-remote/engine). Licence texts ride as Resources/LICENCES.txt.

Install/stage: build the data, then stage as usual — `python3 tooling/ir/build-irlib.py --full && python3
tooling/userland/stage.py` (a fresh seed) or `--live` with the carry rules of docs/userland.md §7. The
app exe's CDHash joins the trust cache (the Info.plist and Resources are not trusted).

Host tests: `tooling/ir/test-build-irlib.py` (converter, fixture vectors, byte determinism),
`tooling/native/piano-remote/tests/run-engine-host.sh` (engine goldens, analytic protocol vectors,
round-trips, the IrEncoders.h cross-checks), `tooling/native/piano-remote/tests/run-app-host.sh` (the
bundle builds from the mini container, arm64, ad hoc).

## Fix-image gate

**HOLD — OWNER-1037.** The kext and CLI passed host checks for malformed and oversized frames and for the segment splits.
The installed daily configuration remains default-off (`piano-ir` absent, no profile sets it); the previous build's
emission-free loopback still supplies the hardware evidence for the hardware bring-up itself.

Attended receiver verification, GPIO29 low after a real send, and a wake-and-send check remain open. Hardware timing and
GPIO29 across a sleep that interrupts a real burst still need qualification.
