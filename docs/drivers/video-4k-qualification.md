# 4K VideoToolbox qualification

## Daily images

Video8 seeds `machdep.piano_video_wide_decode` from `piano-video-wide-decode` with a compiled default of 1 on this test image. Root can select 0 or 1 for new sessions. Admission also checks the physical reservation, codec and client. Wide AVC and HEVC streams with unknown coded rate use the measured-cadence guard, and WebKit keeps its narrow AVC envelope.


Run the same protocol on the 16 GB and 24 GB units. Record a result per codec, rate, browser, unit and output mode. A passing short fixture qualifies its pixels. A daily-use claim also requires continuous presentation, bounded memory use and recovery after sleep.

## Boot reservation

The level-6 driver requests the 684 MiB arena by default. The extra-RAM allocator takes eligible, self-tested slabs from the per-boot ADT handoff and requests the remainder from XNU. Record the image and boot identity, the full merged arguments from `kern.piano_bootargs`, and these read-only snapshots before opening a player.

```sh
sysctl machdep.piano_video_direct_state machdep.piano_video_vt_state
sudo sysctl machdep.piano_extra_ram_video machdep.piano_gpu_pt
vm_stat
```

Read `wide-boot`, `failed-alias-page` (4 KiB page index), `tested-region0-mib`, `held-mib`, `held-region0-mib`, `held-xnu-mib` and `wide` from the direct-state report. Compare the boot console's stage-3 ownership records and allocation line. A full pass reads `wide-boot passed`, `held-mib 684`, `wide 1`. The two source counts sum to 684. Full region0 costs 342 two-MiB slabs (274 MiB modem, 256 MiB CMA, 154 MiB DXE). The earlier passing mix used 274 MiB region0 and 410 MiB XNU. With no extra slabs the arena alone costs 684 MiB XNU.

Both image ADTs request 13,308 MiB. The GPU's 10,240 MiB cap limits mapped bytes and includes the 1,536 MiB render-server reserve. If GPU mappings were all distinct XNU pages at the cap, 3,068, 2,658 or 2,384 MiB would remain in those three scenarios before the OS, Iris metadata, page tables and other consumers. Measure actual VM pressure, wired memory and imported IOSurfaces. Iris accounts for its own wired backing independently of the GPU cap.

With `wide 0`, record the failed check and source counts, confirm 1080p fallback, and stop the wide trial. `dma-alloc` includes descriptor, prepare and map failures (see the associated boot diagnostics). `uc-table`, `arena-table`, `seam-loan`, `alias-translation` and `alias-pattern` identify the validation step. Preserve the guard pages, independent alias check, scrub, loan checks and quarantine. Repair the observed stage and replay the exact ADT backing on the next image. The AVC and direct-mode sysctls apply to new sessions only. Both require a held arena for 4K.

## Proposed daily policy and host gate

Use one compiled policy for both units after both pass. Use the existing ADT handoff for slab ownership and overlap exclusions. If an XNU supplement lacks a passing pressure trial, retain narrow admission for that backing mix until qualified. A failed wide allocation or validation must release staged ownership before the 256 MiB retry. If both fail, publish no native decoders. Keep the exclusive lease and client-specific inventory. The current encoder also consults the wide predicate. Its advertised limits need an independent qualification decision.

Start with a single progressive, unprotected 4:2:0 stream at up to 60 pictures/s. Proposed maxima are 8-bit AVC Baseline/Main/High up to 4096×2160 and level 5.2 (within the level's frame, macroblock/s and DPB limits), and HEVC Main/Main10 up to 3840×2160 and level 5.1 (level_idc 153, within the level's luma-sample/s and DPB limits). For a separate opt-in trial, set `machdep.piano_video_hevc_l61=1` to admit HEVC levels 5.2–6.1 at the same geometry, DPB, AU and measured request-rate limits. Native 4K VP9 and AV1 remain outside this proposed release.

Capture the actual start-format descriptors and request cadence for each client. AVC fixed-frame VUI and HEVC timing with an established ticks-per-picture can supply a coded rate at start. Conflicting clocks fail at start. Under the default policy, wide AVC and HEVC with a known coded rate above 60 are refused at start, and unknown rates use the live cadence guard. Opt-in HEVC levels 5.2–6.1 use arrival timing to enforce the 60 requests/s budget, allowing a slow-motion client to retain a faster declared rate.

Use the same policy for inventory/capabilities, format admission, compatibility on a running session, and native prepare/submit. Keep a running session's client policy when revalidating. Return UnsupportedDataFormat at start or `can=0` for an incompatible format change. Add per-codec admitted, delivered and declined counts by reason, plus last codec, coded size, profile, level, rate numerator/denominator and timing source. Keep format errors, busy leases and reservation failures separate.

| Host input | Required result before promotion |
| --- | --- |
| Legacy 1080p AVC and HEVC | Preserve the existing narrow results with wide held, disabled or failed. |
| UHD AVC L5.1 at 30, L5.2 at 60000/1001 and 60, plus HEVC Main/Main10 L5 at 30, L5.1 at 60000/1001 and 60 | Admit only with valid timing, client eligibility, legal level workload and the full tested backing. Check both dimensions, crop and P010/NV12. |
| HEVC Main/Main10 L5.2, L6.0 and L6.1 at 4K, including 240 fps declared and 60 requests/s | Admit under the default policy with a held reservation. Verify level and native open/prepare. With the switch off, verify the original level/rate refusal. |
| HEVC L6.2, oversize L6.1, conflicting timing, excessive DPB, unsupported profile, and 60001/1000, 120 or 240 coded fps at HEVC L5.1 | Check the refusal reason, unchanged native open/prepare counts and successful subsequent 1080p open. |
| HEVC L6.1 at 79 requests/s and 240 fps timestamps, then above the Iris budget | Verify hardware output at 79/s, ordered backpressure above the budget, a flat `declined-rate-measured` counter and a successful reopen on the same connection. |
| 342, 137, partial and zero available slabs, slab overlaps, duplicate pages, and injected allocation, prepare, map, alias and narrow-retry failure | Check per-owner bytes, release of taken slabs/descriptors, and held width of 684, 256 or zero. No PAS/HFI activity during a decline. |

## Attended playback on each unit

1. On the diagnostic image, collect the boot snapshot above. If an existing image already reports `wide 1`, known in-envelope controls can run on that boot without a RAM boot. A boot reporting `wide 0` needs the instrumented image. Use only the bounded clips until the proposed rate guard is present.
2. Record codec, profile, level, pixel format, coded/active dimensions, cadence and largest AU for each local sample. Use the owned UHD AVC L5.1, DCI AVC L5.2 and UHD HEVC Main10 golden fixtures for cold open and two resident reopens. Compare every active-plane hash and both ends of each loop. Add Main8/10 and AVC at 30 and 60, including a clip with a second IDR above 1 MiB that fits the 4 MiB wire message. Exercise pause, seek, resize and recreate. Run 2160p VP9 profile 0 and AV1 Main8 as fallback controls. Use the short L6.1/240 fixture to check start refusal with the switch off and paced hardware decode when requests exceed the budget with the default policy.
3. In unmodified Chrome and Safari, play the same identified sources in one foreground tab at normal speed. Include the actual demo URL and capture the selected 2160p representation, codec, decoded/presented/dropped frames and wall time. Record the browser media diagnostics or a process sample alongside the matching Iris session, hardware output and close. WebKit's in-process route advertises narrow AVC and withholds HEVC. For a fallback, record the actual software decoder or browser unsupported result. A VT label or a 2160p setting alone cannot establish Iris attribution.
4. Loop each proposed daily 4K codec/rate for 30 minutes per unit, including the chosen browser demo. Take before/after counter deltas with no competing stream. Sample presentation and native deliveries every minute, plus CPU, thermal state, VM pressure, swap/pageouts, GPU mappings/refusals, pending surfaces, leases and faults. Run a copy control (direct mode 0). For P010/60, test mode 1 on a fresh session, check the direct-picture counter increases, verify pixels and restore the saved mode afterward. The observed 20–35 ms P010 copy already exceeds the 16.67 ms frame period.
5. During playback, sleep and wake three times, including one sleep with output in flight. Check resumed motion/AV sync, end and reopen the stream, and replay the golden hashes. Under a separate bounded foreground memory load, step up to warning pressure, hold briefly and release. Recheck VM/GPU trends, balanced surface ownership, the boot pool balance and a subsequent 1080p/4K open. The boot reservation persists after close.
6. Proposed pass thresholds are all golden hashes correct, at least 99% of scheduled frames presented over active playback, no stall over one second, stable AV sync, and no new decode, GPU or VM failure. Exclude deliberate pauses, sleeps and network stalls from active time. Repeat a network-limited demo locally. Stop at the first reset, panic, watchdog, SMMU/TLB fault, quarantine, STOP/CLOSE timeout, surface leak, corruption, thermal-critical or critical-memory event, or OS/browser restart. Stop a failing rate if presentation misses the threshold or pressure keeps rising after release. Preserve the last snapshot and compare against the same workload on the baseline image before any default promotion.
