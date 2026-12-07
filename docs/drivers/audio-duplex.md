# B2 full-duplex audio: cold speaker-open mic FIFO gap

2026-11-27. Target: Xiaomi Pad 8 Pro (`piano`, SM8750). Source baseline:
`48e17698db6439cb4c1f343157b40ceb3340a225`, branch
`codex/b2-audio-duplex-gap-ana`. The [opt-in amplifier fix](#opt-in-amplifier-transitions)
and its host validation follow the cold-open analysis. Installed `v13.1y12u` and its
daily defaults stay unchanged. OWNER-1037's push hold runs until
**2026-11-30 10:37 SGT**. The RAM protocol requires a separately scheduled session.

The specific transition under analysis is the installed `v13.1y12q`
[inst-y12q-obs6 Capture 2](../results-2026-11-27.md#installed-microphone-and-active-duplex-inst-y12q-obs6):
one **1,776-frame / 37 ms** mic FIFO deficit at cold speaker graph open with
`duplex-hold=0`, then **+0 further missing frames over seven seconds** and
zero reported ADSP/HAL faults. Capture lasted 11.60 s / 556,800 frames;
speaker `underruns=0`, `spk_starts=1`, `failed=0`, `fallbacks=0`, with clean
GLINK and mic release. This is existing installed evidence, not a new run on
`v13.1y12u` or a new measurement by this analysis.

**Finding:** the exact host starvation path is the speaker plan's terminal
local **"amplifiers on"** action, after graph START, on the same worker that
copies mic READ_DONE and reposts READs. Four sequential FS19xx starts request
**40 ms of sleep plus I²C/service time** while the independent input engine
continues draining its FIFO. The new clean-room model reproduces a one-time
1,776-frame shortage with zero faults and a clean seven-second tail under
explicit synthetic starting conditions. `duplex-hold` does not remove this
path. The installed summary lacks the action timestamps and FIFO fill needed
to attribute its exact event uniquely; a concurrent firmware clock/graph stall
remains `unknown`. **37 ms is the missing-sample duration, not a measured
37 ms lock hold, graph command latency or DMA outage.**

The earlier analysis also covers occasional playback dips/stutters when microphone
capture starts or runs alongside playback. Independent functional passes do
not close sustained duplex continuity. The
[calibrated AVFoundation result](../results-2026-11-27.md#calibrated-microphone-and-c920-playback)
used a **−36 dBFS stimulus**, not a −36 dBFS recorded microphone level. Its
4-second recording included a brief speaker stimulus; the measured microphone
tone window was −12.90 dBFS RMS, −4.55 dBFS peak, with zero clipped samples.
That provides limited acoustic overlap evidence, not a long duplex stress or
input-open transition test against uninterrupted output. The
[installed idle baseline](../results-2026-11-27.md#audio-duplex-baseline)
reports `timing=0`, protection request 3, MIPLAY request 1, gain 243 and healthy
idle GLINK. That earlier idle observation left the active concurrent ledger
pending; the later installed Capture 2 above supplies bounded active evidence.

For that reciprocal playback symptom, input startup does not explicitly
restart Speaker in our code. Apple HAL/VirtualAudio may reconfigure its
duplex route; that behavior remains
unobserved for the failing window. There is a concrete shared-worker stall
exposure at VA startup, despite separate host engine threads and buffers.
Signed sound age and the default `period240` speaker burst reserve are already
implemented. The optional 480-frame host batching path retains a different,
insufficient reserve policy. None of these source facts identifies the current
audible failure without synchronized active evidence.

## Evidence boundaries and reference pin

Source citations use repo-relative `file:symbol` references at the source
baseline; the cold-open table adds exact production line numbers. To keep
the tables readable:

- `A/` expands to `package/PianoAudio/`.
- `N/` expands to `package/PianoMicNS/`.
- `P/` expands to `package/PianoPower/`.
- `K/` denotes a path relative to the **Linux** repository at
  `7f8d6bedde479a01f4a05d6d0581b43c7fd20a01`.

The earlier Linux comparison was read using `git show` at that exact commit,
including the board DTS, PCM, GPR, GLINK, VA and FS19xx sources. The reference checkout's
HEAD differs; it is not substituted for the pin. Linux is a behavioral
specification; no GPL implementation is copied.

[audio.md](audio.md), especially §5, “Capture FIFO startup and clock
reconciliation,” “Speaker output epoch startup,” and §§12–13, documents the
IOAudio2 ABI, recent FIFO policies, protection, MIPLAY and clock-hold experiment.
Its older topology/kernel pins and staged bring-up text describe their own
revisions. Current source resolves differences: the DSP transport exists,
Mic is mono at the HAL, the shared worker sleeps 5 ms while running, and the
default reader requires current-epoch PCM before unmute. Historical narrative
or a passing host assertion is not installed acceptance.

## Cold speaker-open gap: exact path and causal limit

### End-to-end host path

The relevant order is **Mic already primed -> cold Speaker joins**. Input
startup's VA sleeps are the reverse transition and cannot explain this path
as a fresh VA-on action. With request `spk=3`, the protection variant is
endpoint-owned TDM clocks; MIPLAY request 1 inserts its graph. Both protected
and passthrough plans end with the same synchronous amplifier action.

| Boundary | Production evidence at the baseline | Consequence |
| --- | --- | --- |
| Speaker StartIO and first nonzero PCM | `A/PianoAudioDevice.cpp:485,543–555`; `A/AudioLive.c:180–228` (`audio_live_running`, `audio_live_play`) | Output intent/epoch changes; input intent, priming and FIFO are retained. First sound while not accepting sets the wake flag. |
| Worker drains replies, then ticks | `A/AudioDsp.cpp:676–703,725–726` (`liveRun`); `A/AudioLive.c:1985–1987` | One worker drains the inbox, runs speaker before mic, then sleeps. The input engine is a separate thread. |
| Cold speaker plan selection | `A/AudioLive.c:873–954,1376–1392` (`spk_begin`, `spk_tick`) | Hold gate, speaker DMA zero, protection/MIPLAY staging, then `plan_send(&splan)`. Mic DMA lives at a separate offset. |
| OPEN / configuration / PREPARE / START | `A/AudioSpkProt.c:767–805` (`spk_plan_init`) | Map -> speaker OPEN -> MIPLAY OPEN -> stream OPEN -> V/I OPEN/START -> speaker/MIPLAY/stream PREPARE/START -> **local amplifiers on**. Request 3 omits the CPU TDM PRM request at 767. |
| Asynchronous control serialization | `A/AudioLive.c:506–550,1727–1754` (`others_busy`, `plan_send`, `capture_tick`) | One outstanding plan command; pending OPEN/START returns to the loop. Mic PCM READs bypass `others_busy`. There is no host mutex held for the remote answer. |
| Blocking local dispatch | `A/AudioLive.c:538,663–677`; `A/AudioSequence.c:40–54`; `A/AudioSpkProt.c:636,805` | `plan_send -> ar_seq_next -> st->local -> amps_on -> base.amps_on -> live_amps_on -> audio_amps_start_capped`. This call cannot return to either mic service boundary until all four starts finish. |
| Four physical amp starts | `A/AudioAmps.c:168–181`; `A/Fs19xx.c:262–285`; `A/AudioBoard.cpp:193–196` | Sequential register reads/writes and **four × `sleep_us(10000)`**, implemented by `IOSleep(10)`. Sleeps release CPU time but retain this worker's execution. Requested sleep is a lower contribution, not an upper wall-time bound. |
| Completions wait outside the FIFO | `A/AudioDsp.cpp:46,697`; `A/AudioDspLink.c:64–85`; `A/AudioLive.c:2027–2037,1618–1687` | PianoPower may still receive READ_DONE into the copy-only inbox. Only this worker validates the slot and mixes/copies stereo DMA into the mono FIFO. Receipt alone supplies no HAL PCM. `onReceive` does not wake the worker. |
| Input keeps consuming | `A/PianoAudioDevice.cpp:533–545,558–559`; `A/AudioDsp.cpp:268–278`; `A/AudioLive.c:231–262`; `A/AudioSafety.c:245–257` | Every 240 frames / 5 ms: `dspCapture -> audio_live_capture -> audio_ring_read`. Once primed, exhaustion returns fewer frames, increments both FIFO underruns and HAL missing, and writes zeros to the mapped ring. It does not set `input_fault` or re-prime. |
| Recovery and timeout | `A/AudioLive.c:1744–1754,2000`; `A/AudioSequence.c:367–383,426–430`; `A/AudioSession.h:45` | After the local action, mic tick can repost only slots whose DONE was processed. Next inbox drain copies pending PCM; normal READ delivery resumes. A tens-of-ms deficit can stay below the **250 ms** late guard and leave errors/faults at zero. |
| Speaker close is another exposure | `A/AudioSequence.c:58–65`; `A/AudioAmps.c:224–230`; `A/Fs19xx.c:234–240` | Reverse undo runs local amp-off before graph STOP/CLOSE: four × 35 ms plus I²C on the same worker. Hold also does not isolate this longer stop transition. It is separate from the reported cold-open event. |

For navigation: [worker](../../package/PianoAudio/AudioDsp.cpp),
[live state machine](../../package/PianoAudio/AudioLive.c),
[protected graph plan](../../package/PianoAudio/AudioSpkProt.c),
[sequencer](../../package/PianoAudio/AudioSequence.c),
[amp group](../../package/PianoAudio/AudioAmps.c),
[FS19xx](../../package/PianoAudio/Fs19xx.c).

### Why 1,776 frames does not identify a 37 ms stall

Let `F0` be readable mono FIFO frames at the last delivery, `C` the frames
requested by the input engine before delivery resumes, and `P` any frames
actually copied into that FIFO in between. For one continuous exhaustion
interval with no overflow or trim, missing frames are `max(0, C - F0 - P)`.
Queued READs, DSP DMA storage and already-received inbox packets do not count
as `P`. Four queued 480-frame READs provide at most 40 ms of remote lead;
they cannot refill the host FIFO during the local action. Delayed reposting
can also exhaust that remote lead; DSP continuity then remains unobserved.

`A/AudioLive.h:59–68` declares an 8192-frame capacity, 1920-frame controller
center and nominal **960-frame / 20 ms trough**. The trough is a design budget,
not an enforced minimum at every action boundary. Controller slips and poll/
consumer phase change `F0`; capacity is not guaranteed ready PCM. A 37 ms
missing total can therefore result from a longer delivery blackout after the
reserve drains. A nonmultiple of 240 is legal: `audio_ring_read` consumes the
last partial batch and counts only its deficit. Intentional single-frame
`mic_drops`/`mic_repeats` are distinct from `fifo-missing`/HAL `missing`.

The software defect is established: **unbounded local speaker transition work
shares the only capture completion-copy/repost owner, without a reserve gate
or independent capture service**. It is a sufficient cause in the model.
The retained installed summary has no per-command/action/READ_DONE timeline
or starting fill, so it does not prove the gap began during the terminal amp
action. If detailed timestamps put the gap entirely inside an earlier OPEN,
that would require another cause. The phrase "cold graph open" in a phase
summary cannot establish an OPEN opcode interval.

### Cold-open check table

`ours-OK` means an inspected source invariant or the explicitly bounded
observation; `ours-missing` means a missing protection/measurement. Neither
status asserts that firmware behavior was measured.

| Check / competing explanation | Status | Result and remaining evidence |
| --- | --- | --- |
| Installed active duplex after the transition | `ours-OK` | Existing Capture 2: +0 missing over remaining 7 s, speaker underruns 0, reported faults 0. This closes only that bounded tail. |
| FIFO shortage accounted separately from capture fault | `ours-OK` | Short FIFO reads only increment missing; the 250 ms pump guard is separate. Zero faults is compatible with this starvation path. |
| OPEN/START answer gate leaves mic PCM service available | `ours-OK` | Only control plans use `others_busy`. The graph test verifies mic completions advance during plan setup before the local action. |
| Host GPR enqueue lock released before remote round trip | `ours-OK` | `P/PianoAdsp.cpp:1002–1043,1323–1356`: enqueue mutex covers copy/count; `pumpSends` releases it before GLINK send. No round-trip host lock hold is present. |
| Amp local actions isolated from capture copy/repost | `ours-missing` | Exact call chain above; >=40 ms requested start sleeps and >=140 ms requested stop sleeps, plus bus/scheduler work. |
| FIFO reserve checked before local speaker transition | `ours-missing` | `live_amps_on`/`plan_send` inspect no input reserve and provide no capture service yield. A nominal trough does not bound this action. |
| Firmware GPR/SPF lock, TDM/DMA reconfigure or shared LPASS root pause | `unknown` | Firmware internals and clock/XRUN events are absent. VA codec DMA TX0 and secondary TDM are distinct endpoints; shared ADSP resources could still interfere. Host reproduction needs no such pause, but cannot exclude one in Capture 2. |
| Mic ring drain accounting | `ours-OK` | Ring accounts readable/short frames correctly; timer continues at 240/5 ms. Drain explains how missing is exposed, without identifying why producer delivery stopped. Existing healthy-supply FIFO tests pass. |
| `duplex-hold` bounds this amp-start stall | `ours-missing` | Values 1/3 retain the same speaker plan/local action; all three values reproduce the modeled gap. This is not a fix for host blocking. |
| Exact installed-event boundary attribution | `unknown` | Need FIFO fill + next HAL deadline, last copy/repost, amp entry/exit and OPEN/START/READ_DONE timestamps on one clock. Current `gTickMaxUs` updates only if speaker was already unmuted (`A/AudioDsp.cpp:699–703`), excluding this cold start. |

### Clean-room reproduction and conditional service bound

[duplex_cold_open_host.c](../../package/PianoAudio/tests/duplex_cold_open_host.c)
includes production `AudioLive.c` and reuses `live_host.c`'s synthetic DSP,
register and private-file fixtures. It does not copy firmware/vendor data.
The inherited bus models each transfer as **300 µs**; the new adapter lets
the independent HAL keep consuming throughout every bus operation and sleep.
The unmodified fixture's `sleep_us` just advances simulated time, which is
why its passing duplex test alone did not test continuous drain during amp
sleeps. The new test also confirms capture completions stop advancing inside
the local action while continuing during asynchronous graph setup.

| Synthetic starting condition, same real speaker plan | Result for hold 0 / 1 / 3 |
| --- | --- |
| Mic already primed, fixture's 2400-frame ready fill at amp entry | 48 bus transfers × 300 µs + four × 10 ms sleeps = **54.4 ms** worker occupancy; one 240-frame deficit; +0 over the following 7 s. |
| Explicitly select 864 ready frames at that same boundary | Same 54.4 ms action; eleven 240-frame reads consume 2640 frames, leaving **2640 − 864 = 1776 missing**, zero capture faults/late/errors/timeouts/fallbacks; +0 over the following 7 s. |
| Independent FIFO arithmetic witness: 1104 ready frames and twelve reads during a 60 ms delivery blackout | **2880 − 1104 = 1776**; healthy supply resumes for 7 s with no further missing or overrun. A different blackout/reserve pair gives the same counter. |
| Separate capture-service schedule at completion/FIFO boundary, 960 initial frames, healthy 480-frame/10 ms DSP supply | All phases of 1/5/10/15 ms service intervals pass seven seconds with zero missing/overrun/full drops, and at most four pending returns. This models the scheduling proposal; it does not implement another kernel worker. |

The selected 864-frame fill is an injected test condition, **not measured
installed fill**. The fixture eagerly delivers replies outside the local
action, rather than modeling PianoPower's 20 ms polling or all worker sleeps;
54.4 ms is a synthetic occupancy, not an installed upper bound. The 697
additional reserve/read-count combinations check the deficit equation.
The suite passes **67,617 checks** under ASan/UBSan. Matching 1,776 is a
counterexample establishing sufficiency and non-uniqueness, not a fitted
hardware timing trace.

`duplex-hold=1` moves the two LPASS votes to a first-path/last-path hold;
`3` also holds VA MCLK. It skips only the first two/three mic plan steps
(`A/AudioSequence.c:250–257,313–320`). With Mic already up under hold 0,
its own votes/MCLK already span the speaker start. A late hold request is
not applied to that run (`A/AudioLive.c:609–611`). No hold value removes
speaker TDM endpoint START, amp starts or their sleeps, and no host evidence
establishes a firmware clock-stall bound from holding these resources.

## Opt-in amplifier transitions

`piano-audio-async-amps=1` enables the stepped path at live levels 8–10.
The default `piano-audio-async-amps=0` selects the original synchronous
start and stop calls and relative worker sleep. The protection, MIPLAY,
`duplex-hold`, gain caps, PCM priming, and level 4–7 setup keep their
existing policies.

At level 10, setting the speaker to 0% enables stepped transitions for the
rest of the boot. This lets the owner service capture during speaker shutdown
and during restart when volume rises.

`AudioLive.c:amp_tick` executes one bus phase on each worker pass, after
capture reposting. The start phase programs I²S and PLL, then powers up
the muted amp and sets gain. A deadline at least 10 ms after those writes
gates temperature-sense enable. All four amps finish before speaker
priming, with the existing test, passthrough, and protected caps of 160,
231, and 243. Shutdown mutes the group first, then powers each slot down
and waits at least 35 ms before disabling its internal blocks. The
[pinned Linux contract](#pinned-linux-comparison) supplies the per-amp waits.
The driver keeps the same slot and register order as the synchronous path
and uses monotonic microsecond deadlines measured after the bus writes.

The speaker sequence owns its pending local step through completion.
Other control plans wait at `others_busy` while capture READs can still
be copied and reposted. `liveRun` anchors its wait to the iteration start
during the amplifier action, so bus work uses part of the 5 ms running
interval. Startup or teardown wall time can increase because a deadline
is serviced on a worker pass. The 5 ms target depends on bus, scheduler,
and transport service.

StopIO or a new output epoch can cancel a partial start. The reverse
sequence powers down every touched amp while the speaker graph and clock
remain up. A startup NACK takes that same undo path. A shutdown NACK
causes hardware reset before graph release. Sleep takes any outstanding
graph reply before unwinding and preserves the configured amps for rearm.
Local shutdown can progress during sleep under charger quiet. A terminal
guard-off or unsafe sleep asserts reset and discards the unfinished amp
steps. Capture, graph, and DMA ownership remain on the original worker.

The extended [duplex host test](../../package/PianoAudio/tests/duplex_cold_open_host.c)
polls the real live state machine and models a 240-frame HAL consumer and
healthy 480-frame DSP supply. Both variants start each measured action with
864 ready frames and the same consumer phase. The synchronous worker
occupancy includes 300 µs per transaction. Missing frames are counted
through the first following completion poll.

| Speaker transition with Mic primed | Synchronous worker occupancy | Stepped capture poll gap | Missing frames, synchronous → stepped |
| --- | ---: | ---: | ---: |
| Cold startup | 54.4 ms | ≤5 ms | **1,776 → 0** |
| Shutdown | 144.8 ms | ≤5 ms | **6,096 → 0** |

The test checks every bus transfer for identical order and values, all
four minimum waits for each direction, and capture reposts on each pass.
It also covers a third-slot NACK during startup and teardown, rapid
StopIO/StartIO, sleep and rearm with and without charger quiet, terminal
guard-off during shutdown, and the three gain caps. The shutdown deficit
and the selected FIFO reserve are host model inputs and results. Installed
Capture 2 measured only the cold-open deficit.

The kernel logs up to 16 `audio-amp-transition` records per boot in both
modes. Each records the selected mode, direction, result, monotonic start
and duration, maximum amp step time, minimum sampled primed Mic FIFO
fill (`-1` when unprimed), and the number of capture periods delivered
during the action. Compare these fields with `mic HAL` and `mic frames`
counters across the amp boundary. The synchronous action counts as one
step for this measurement.

### Existing host-suite coverage audit

All existing `A/tests/` host suites were inspected; the wrapper runs its 20
C/C++ suites with ASan/UBSan (plus the new suite). Two standalone C++ stress
suites are separately discovered by `scripts/ci/self-tests.py`.

| Existing suite(s) | Relevant coverage and limit |
| --- | --- |
| `audio_host.cpp`, `level_dictionary_host.cpp`, `control_host.c`, `timing_host.c` | Device role/controls, ABI, fixed ring and batching contracts; no actual HAL scheduler or amp occupancy. |
| `gpr_host.c`, `audioreach_host.c`, `dsplink_host.c` | GPR wire format, graph packets, inbox and guard behavior; no firmware execution-time or SPF lock model. |
| `sequence_host.c`, `spkprot_host.c` | Plan order, reverse undo, pump validation, protection/MIPLAY graph/clock variants and held prefixes; local success is synchronous, not a mic service deadline. |
| `fs19xx_host.c`, `amps_host.c`, `preset_host.c`, `va_host.c` | Register ordering, real requested sleeps, group safety, synthetic preset/FAT and VA/pin sequencing; no concurrent HAL during amp waits. |
| `pcm_host.c`, `tap_host.c`, `prime_host.c`, `mic_fifo_host.c` | Ring capacity, PCM/fades, tap publication, speaker ledger replay and sparse recorded mic byte/count replay; supply schedules do not reconstruct this cold-open event. |
| `session_host.c`, `live_host.c` | Full initialization, graph lifetime/fault/unwind, hold A/B, clocks and duplex; default amp sleeps advance model time without continuous consumer drain. |
| `duplex_schedule_host.c` | Real FIFO and speaker refill boundaries; wake-counter ambiguity and batch480 reserve defect, not this amp action. |
| `duplex_timing_model_host.cpp`, `audio_glink_spkprot_stress_host.cpp` | Synthetic dual engine timing, output/input transitions, transport pressure, protection, thermal/fallback/sleep cases; still synthetic firmware/clock behavior, and inherit the base amp-sleep adapter. |

Baseline required command: `python3 scripts/ci/self-tests.py --only package/PianoAudio/`
passed **3 runners, 0 failures, 20 wrapper-owned skips, 0 undiscoverable tests**.
The final run/check results are recorded at the fix-image gate below.

## Paths, clocks and period240

Playback, in data order:

```text
app -> coreaudiod / Apple IOAudio2 + VirtualAudio
    -> Speaker mapped stereo S16 ring -> piano-audio-out timed thread
    -> AudioLive stereo FIFO -> safety/DC/gain/fade -> quad S16 DMA slots
    -> GPR WRITE V2 -> stream 0x4001 -> [optional MIPLAY 0xb000019f]
    -> speaker 0xb0000002: MFC -> SP_RX -> splitter -> LOG -> TDM sink
    -> secondary TDM RX, lane 1 -> four FS19xx amplifiers

protection feedback: amplifiers -> secondary TDM TX, lane 0
    -> V/I 0xb00000d5: TDM source -> LOG -> splitter -> SP_TX
    <-> SP_RX control link (not microphone samples)
```

`A/AudioSpkProt.c:spk_open_payload`, `spk_mip_open_payload`, `spk_plan_init`
and `A/AudioSpkProt.h:SPK_SG_DEV`, `SPK_SG_VI`, `SPK_SG_MIP` define these
graphs. MIPLAY contains SYNC/SAL, loggers, MFCs, Dolby DAP, MiSound/rotation
and volume modules; it runs only inside the protection plan. In the normal
plan ordering, speaker/SP_RX and stream are opened before V/I is started;
V/I starts before speaker and stream. The header's older “opened first”
description is not the order of every supported variant. Protection request
3 selects endpoint-owned clocks, omitting the CPU PRM TDM-bit-clock request
(`SPK_VAR_ENDPOINT_CLOCK`). An unprotected fallback uses device `0x4005`
from `A/PianoAudioReach.c:ar_open_speaker_device`, not `0xb0000002`.

Capture, in data order:

```text
DMIC pins + VA pair clocks -> VA DEC0 / DEC1
    -> VA TX0 codec DMA -> mic graph 0x4008 -> capture graph 0x4003
    -> LOG / MFC / converter / encoder / RD_SHMEM -> GPR READ V2 completions
    -> shared worker: validate + stereo-to-mono + startup zeros
    -> mono FIFO -> piano-audio-in timed thread -> Mic mapped ring -> app
    -> alternatively, raw mono tap -> PianoMicNS RNNoise/FIFO -> HAL -> app
```

See `A/PianoAudioReach.c:ar_open_mic_device`, `ar_open_capture_stream`,
`ar_config_mic_device`, `ar_config_capture_stream`;
`A/AudioLive.c:capture_period`; `A/AudioTap.h:audio_tap_write`.
Legacy routing averages DEC0 and DEC1; other supported routes select DEC0.
The tap branches from the worker before input-FIFO clock slips and digital
level; it carries level/mute metadata that PianoMicNS subsequently applies.
It can keep capture alive after the raw Mic device stops
(`A/AudioLive.c:mic_wanted`).

| Geometry / clock | Source and derived budget |
| --- | --- |
| Host mapped rings | `A/AudioTiming.h:piano_audio_timing_profile`: 48 kHz, 7680 frames / 160 ms modulus and zero-timestamp period in both modes; stereo output 30720 bytes, mono input 15360 bytes. Capacity is not guaranteed producer lead. |
| `period240` | Mode 0: host engine takes 240 frames / 5 ms. Mode 1: 480 / 10 ms, latched independently at each StartIO. Neither changes HAL's 7680-frame ring modulus; neither fixes the app callback size. |
| DSP periods | `A/AudioSession.h:AUDIO_PERIOD_FRAMES`, `AUDIO_SPK_PERIOD_BYTES`, `AUDIO_MIC_PERIOD_BYTES`: always 480 frames / 10 ms; playback 4-channel S16 = 3840 bytes; capture 2-channel S16 = 1920 bytes. Two host batches normally supply one playback DSP period. |
| DSP slots / queue | Eight slots per direction, four outstanding (`AUDIO_SPK_SLOTS`, `AUDIO_MIC_SLOTS`, `A/AudioLive.h:AUDIO_LIVE_DEPTH`, `AUDIO_LIVE_MIC_DEPTH`). Storage is 80 ms per direction, but at most 40 ms is posted; completion arrival does not reveal remaining hardware lead. |
| Software FIFOs | `A/AudioLive.h`: output 4096 stereo frames / 85.33 ms, target 960 / 20 ms; input 8192 mono / 170.67 ms, center 1920 / 40 ms. Input center = 960 reserve + 240 deadband + 720 completion-batch bias. Nominal usable trough is 960 / 20 ms. |
| Published latency | `A/PianoAudioDevice.cpp:PianoAudioDevice::publish` adds engine latency 240 to transport latency: output 240 + 1920 + 960 = 3120 / 65 ms; input 240 + 480 + 1920 = 2640 / 55 ms. Safety offset 480 / 10 ms is separately published. These are software declarations, not measured acoustic latency. |
| Host / DSP clocks | `PianoAudioDevice::run` advances on mach absolute time; DSP endpoint clocks are independent and reconciled with counted single-frame drops/repeats (`A/AudioLive.c:drift_update`, `take_period`, `capture_period`). Same nominal 48 kHz and raw devices' clock domain 1 do not phase-lock ADSP and APPS. |
| DMA address separation | `A/AudioSession.h`: speaker offset `0x00000`, 30720 bytes; parameters `0x08000`–`0x0ffff`; mic `0x10000`, 15360 bytes; total slice `0x20000`. `A/AudioBoard.cpp:dmaSetup`, `publish` map write-combined and publish with a barrier. `A/AudioSpkProt.c:spk_plan_init` bounds the speaker/parameter region; capture has its own map/pump. |

The pinned board description,
`K/arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano-desktop.dts:/sound`,
uses `SECONDARY_TDM_RX_0` with four 32-bit slots and `VA_CODEC_DMA_TX_0`
with `lpass_vamacro`. Its `&lpass_vamacro` sets 2.4 MHz DMIC sampling;
its TDM backend requests the uncoupled bit clock. The speaker clock is
48000 × 4 × 32 = 6.144 MHz. `A/AudioSequence.c:VA_STEPS` requests
LPASS macro/digital-codec votes and TX-core MCLK 19.2 MHz for VA.

Speaker output and V/I share the TDM interface/clock; VA microphones use
separate LPI DMIC pins and pair clocks. Pin names containing `i2s1` do not
make the VA path an I2S microphone. Neither the active board links nor our
graph builders use SLIMbus or a SoundWire microphone endpoint. Generic
VA codec SoundWire options do not establish use by this route. LPASS roots,
PRM/ADSP execution, memory bandwidth and firmware resource management remain
shared; transient vote/clock interactions are `unknown`. The Linux DTS
explicitly lacks board speaker protection and does not establish concurrent
qualification. Its topology is externally loaded; the kernel pin alone does
not establish running Linux graph IDs or live `hw_params`.

## Startup, teardown and interference analysis

### HAL lifecycle versus cold-start silence

This driver implements an IOAudio2-compatible user-client ABI on `IOService`,
not an `IOAudioEngine` subclass. There is no audio `IOWorkLoop`, command gate
or `IOTimerEventSource` in the inspected PianoAudio implementation. There is
one timed kernel thread and one lock per physical device, plus a separate
AudioReach worker (`A/PianoAudioDevice.cpp:initRole`, `startIO`, `run`;
`A/PianoAudio.cpp:PianoAudio::thread`; `A/AudioDsp.cpp:liveRun`).

Input StartIO calls `transportSet(false, true)`, preserving existing output
intent under `gTransportLock`. `A/AudioLive.c:audio_live_running` changes output
epoch only on false-to-true output intent. Opening or closing Mic alone
neither zeros Speaker's mapped ring nor increments its epoch. Duplicate
Speaker StartIO while already running is also a no-op. Our code does not
require an output restart when input opens.

If HAL calls Speaker StopIO followed by StartIO, however,
`PianoAudioDevice::startIO` zeros that ring, resets sample time/writeEnd,
increments seed and reanchors its host clock. `audio_live_running` publishes
a new output epoch; `audio_live_tick` discards older-epoch FIFO data and clears
priming. Even if the DSP graph remains warm, output must re-prime and run
through the fade/mute state machine. A HAL restart can create a gap without
a DSP failure. A graph restart additionally repeats local amp startup,
silent DSP periods and graph commands.

`A/AudioLive.c:stream_begin`, `spk_stream_tick`, `spk_has_prefill` require
four silent returns and accepted nonzero PCM from the current epoch. Default
mode requires 2880 frames before unmute: one four-slot burst plus a 960-frame
reserve. `A/AudioSafety.c:audio_chain_restart`, `audio_chain_fade` use a
960-frame / 20 ms fade. Silence-only StartIO does not power the speakers;
PCM offered while the graph is not accepting is dropped/counted. Expected
cold-start silence is not a steady-state underrun.

Apple's current `coreaudiod`/IOA2/VirtualAudio implementation and app-specific
aggregate/VPIO route behavior are outside these sources. ABI comments and
[audio.md](audio.md) support the design, not a fresh binary trace. Registry
snapshots can miss short restarts. The decisive witness is an **unexpected
output stop/start, output seed and epoch change** around input open, paired
with audio timestamps and the acoustic envelope. Exclude sleep reanchor
(`piano_audio_devices_power`) as a separate seed-change cause. Graph-start
counters alone cannot detect a warm HAL restart.

### Thread ownership, locks and GLINK/GPR serialization

`PianoAudioDevice::run` releases its device lock before `clock_delay_until`
and reacquires it before copying PCM and calling the transport. Speaker/Mic
locks are separately allocated. `gTransportLock` serializes combined
StartIO/StopIO intent; normal `play`/`capture` do not acquire it. `gWakeLock`
guards a wake flag and condition sleep; sleeping releases the lock. There is
no evidence of a shared speaker/mic device-lock deadlock.

The shared execution owner is `A/AudioDsp.cpp:liveRun`: health read -> inbox
drain -> `audio_live_tick` -> registry work -> sleep. `audio_live_tick`
services speaker, mic, then clock hold and any stepped amp action. Running
paths return 5 ms, transitions 2 ms, both down 2000 ms. The default uses
relative sleep, so work time, scheduler delay and sleep are additive.
`onReceive` only copies a packet into the 16 × 512-byte SPSC inbox
(`A/AudioDspLink.c:audio_inbox_put`); **it does not wake this worker**.
Completion drain includes capture DMA loads, mixing, statistics and optional
tap/diagnostic copies before the next refill.

`A/AudioLive.c:others_busy`, `plan_send` permit one outstanding control command
across speaker, microphone, protection monitor and hold plans. A 2000 ms
answer deadline is asynchronous state-machine time, not a mutex held while
waiting. PCM READ/WRITE loops in `spk_stream_tick` and `capture_tick` do not
use `others_busy`; they can enqueue while a control answer is pending.
`A/AudioSequence.c:ar_seq_next` runs local actions inline. The amp callbacks
can yield with a pending step when `piano-audio-async-amps=1`.

`A/AudioDsp.cpp:sessionSend` enqueues on PianoPower's `adsp_apps` channel.
`P/PianoAdsp.cpp:piano_adsp_send_keep` holds `gClientLock` around a bounded
message copy/count update. `pumpSends` releases that mutex before GLINK send,
serving one message per channel per round; it does not prioritize speaker
refills over microphone/monitor packets within their common audio queue.
That queue has 16 messages. Other channels, remote intents, the physical TX
FIFO and the ADSP owner are shared with charger/sensor traffic. Queue refusal
causes counted retry; successful enqueue does not prove remote consumption.
No lock here spans an audio command's round trip.

`P/PianoAdsp.cpp:waitEvents`, `replyPollSlice`, `serviceGlink` poll doorbells:
20 ms steady slices, 1 ms for bounded recent control-reply waits. This differs
from the audio worker's 5 ms sleep. Sends wake the DSP owner, but there is no
demonstrated audio completion IRQ-to-worker deadline guarantee. A 20 ms poll
cadence can batch 10 ms completions; it does not prove DSP consumption stopped.
Host `in_flight` includes consumed buffers whose DONE is not yet processed.

| Shared-worker occupancy | Exact source, bound and implication |
| --- | --- |
| VA power-up while speaker plays | `A/AudioVa.c:decimator_up`, `audio_va_on` call 1 + optional 1 + 1 + 6 ms sleeps for each of two decimators: **16–18 ms requested sleeps**, plus mapping/MMIO/logging and scheduler delay. `A/AudioBoard.cpp:vaSleep` uses `IOSleep`. The suggested 16–21 ms interval is a measurement hypothesis; 21 ms is not a source-proven upper bound. |
| Amp startup while capture runs, default mode | `A/AudioAmps.c:audio_amps_start_capped` calls `A/Fs19xx.c:fs19xx_start` sequentially: four × 10 ms sleeps = at least 40 ms requested sleep plus I2C. Capture completion processing/reposting pauses during this local action. |
| Amp shutdown while capture runs, default mode | `audio_amps_off` -> `fs19xx_shutdown`: four × 35 ms = at least 140 ms requested sleep plus I2C. Speaker idle/fallback teardown can exceed input's nominal 20 ms trough and four posted READ periods. |
| Amp status/gain service | `A/AudioLive.c:spk_stream_tick`, `status_sample`; `A/AudioAmps.c:audio_amps_poll`: refill first, then one register read or one amp gain write per pass. A full group has 24 reads, now spread across passes; diagnosing a current monolithic 24-read stall would be incorrect. Default status interval is 500 ms; actual bus/stretch/service cost is unmeasured. |
| Protection/VBAT monitor | `A/AudioLive.c:mon_tick`, `live_report`; `A/AudioSpkProt.c:spk_monitor_plan`: every 2000 ms, battery registry lookup, optional DAP pregain SET, VBAT SET and live-data GET; first monitor starts immediately after stream-up. Waits are asynchronous; lookup, staging, parsing and four log lines occupy the worker. Monitor parameters do not overlap PCM. |
| Logging / health / publication | `A/AudioDsp.cpp:micHalReport`, `dspCapture`, `liveRun`; `A/AudioLive.c:audio_live_mic_report`: synchronous input-engine reports about every second under its device lock, worker reports about every second, registry updates, health lock and completion mixing. Bounds/correlation are missing. Local mutexes, global logging resources or preceding iterations can delay service. |

Four queued DSP periods provide at most 40 ms of PCM, not a 40 ms scheduling
guarantee. A 16–18 ms VA pause after refill may fit; after delayed completion
delivery with little actual lead, it may not. `A/AudioSession.h:AUDIO_LATE_MS`
is 250 ms: a shorter audible starvation can escape the safety timeout. Buffer
capacity, nominal reserve and the late-stop limit must not be conflated.

### False silence, reserve policy and late input wakes

The worker snapshots `now` **before** draining the inbox. Concurrently,
`A/AudioLive.c:audio_live_play` publishes a newer `sound_at`. With `now=1000`
and `sound_at=1001`, unsigned subtraction wraps to 4294967295 ms and can
classify valid output as idle, starting our own 20 ms fade. Capture completion
processing widens that race window. `sound_old` now uses signed age by default
(`audio_live_init`); `machdep.piano_audio_age=0` explicitly selects the old
control. Ahead stamps are harmless under the signed policy for these bounded
idle intervals. Healthy PCM counters cannot exclude a fade created after FIFO
read. Check `duplex-obs1` ahead/fades/as-silent alongside actual age policy;
do not re-propose an already present signed-age fix as missing.

`A/AudioLive.c:spk_epoch_lead`, `spk_prefill`, `take_period` distinguish the
two host batching modes. Default 240-frame mode retains pending refill burst
plus 960-frame reserve, with a minimum 2880-frame trim threshold. The
480-frame experiment retains a 2400-frame threshold and trims to 960. With
2880 frames available and four free 480-frame slots, that mode discards 1920,
fills two slots, then short-reads two: **960 missing frames / 20 ms**. Its
960-frame initial prefill is also smaller than a four-slot burst. Existing
`A/tests/duplex_schedule_host.c:main` exercises production `take_period` and
models alternative engine delays; it is a synthetic schedule, not a recorded
hardware completion trace. The live signature must include actual mode 1,
a new skip and shortages in that refill batch. Idle `timing=0` readback cannot
establish a previously started engine's latched mode.

This analysis reran the existing host model: 1,871,588 checks passed, including
mode 0 missing 0 versus mode 1 missing 960 frames in the four-slot case.
Synthetic wait-return, lock-acquisition and previous-body delays also produced
identical late-wake maxima with continuous capture PCM. This validates the
source-level counterexamples and measurement ambiguity, not hardware timing.

For batch B, `PianoAudioDevice::run` uses deadline
`D = startTime + (done+B)/48000`; it measures `W` after wait **and lock
reacquisition**. `late-periods` counts `W-D > B/48000`, not every late wake.
At period240 an 8 ms late pass counts; at period480 the same delay does not.
An overdue loop catches up one batch at a time, advancing `done` by B without
skipping frames. FIFO reserve can keep samples intact despite late input wakes;
a late mapped-ring write can still miss an app read deadline.

The current body is outside that iteration's wake measurement, but its cost
can make the next deadline late. Plain `kernel_thread_start` supplies no
explicit audio time-constraint policy here. Existing totals cannot separate
timer expiry, scheduler delay, same-device lock acquisition and previous-body
logging/copy cost. The global `piano_audio_dev_late` is checked before the wait,
shared by both engines and updated non-atomically; it is a kernel global, **not
an exported sysctl**. Use per-direction `HAL wake` stop reports, recognizing
that they provide totals/maxima rather than a per-event timeline.

### PianoMicNS processing and timestamps

`N/PianoMicNS.c:StartIO` opens/maps the read-only tap and initializes RNNoise
on the first user, under `gLock`; last-user `StopIO` reports, frees and closes
it. This can start capture even if the raw Mic engine is stopped. Startup
allocations occur outside `DoIOOperation`, but their impact on concurrent HAL
route setup is unmeasured. The plug-in has no output device or direct Speaker
stop call.

`N/MicNsCore.h:MICNS_BLOCK`, `MICNS_RESERVE` specify 480-frame / 10 ms
RNNoise blocks and 2400-frame / 50 ms reserve beyond a read. First reads
prime; underrun causes silence and re-priming. Changed tap runs, lapped readers
or excessive backlog can reanchor/trim, with counters. Processed FIFO and
sample-time output ring each hold 16384 frames / 341.33 ms. Advertised
latency is `kLatency = 2400 + 2*480 = 3360` frames / 70 ms, safety offset 0;
stream latency 0. It is a declaration, not a measured total from DMIC to app,
and should not simply be added to raw Mic's FIFO latency because the tap
bypasses that FIFO. RNNoise processing/lookahead, batching and priming
contribute startup behavior.

`N/PianoMicNS.c:GetZeroTimeStamp` derives wraps from the first StartIO host
anchor, 16384-frame zero period and mach timebase; seed increments on
first-user starts. It does not derive timestamps from READ_DONE or measured
ADSP progress. `propertyData` advertises nominal 48 kHz, stable/raw host clock
and **clock domain 0**, unlike physical Speaker/Mic's domain 1. Matching nominal
rates do not prove HAL treats them as one clock domain.
`produce`/`DoIOOperation` cache output by input sample time for repeated reads.

The core's `micns_read`, `pull`, `process_block` allocate no memory or mutex
after startup. `N/MicNsCore.c:new_state` primes a silent frame at startup;
`N/third_party/rnnoise/src/denoise.c:rnnoise_init`, `check_init` allocate recurrent
state and initialize FFT tables there, before `rnnoise_process_frame` is used
for captured frames. `pull` snapshots unread tap frames instead of chasing a
moving writer. Work remains bursty: several RNNoise blocks can execute in one HAL
callback, and `produce` can catch up more than one chunk. Each block's average
below 10 ms alone would not prove a 5 ms or other app callback deadline.
**The complete callback is not strictly free of logging:** `DoIOOperation`
calls `report` after roughly 2 seconds, then every 30 seconds; statistics/logging
run on that callback. `read-us` measures `micns_read`, excluding reporting and
other plug-in work. `gCore`/output-ring production is also shared mutable state
without a callback mutex; concurrent-client correctness depends on HAL
serialization, which this source does not establish. Cached repeated-time
reads under serialized calls do not prove arbitrary parallel callback safety.

RNNoise runs in the HAL driver service's capture callback, not the kernel
speaker engine. CPU/HAL scheduling interference is plausible; there is no
direct DSP output-lock dependency. Compare explicit raw Mic and PianoMicNS
routes in one boot, with VPIO/AGC/echo cancellation disabled. Intentional NS
tone attenuation is not transport loss. Raw-route stutter does not require
RNNoise as its cause.

## Pinned Linux comparison

| Reference at `7f8d6bedde479a01f4a05d6d0581b43c7fd20a01` | Comparison and limit |
| --- | --- |
| `K/sound/soc/qcom/qdsp6/q6apm-dai.c:q6apm_dai_open`, `q6apm_dai_prepare`, `q6apm_dai_trigger`, `event_handler` | Per-substream runtime/graph state. ALSA period/buffer steps are 480 frames; capture prequeues periods at trigger and reposts on READ_DONE; playback notifies on WRITE_DONE and queues producer periods in `q6apm_dai_ack`. This differs from our host timer plus shared-worker refill. Our period240 is a host batch, not a forbidden 240-frame DSP request. |
| `q6apm_dai_hardware_capture`, `CAPTURE_MIN_PERIOD_SIZE` in that file | Capture minimum is 6144 **bytes**, 2–8 periods, 2–4 channels, S16/S24. At stereo S16, 1536 frames is the byte floor; the 480-frame step makes 1920 frames / 40 ms the smallest aligned period. Our 1920-byte / 480-frame READ is smaller than that Linux host constraint; source alone cannot turn it into a universal firmware minimum. Live Ubuntu period selection is not established. |
| `K/sound/soc/qcom/qdsp6/q6apm.c:q6apm_write_async`, `q6apm_read`, `graph_callback` | Per-graph mutex protects fragment indices, released before asynchronous GPR send; callbacks update hardware pointer and deliver period events. Separate graphs still share the packet router. |
| `K/sound/soc/qcom/qdsp6/audioreach.c:audioreach_send_cmd_sync`, `audioreach_graph_send_cmd_sync`; `K/sound/soc/qcom/qdsp6/q6prm.c:q6prm_send_cmd_sync` | Synchronous waits up to 5 seconds under the applicable APM/PRM/graph mutex. Linux is not globally lock-free; separate command/runtime contexts do not validate our worker's occupancy budget. |
| `K/drivers/soc/qcom/apr.c:apr_callback`, `apr_rxwq`, `gpr_do_rx_callback`, `pkt_router_send_svc_pkt` | RX queues a single-thread workqueue and invokes graph callbacks outside the service-list lock; TX uses a per-service lock and `rpmsg_trysend`. Our RX callback only copies, with no immediate audio-worker wake. |
| `K/drivers/rpmsg/qcom_glink_native.c:qcom_glink_tx`, `qcom_glink_trysend` | Shared TX spinlock protects FIFO writes; blocking waits drop it. Linux also shares FIFO/intents, so sharing alone does not explain why one platform stutters. |
| `K/sound/soc/codecs/lpass-va-macro.c:va_macro_enable_dec`, `va_dmic_clk_enable`, `va_macro_runtime_resume` | Same decimator/HPF/DMIC sequencing class, including 1/1/1/6 ms waits per decimator and runtime clock management. Linux DAPM operations are not inline local actions in `apr_rxwq`; ours run on the common audio worker. |
| `K/sound/soc/codecs/fs19xx.c:fs19xx_start_work`, `fs19xx_dai_trigger`, `fs19xx_start_up`, `fs19xx_shut_down` | Per-amp mutex and delayed startup work, 10–11 ms before temperature-sense enable and 35 ms between power-down and internal-block disable. Both PianoAudio modes execute the four slots sequentially. |
| `K/arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano-desktop.dts:/sound`, `&q6apmbedai`, `&lpass_vamacro`; `K/sound/soc/qcom/sc8280xp.c:sc8280xp_tdm_hw_params` | Relevant board endpoints, TDM slot geometry and VA clocks agree. No board V/I/MIPLAY concurrent performance evidence is provided. Generic `audioreach_speaker_protection*` helpers do not prove those graphs run on this board. |

## Path & Check Matrix

`ours-OK` means the stated static invariant exists; it does **not** mean duplex
hardware acceptance. `ours-missing` identifies an absent protection/observation.
`unknown` identifies unestablished runtime duration, firmware or external
behavior. Shared ownership is explicit instead of being a fourth status.

| Stage / check | Status | Exact file/symbol evidence and remaining discriminator |
| --- | --- | --- |
| App route and HAL aggregate reconfiguration on input open/close | `unknown` | `A/PianoAudioDevice.cpp` ABI/VirtualAudio contract; `N/PianoMicNS.c:propertyData`. Need device UIDs, callbacks/seed and app timestamp/route events. |
| Independent physical device allocation, lock and ring | `ours-OK` | `A/PianoAudioDevice.cpp:PianoAudioDevice::initRole`, `piano_audio_devices_attach`. Separate Speaker/Mic buffers, threads and locks. |
| Start/stop selectors preserve other direction | `ours-OK` | `PianoAudioUserClient::externalMethod` selectors 0/10, 1/11; `transportSet`; `A/AudioLive.c:audio_live_running`. |
| Output reset witness / restart-induced re-prime | `ours-OK` | `PianoAudioDevice::startIO`, `run`; `A/AudioLive.c:audio_live_tick`, `spk_has_prefill`: seed, epoch and ledger/events exist. Need failing-window observations. |
| Raw clock declarations and ring modulus | `ours-OK` | `A/AudioTiming.h:piano_audio_timing_profile`; `PianoAudioDevice::publish`, `run`: fixed 7680 frames, mach-clock anchors, domain 1. Actual HAL domain handling remains above this stage. |
| Audio engine deadline policy | `ours-missing` | `PianoAudioDevice::startIO`, `run`: plain kernel thread and deadline wait; no explicit audio deadline reservation. |
| Engine wait/lock/body latency separation | `ours-missing` | `PianoAudioDevice::run` samples wake after lock; `HAL wake` has only totals/max. No exported per-boundary timeline. |
| HAL write lead at an audible dip | `unknown` | `PianoAudioDevice::run`; `A/AudioDsp.cpp:piano_audio_producer_trace`: `writeEnd` snapshots exist, but no continuous upstream PCM/timestamp trace here. |
| Stereo output FIFO publication | `ours-OK` | `A/AudioLive.c:audio_live_play`; `A/AudioSafety.c:audio_ring_write`, `audio_ring_read`: SPSC publication, drops/short reads counted. |
| Signed sound age by default | `ours-OK` | `A/AudioLive.c:sound_old`, `spk_active`, `audio_live_init`; `A/AudioDsp.cpp:ageControl`: old policy explicit; actual runtime choice must be read. |
| Cold/warm period240 epoch PCM and burst reserve | `ours-OK` | `A/AudioLive.c:spk_prefill`, `spk_has_prefill`, `take_period`, `spk_stream_tick`: 2880-frame arm and burst + 960 retain. |
| Equivalent reserve for optional batch480 | `ours-missing` | Same functions, gated by `spk_epoch_lead`; `A/tests/duplex_schedule_host.c:main`: four-slot trim counterexample. |
| Safety conversion, ceiling and fades | `ours-OK` | `A/AudioLive.c:fill_period`; `A/AudioSafety.c:audio_stereo_to_quad`, `audio_chain_run`, `audio_chain_fade`: intentional fades can coexist with healthy transport counts. |
| Speaker/V/I/MIPLAY topology and rollback | `ours-OK` | `A/AudioSpkProt.c:spk_open_payload`, `spk_mip_open_payload`, `spk_plan_init`; `A/AudioSequence.c:ar_seq_next`: explicit graphs, reverse undo, variant-dependent order. |
| Protection/MIPLAY active during failure | `unknown` | `A/AudioDsp.cpp:spkState`; `A/AudioLive.c:prot_choose`, `mip_choose`, `mip_report`: requests/readiness alone do not identify active graphs/fallbacks. |
| VBAT/live-data/pregain monitor isolation | `ours-OK` | `A/AudioLive.c:mon_tick`; `A/AudioSpkProt.c:spk_monitor_plan`, `spk_plan_init`: separate parameters and asynchronous answers; worker cost remains unmeasured. |
| Shared-worker worst-case occupancy bound | `ours-missing` | `A/AudioDsp.cpp:liveRun`; `A/AudioSequence.c:ar_seq_next`: synchronous VA/amp actions, logging, relative sleeps; tick max excludes inbox drain/sleep. |
| Refill-first sliced amplifier status | `ours-OK` | `A/AudioLive.c:spk_stream_tick`, `status_sample`; `A/AudioAmps.c:audio_amps_poll`: one field per pass. Bus duration is `unknown`. |
| Amp transitions yield to capture repost | `ours-OK` with opt-in | `A/AudioLive.c:amp_tick` and `A/AudioAmps.c:audio_amps_step` separate bus phases with deadlines. Default synchronous sleeps still block both pumps. |
| Control serialization separate from PCM pumps | `ours-OK` | `A/AudioLive.c:others_busy`, `plan_send`, `spk_stream_tick`, `capture_tick`: PCM independent of control-answer gate. |
| Completion inbox bounds / copy-only receive | `ours-OK` | `A/AudioDsp.cpp:onReceive`; `A/AudioDspLink.c:audio_inbox_put`, `audio_inbox_get`: 16 × 512 bytes with overflow/oversize counts. |
| Completion wake and live inbox-loss export | `ours-missing` | `onReceive` does not call `liveWake`; no steady live sysctl exports `gInbox.dropped`/`too_long`. Do not invent an inbox sysctl. |
| TX enqueue lock released before GLINK send | `ours-OK` | `P/PianoAdsp.cpp:piano_adsp_send_keep`, `pumpSends`: queue mutex around copy/count, send outside it; round-robin across channels. |
| TX FIFO / intents / owner saturation in duplex | `unknown` | `P/PianoAdsp.cpp:pumpSends`, `serviceGlink`; `P/AdspObserveKernel.h:observeGlink`, `observeAdsp`: passive snapshots conditional, no per-audio-message residence timeline. |
| Audio completion IRQ dispatch | `ours-missing` | `P/PianoAdsp.cpp:waitEvents`, `replyPollSlice`; `A/AudioDsp.cpp:onReceive`, `liveSleep`: polled path and timed worker. |
| Direction-specific DMA/map/pump geometry | `ours-OK` | `A/AudioSession.h:AUDIO_DMA_*`; `A/AudioBoard.cpp:dmaSetup`, `publish`; `A/AudioSequence.c:ar_pump_init`, `ar_pump_init_capture`: disjoint slots, four in flight. |
| Buffer ownership / READ_DONE integrity | `ours-OK` | `A/AudioSequence.c:ar_pump_done`; `A/PianoAudioReach.c:ar_parse`; `A/AudioLive.c:audio_live_receive`: token, handle, origin, address/range and alignment checks before copy/reuse. |
| Firmware DMA underrun, cache visibility, graph budget | `unknown` | `A/AudioBoard.cpp:publish`; `A/AudioLive.c:fill_period`, `capture_period`; `K/sound/soc/qcom/qdsp6/q6apm.c:graph_callback`. Host DONE/timeout counts are not a hardware XRUN counter. |
| VA route, votes, prepare/on/start order | `ours-OK` | `A/AudioSequence.c:VA_STEPS`, `kMicLive`; `A/AudioVa.c:audio_va_on`; `A/AudioBoard.cpp:vaMic`: configure between graph prepares and starts. |
| VA startup isolated from running speaker | `ours-missing` | `A/AudioVa.c:decimator_up`; `A/AudioBoard.cpp:vaSleep`: 16–18 ms requested sleep on shared worker. |
| TDM vs DMIC wiring / external bus distinction | `ours-OK` | `A/AudioSpkProt.h:SPK_LANE_RX`, `SPK_LANE_VI`; `A/AudioVa.c:audio_va_pins`; pinned board DTS `/sound`: VA is not the V/I TDM source. |
| Shared LPASS root/vote transient and DSP load | `unknown` | `A/AudioSequence.c:VA_STEPS`; `A/AudioLive.c:hold_gate`, `hold_tick`; pinned VA codec/runtime PM. Hold switch is a later hypothesis test, not proof. |
| Mic mix, settle and FIFO reserve | `ours-OK` | `A/AudioLive.c:capture_period`, `audio_live_capture`; `A/AudioLive.h:AUDIO_LIVE_MIC_TARGET`: first 100 ms zeros, fixed center/trough, missing/overrun counts. |
| Mic digital gain/mute and HAL delivery | `ours-OK` | `A/AudioLive.c:audio_live_capture`; `A/AudioCapture.h:AudioCaptureHal`; `A/AudioDsp.cpp:micHalReport`: requested/delivered/startup/missing/unavailable accounting, mute separate. |
| Tap lifetime / metadata / raw route distinction | `ours-OK` | `A/PianoAudioTap.cpp:PianoMicTapUserClient::start`, `release_hold`; `A/AudioTap.h:audio_tap_write`, `audio_tap_read`; `A/AudioLive.c:mic_wanted`. Other tap users can retain capture after app close. |
| NS block FIFO and bounded snapshot processing | `ours-OK` | `N/MicNsCore.c:micns_read`, `pull`, `process_block`; `N/MicNsCore.h:MICNS_*`: no per-read allocation/lock, bounded snapshot, startup/missing/slips counted. |
| Entire NS callback free of logging | `ours-missing` | `N/PianoMicNS.c:DoIOOperation`, `report`: audio-callback report/log; core timing excludes it. |
| NS timestamps and cached sample-time reads | `ours-OK` | `N/PianoMicNS.c:GetZeroTimeStamp`, `produce`, `DoIOOperation`, `propertyData`: host-derived 16384-frame anchors, 70 ms latency, domain 0. |
| NS worst-case callback time / HAL serialization | `unknown` | Same functions and shared `gCore`/`gRing`; StartIO/StopIO use `gLock`, IO callback does not. Need route/client-count and deadline evidence. |
| Failure/quiet/sleep lifecycle | `ours-OK` | `A/AudioDspLink.c:adg_observe`; `A/AudioLive.c:stream_fault`, `mic_fault`, `go_off`, `audio_live_sleep`; `A/PianoAudioDevice.cpp:piano_audio_devices_power`: explicit guard stops/reanchor confounders. |
| Longer acoustic duplex and coded continuity | `unknown` | Installed Capture 2 establishes seven clean seconds after its cold-open deficit; a coded 60-second continuity run and reciprocal transitions remain future work. |

## One-boot RAM measurement protocol

Future work only. Use one already-qualified RAM image with known source/KC
and plug-in provenance; do not change the installed image. Keep its observed
timing, age, gain, ceiling, protection, MIPLAY, clock-hold, volume and mic hardware
route constant throughout the primary comparison. Do not enable old age or
batch480 merely to reproduce their known defects.

### Read-only preflight and capture limits

Use an already unlocked, authorized desktop and existing microphone permission.
No TCC seeding, daemon restart, `sysctl -w`, register poke, firmware GET,
silent protection probe or new debug switch belongs to this protocol. Preserve
raw logs/WAVs in an untracked session directory named by `$session_dir`, with
restricted access. Publish only sanitized counters and synthetic summaries;
do not copy full registry, boot arguments, identifiers or calibration into
tracked files.

The session has a **240-second wall-clock cap**, two raw input-open transitions
(one with continuous output, one with output stopped), and one optional NS
comparison. Read sysctls at phase boundaries and 1 Hz during active phases,
at most 240 snapshot sets. Read the ledger at that cadence and promptly at a
reported dip; cap extra event reads at eight. Take filtered registry snapshots
at phase boundaries, not every 5 ms. Stop on transport fatal/guard-off, amp
fault, unexpected mute/fallback, clipping or route change; preserve the
preceding window. No retries extend the cap. Record observer overhead.
The future runner must enforce the deadline and cap each console/log stream
at 32 MiB, snapshot output at 64 MiB and each PCM recording at 128 MiB.
Reaching a cap stops that observer and makes its coverage incomplete; it
cannot be graded as zero events. Use the existing authorized root observer
for root-only exports; permission errors mean unavailable, not zero.

Exact read-only commands for the future operator in the test boot:

```sh
/usr/bin/sw_vers
/usr/sbin/sysctl kern.boottime kern.osrelease
/usr/sbin/sysctl machdep.piano_audio_timing machdep.piano_audio_age \
  machdep.piano_audio_duplex_hold machdep.piano_audio_spk \
  machdep.piano_audio_miplay machdep.piano_audio_gain
/usr/sbin/sysctl machdep.piano_audio_spk_state \
  machdep.piano_audio_mic_route machdep.piano_audio_mic_route_state
/usr/sbin/sysctl machdep.piano_audio_ledger
/usr/sbin/ioreg -r -c PianoAudioDevice -l -w 0
/usr/sbin/ioreg -r -c PianoAudio -l -w 0
/usr/sbin/sysctl machdep.piano_glink_fifo machdep.piano_glink_owner \
  machdep.piano_smem_state
```

Read RAM boot provenance from its build/launch receipt and console. If
boot-argument confirmation is needed, read `kern.piano_bootargs` (fallback
`kern.bootargs`) into the untracked record only. ENOENT means **observer absent**,
not zero. `P/PianoAdsp.cpp:piano_adsp_start` registers passive GLINK/SMEM
observers only in existing sensor level-4 mode. Do not change that mode for
this session. Missing exports keep transport attribution unknown.
`machdep.piano_audio_spk_live` is optional when already supported; its status
does not substitute for the primary state/counter snapshots.

For `PianoAudioDevice`, retain only `device UID`, `is running`, `clock domain`,
`sample rate`, `io buffer frame size`, latency/safety offsets,
`piano-audio-transport`, `piano-audio-timing-contract`,
`piano-audio-ring-contract`, `piano-audio-volume`, `piano-audio-mute`,
`piano-audio-input-level`, `piano-audio-input-mute` when present. For
`PianoAudio`, retain `piano-audio-live` and relevant audio contract/state fields.
Obtain HAL selected device UID, rate, callback frame count, running state,
clock domain, latency, safety and timestamp seed through the test client's
read-only CoreAudio property/timestamp calls; ioreg does not show virtual
PianoMicNS. Record the actual `HAL ring` mode at each StartIO.

Capture the existing kernel console and a bounded unified-log stream from
before first StartIO through final drain. Start this observer, interrupting
it at the session deadline:

```sh
/usr/bin/log stream --style compact --level info --predicate \
  '(process == "kernel" AND (eventMessage CONTAINS "PianoAudio:" OR eventMessage CONTAINS "PianoPower:")) OR process == "coreaudiod" OR process == "audiomxd" OR subsystem == "com.unixnu.piano.micns"'
```

Retain the existing kernel-console source if IOLog is absent from unified
logging; an empty stream cannot prove no driver event. Do not enable extra
logging preferences. Use monotonic mach time plus `mach_timebase_info` in the
client; record mach/UTC pairs per phase for console correlation. For external
audio, cross-correlate a synthetic onset marker and periodic known signal
to estimate offset **and clock drift**. Matching file start times alone is
insufficient.

| Observable, exact producer | Required fields / interpretation |
| --- | --- |
| `A/PianoAudioDevice.cpp:startIO`, `run` | `HAL ring: output/input` mode, ring, period, seed; `HAL ring read` periods/sound/frames/write-end; `mic HAL stop`; per-direction `HAL wake` late-periods/max-us. Pair stop reports to starts. Do not invent sysctls for `piano_audio_dev_*` globals. |
| `A/AudioDsp.cpp:dspRunning`, `A/AudioLive.c:amp_trace_end` | `IO window start: warm`; `IO window stop`: sound, underruns, skips, fifo-dropped, polls, tick-max-us, slice-tick-max-us. Tick max excludes inbox drain/health/sleep. The bounded `audio-amp-transition` records cover cold on and off in both modes. |
| `A/AudioLive.c:dx_report` | `duplex-obs1`: elapsed ms, refill/Mic-up ticks, minimum host in-flight depth, depth-0/≤1 ticks, largest WRITE-send gap, queue-full delta, signed/OLD policy, ahead stamps, fades and fades-as-silent. Depth 0 is a host observation, not a DSP XRUN event. |
| `A/AudioDsp.cpp:ledgerRead`; `A/AudioLedger.h` | Keep header `written`, `overwritten`, `capacity=128` and all CSV columns. Events: 1 refill anomaly, 2 start, 3 stop, 4 park, 5 rearm, 6 prime, 7 initial lead. Fields: `ms`, epoch, mode, want_out, fill_before/after, want/got/missing, producer_ms/frames/late_us, sent/returned/inflight/done_batch, monitor_start/end/field, skips/drops/repeats/slip, hal_sample/host/writeEnd, missing_total, boundary_ms, sleep_gen, state, U. |
| Ledger caveats | It records anomalies/boundaries, not every healthy refill. Sequence gaps/overwrite or EAGAIN make reconstruction incomplete; permit one immediate retry, otherwise mark unavailable. A Start row can contain the previous epoch snapshot before worker epoch assignment; align with following rows/HAL seed. `producer_late_us=4294967295` means concurrent/unavailable context. `hal_host` is mach ticks; other event times are milliseconds. Monitor fields describe amp-status slices, not protection GET duration. |
| `A/AudioDsp.cpp:spkState`; `A/AudioLive.c:spk_begin`, `stream_fault`, `mon_tick`, `mip_report` | Protection/MIPLAY request/ready/active/failed/starts/fallbacks; live-reads, vbat-sends, preg-updates; graph/amp start, STOPPED/refusal/timeout/quiet/fallback. Ready at idle does not mean active. |
| `A/AudioDsp.cpp:micHalReport`; `A/AudioLive.c:audio_live_mic_report` | Per-HAL run requested/delivered/startup/missing/unavailable/muted/mute-nonzero/fault, PCM stats; per-DSP run sent/returned/flight/errors/late/status, bytes/min/max/offsets/short/zero/align/origin/range; settle/full/active-full/idle-tail/FIFO-missing/overrun/drop/repeat/fill/primed/drift target. HAL and DSP runs have different lifetimes. |
| `N/PianoMicNS.c:report`, `StartIO`, `StopIO`, `tapOpen` | users/client/start result, tap opens/run/written; reads/delivered/startup/missing/muted/blocks/drops/repeats/anchors/runs/lapped/excess/fill; rnnoise-us and read-us averages/maxima, CPU/cycles. Report-time correlation alone is not causation. |
| `P/AdspObserveKernel.h:observeAdsp`, `observeGlink`; `P/AdspObserve.h:owner` | Keep owner_consistent/status/truncated, FIFO pending/indices, broken/tx_blocked/RX/TX messages, return debt/retry, channel intent availability/fill; poll_calls/recv_reads/recv_nonempty/clear_calls/send_calls/times; fatal_reports/link_generation. Do not infer unexported remote-mask/ACK or software enqueue depth from intent fill. |
| `P/PianoAdsp.cpp:replyPollSlice`, `timed`, `serviceGlink` | Existing pending-reply 1 ms median/max/pending/expired, deferred/retired GLINK returns and slow-client-callback lines. Sensor boundary traces are not audio per-packet timelines. |

### Synthetic dual-tone and coded-microphone schedule

Use a pre-generated 48 kHz source with phase-continuous 997 Hz and 1499 Hz
components. Scale their **combined worst-case peak to −36 dBFS** (each
equal-amplitude component at most approximately −42.03 dBFS), with 20 ms
start/end ramps. Keep the established comfortable speaker volume and all
protection limits unchanged. Continuous app playback maintains a stable output
route; it does not invoke the driver's bounded internal test-tone facility.

Feed an independent external emitter into the tablet mic: a 2303 Hz carrier
phase-coded by repeated Barker-13 `+++++--++-+-+`, 20 ms per chip, 40 ms guard
between 260 ms codewords. Use synthetic sound only, fixed positions and a
quiet reference. Calibrate beforehand so recorded peaks remain below −6 dBFS
with zero clipped samples; emitter digital dBFS does not predict microphone
gain. An external recorder continuously captures the tablet speakers, including
the instant input opens. Band-separate dual tones and mic code offline.

The test client must keep output rendering continuous while explicitly opening
and closing input, recording sample/host timestamps, actual callback lengths,
device/route changes, input/output start/stop receipts, seed changes and
callback discontinuities in preallocated memory. Save traces after phases;
do not log/allocate on each audio callback. This is a client requirement, not
a claim that an existing helper implements the full experiment. Use the
calibrated AVFoundation raw route for principal reproduction; an existing HAL
recorder may provide a separately labelled raw-HAL comparison within the cap.
Keep VPIO/AGC/AEC disabled in the primary run.

| Session seconds, maximum | Operation / discriminator |
| --- | --- |
| 0–10 | Passive preflight, external recorder already running; confirm observers, image, UIDs and quiet control. |
| 10–20 | Start dual-tone output only; wait past cold prime/fade. Establish external envelope baseline. |
| 20–82 | Open **raw Mic** while output continues; allow 2 seconds for startup, then require 60 settled seconds with external code, testing recurring dips and multiple 2-second monitor cycles. |
| 82–92 | Close raw input with output continuing; observe immediate HAL behavior and delayed mic release/vote changes. |
| 92–98 | Stop output, drain both paths for 6 seconds; verify no tap user remains before interpreting a later cold start. |
| 98–108 | Open raw input alone with coded stimulus; establish settled capture/code timing. |
| 108–120 | Start output while input remains open; test reciprocal amp-start exposure. |
| 120–126 | Stop output, keep raw input; observe fade, amp shutdown and capture continuity. |
| 126–132 | Close input and let both paths release. |
| 132–142 | Optional: restart output only after release. |
| 142–204 | Optional: open **PianoMicNS** explicitly with output active; allow 2 seconds to settle, then compare 60 seconds against raw. Do not switch system default or add VPIO. If unavailable, skip and retain NS status unknown. |
| 204–220 | Close NS, retain output 10 seconds, then stop/drain 6; final snapshots. End by 240 seconds including overhead. |

The 20-second raw-open and 142-second NS-open boundaries test input joining
continuous output; reverse order starts input while output is stopped. If
preparation overruns, shorten/omit the optional phase; do not silently shorten
raw steady capture below 60 seconds and still claim that gate passed. If raw
startup exceeds 2 seconds, extend that phase within the cap by reducing the
optional comparison, or mark the steady gate incomplete.

Fit playback components independently in 5 ms windows; compare envelopes
against output-only baseline and inspect dip depth and phase continuity. Flag
a ≥6 dB envelope loss lasting ≥5 ms outside scheduled ramps as a candidate,
then inspect raw waveforms. This threshold defines the experiment, not universal
audibility or a firmware-XRUN rule. Cross-correlate successive mic codewords
in 10 ms steps, refine at sample resolution, fit a clock-drift line and retain
lost/repeated-codeword or sudden lag-step events. Account for deliberate
single-frame slips separately from missing blocks. Do not grade RNNoise tone
attenuation/code rejection as PCM loss; its primary comparison is callback
timing/timestamps/counters against raw.

Exclude graph startup's first 100 ms mic zeros, FIFO/NS priming and intentional
speaker ramps from **steady** loss grades, but report actual durations and
any output dip at input open. Do not discard the transition under test.
Raw HAL accounting should satisfy
`requested = delivered + startup + missing + unavailable`, with muted frames
a subset of delivered. Require zero post-prime missing/active-full/overrun,
zero wire errors/new faults/fallbacks and no unexpected output restart; late
host wakes and intentional clock slips get separate totals. No dips in a
bounded run closes only that observed window.

### Same-boot classification and limits

| Synchronized signature | Classification / next decision |
| --- | --- |
| Unexpected output StopIO/StartIO, seed/epoch reset and re-prime after input open, aligned with acoustic gap | HAL/route restart established at driver boundary; attribute caller to coreaudiod/app only with matching receipts. Warm DSP graph does not exclude it. |
| No restart; ahead stamps + old age + fades-as-silent, supplied PCM intact | Existing unsigned-age path implicated. Check deployment/selection of already implemented signed policy. |
| Actual batch480 + new >2400-to-960 trim + four-slot burst + 960 missing | Conditional software reserve defect associated with this window. Does not apply to confirmed period240. |
| Stable epoch; producer late/write lead worsens before FIFO short reads; worker/transport otherwise supplied | Host/HAL production starvation candidate. Input late-wake totals cannot locate output producer delay. |
| Stable producer/FIFO supply; long WRITE gap/low depth and tick/slice cost near VA/amp/monitor event | Common-worker service exposure implicated. Tick max excludes some boundaries; correlation is not a measured device-lock hold. |
| Queue-full with GLINK pending/intents/debt/tx_blocked or owner progress stalls | Transport queue/owner pressure candidate. Separate enqueue retry from publish; snapshots do not time each command. |
| Timely supplied PCM, stable seeds, no software fade/fallback, acoustic dip persists | Downstream DSP/protection/MIPLAY/TDM/clock behavior remains `unknown`. No exported firmware XRUN counter identifies it; healthy WRITE_DONE is insufficient. |
| Raw clean; NS misses deadlines or re-primes with elevated read/block cost | HAL plug-in processing/scheduling candidate. Include report cost/client concurrency; low average CPU does not close worst-case timing. |
| Only input late-period counts rise; code/PCM continuous | Scheduling observation, not demonstrated capture loss. Enlarging batch changes the threshold without establishing a fix. |

This protocol distinguishes restarts, observed software shortages and
transition/transport correlations in **one boot**. It cannot guarantee a unique
root cause from counters without per-event timestamps. If same-boot evidence
is ambiguous, preserve `unknown`; do not infer DSP underrun from queue depth
or workloop contention from a late input wake.

The amp transition records supply local action boundaries for the RAM A/B.
Remaining discriminators include engine wait/lock/body timestamps, worker
drain and capture repost timestamps, VA action boundaries, audio
enqueue-to-GLINK-publish/DONE latency, and firmware underrun/clock events
with a defined timebase. Existing authorized scheduler traces may distinguish
timer expiry, runnable delay and lock holders.

## Fix-image gate

```text
Status: HOLD for attended tablet A/B qualification.
Default: piano-audio-async-amps=0. Protection, MIPLAY and duplex-hold defaults
         stay as before.
Evidence: installed inst-y12q-obs6 Capture 2 has one 1776-frame deficit, then seven
          seconds with +0 missing and zero reported faults. Host A/B with
          async-amps=1 gives 1776 -> 0 frames on cold open and 6096 -> 0 on close.
Required: separately schedule RAM work and run the same protocol in two boots
          with identical settings except piano-audio-async-amps=0 versus =1.
          Align amp records, graph replies, READ_DONE copy/repost, FIFO fill and
          input deadlines. Validate both cold start orders, speaker stop with
          Mic retained, warm reuse, sleep/teardown and >=60 s steady coded duplex.
Unknowns: installed initial FIFO fill, transport/scheduler timing, firmware
          GPR/SPF serialization and TDM/VA clock/XRUN behavior.
Deployment: none. Installed v13.1y12u daily audio behavior remains unchanged.
Push: never in this task; OWNER-1037 hold until 2026-11-30 10:37 SGT.
```

Host and compile validation for the stepped implementation

| Required check | Result |
| --- | --- |
| `python3 scripts/ci/self-tests.py --only package/PianoAudio/tests/` | PASS: 3 runners, 0 failed, 21 wrapper-owned skips, 0 C/C++ tests without a build line. |
| Direct Clang build and run with `-fsanitize=address,undefined` | PASS: `duplex_cold_open_host` completed 81,794 checks. |
| `tooling/k27/build-native-piano-audio.sh` | PASS: 25 objects, verified as arm64e for the changed driver sources. Compile-only with private calibration omitted. |
| `python3 scripts/ci/test-doc-links.py` | PASS: 0 errors. |
| `python3 scripts/ci/privacy-scan.py` | PASS: 0 hits, 0 refused files. |
| `git diff --check` | PASS. |

The source change is ready for host-based review. The fix image remains
**HOLD** for the separately scheduled RAM A/B.
