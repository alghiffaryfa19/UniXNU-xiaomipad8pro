# Iris E1 720p/1080p scaling and VideoToolbox E2 contract analysis

The 2026-11-27 audit used the macOS 27.3 arm64e cache and Linux Iris
**K = `yzddmr6/linux-sm8750-piano b5100d5f2e0bb80e1191d521a48596674608eb3d`**.
The 2026-11-28 host follow-up audits the opt-in encoder peer on branch
`codex/b10-vt-encode-e2-prep` (base `c3a91ae3`, including AVC peer
`d35a2707` and HEVC merge `eabc45dd`). The 27.3 wire evidence below comes
from the prior cache inspection. This follow-up used the source, scripted
host tests, and the installed macOS 27.2.1 CoreMedia framework.

**Decision: E1 H.264 hardware encode passed at 480p and 1080p30. E2
`VTCompressionSession` encoding remains HOLD.** The opt-in AVC and HEVC
paths have host evidence for publication, admission, sample framing and
teardown. Stock 27.3 interoperability, IOSurface producer synchronization,
and live Iris streaming still require verification. Daily settings are
`piano-video-enc=0`, `piano-video-vt-enc=0` and `encs=0`.

The owner reports `v131y12u-e1fix1`: **105/0, rc=0**, E1 640×480 AVC **10/10**,
PSNR-Y **min 51.2 / average 51.6 dB**, **314 ms**, **22,439 bytes**, zero
errors/quarantine, followed by **13/13 AVC decode** with `video-v6 --qualify`
using the resident core on the same boot. This is supplied hardware evidence,
not a run reproduced by this analysis. It establishes the 640×480 session and
resident-core reuse; it does not establish larger-size performance, 60 fps,
IOSurface encode input, or VT compressed output.

The subsequently recorded `v131y12u-e1-1080p` passed **113/0, rc=0** at
1920×1080@30, ten EBD/FBD, **88,882 bytes / 358 ms**, High / level 50,
software decode **10/10**, PSNR-Y **min 41.0 / average 44.3 dB**, followed by
**13/13 AVC decode** on the resident core. The guarded allocation was
56,180,736 bytes in the 256 MiB XNU arena, with zero quarantine/watchdog/faults
and `encs=0`. These are [existing recorded results](../results-2026-11-27.md#v131y12u-e1-1080p-2026-11-27),
not observations made here. They supersede this document's earlier 1080p
qualification HOLD. Sustained throughput, 720p hardware qualification, 60 fps
and real IOSurface/VT output remain unqualified.

## Evidence and status vocabulary

- **`ours-OK`** applies to the stated scope: binary evidence, a production
  primitive, the host model, or an explicitly qualified hardware case.
- **`ours-missing`**: an identified requirement has no implementation in the
  inspected path. An intentional empty encoder inventory is correct containment,
  but an advertised E2 encoder is still missing.
- **`unknown`**: evidence does not establish the fact, or a remaining binary
  layout/behavior needs a host experiment. Unknowns are not permission to infer
  an ABI from decoder names or publish encoder support.

Native sources: [geometry, sizing and properties](../../package/PianoVideo/VideoEncode.h),
[HFI transaction](../../package/PianoVideo/VideoEncodeSession.h),
[guarded layout](../../package/PianoVideo/VideoBuffers.h),
[RAM worker](../../package/PianoVideo/PianoVideo.cpp),
[VT host](../../package/PianoVideo/vt/PianoVideoVTHost.cpp),
[VT user client](../../package/PianoVideo/vt/PianoVideoVTParavirt.cpp),
[wire helpers](../../package/PianoVideo/vt/PianoVideoVTWire.h) and
[bounded decoder contract](../../package/PianoVideo/vt/PianoVideoVTContract.h).
The actual VT host path includes the `vt/` directory.

The historical Apple audit below used **direct symbol/disassembly inspection
with `ipsw`**. The unslid addresses refer to this 27.3 cache. The
[current branch audit](#current-branch-audit) records newer native status.

| Image | Evidence / status |
| --- | --- |
| `VideoToolbox.framework/Versions/A/VideoToolbox` | Public compression entry points, encoder registry, guest encoder, Apple host peer, serializers and teardown were inspected. **`ours-missing`**: native encoder peer. |
| `VideoToolboxParavirtualizationSupport.framework/Versions/A/VideoToolboxParavirtualizationSupport` | Service discovery and selectors 0–4 were inspected. **`ours-OK`**: reusable transport shapes, within current bounds. |
| `MediaToolbox.framework/Versions/A/MediaToolbox` | Imports `VTCompressionSessionCreate`, `CreateWithOptions`, `EncodeFrame`, `CompleteFrames`, `Invalidate` and `VTParavirtualizationIsRunningInGuest`. **`ours-missing`**: an E2 backend for these callers. No separate MediaToolbox encoder selector ABI is established. |
| OS-image `VTEncoderXPCService.xpc/Contents/MacOS/VTEncoderXPCService` (arm64e), its Info.plist and sandbox profile | Entry, VideoToolbox remote handler import, DER entitlements and PV user-client sandbox allow were inspected. **`ours-OK`**: static route identified; application runtime reachability **`unknown`**. |
| Cryptex `com.apple.WebKit.GPUProcess.sb` and `SystemVersion.plist` | Confirms selector filter/virtual-device condition and 27.3 build 26C5035r. **`ours-OK`** as source-image evidence. |
| A separately named `AppleParavirtVideoEncoder` image | No image of that name appears in the cache map. The operative code is `ParavirtualizedVideoEncoder_*` inside VideoToolbox. **`unknown`**: any separately shipped component outside this cache; it is not a prerequisite invented for this design. |

Reproduction uses `ipsw dyld info "$DSC"`, `dyld macho "$DSC" VideoToolbox
--symbols/--strings`, equivalent reads of the other two images, and `dyld disass
"$DSC" --symbol-image VideoToolbox --symbol _SYMBOL --no-color`. Resolve constant
CFStrings with `dyld dump` through their pointer and CFString character pointer;
do not mistake encoded pointer fixups for integer field values. `$DSC` denotes
the owner-supplied decoded cache; no host-specific location is published here.
No Apple payloads or disassembly dumps are added to the repository.

For the standalone service, list/extract only the named XPC bundle files with
`7zz` from OS image `141-22233-021.dmg` into a temporary directory outside the
checkout; inspect with `ipsw macho info "$XPC" --arch arm64e --ent-der` and
`ipsw macho disass "$XPC" --arch arm64e --entry`. Read the corresponding
`VTEncoderSandboxProfile.sb` and bundle Info.plist. Build identity and the WebKit
profile come from cryptex image `141-22145-021.dmg`; its type-14 APFS-compressed
profile requires decoding the extracted ResourceFork/decmpfs companions before
reading it. A zero-byte extracted placeholder is not evidence of an empty
profile. All reads are local and offline.

## E1 geometry and sizing inputs

SM8750 uses VPU35 hardware with **four VPP pipes**, but selects
**`iris_vpu33_buf_size`**, including its distinct line-buffer calculation.
There is no `iris_vpu35_buf_size` entry point at K to substitute. The VPU33
dispatcher uses shared encoder BIN/COMV/NON_COMV/ARP/VPSS/SCRATCH_2 helpers and
`iris_vpu33_enc_line_size` for LINE. **`ours-OK`**: native constants use that
combination, not the older generic VPU line sizing.
[Platform selection](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_platform_vpu3x.c#L47-L50),
[SM8750 descriptor](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_platform_vpu3x.c#L198-L228),
[sizing dispatcher](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L2445-L2470).

The audited configuration is H.264 High, 8-bit NV12, stage 2, VBR-CFR,
rotation/blur off, zero B frames, LTR and hierarchical layers off. Linux's
reconstruction helper therefore returns **one reference**. Dimensions passed
to internal sizing are the **coded bitstream dimensions**; the scaling predicate
compares Linux's **padded** source and destination formats.
[Format setup](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_venc.c#L223-L323),
[coded dimensions and BIN](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1126-L1244),
[reference count](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1246-L1289).

| Input / check | `res=1`, 1280×720 | `res=2`, 1920×1080 | Status |
| --- | ---: | ---: | --- |
| RAW stride × Y rows | 1280×736 | 1920×1088 | `ours-OK` |
| UV rows / byte offset | 368 / 942,080 | 544 / 2,088,960 | `ours-OK` |
| HFI RAW active resolution | 1280×720 | 1920×1080 | `ours-OK`: active size is separate from stride/scanlines |
| Coded AVC size | 1280×720 | 1920×1088 | `ours-OK` |
| Coded crop, right / bottom | 0 / 0 | 0 / 8 | `ours-OK` |
| Linux padded RAW vs coded equality | Different heights | Equal dimensions | `ours-OK`: VPSS enabled only for 720p |
| RAW allocation per slot | 1,413,120 | 3,133,440 | `ours-OK` |
| BITSTREAM allocation per slot | 708,608 | 1,568,768 | `ours-OK` |

External RAW is 4 KiB-rounded Y plus UV, with 128-byte stride, 32 Y-row and
16 UV-row alignment. External BITSTREAM uses 32-aligned dimensions and the
VBR branch in `iris_bitstream_buffer_size`: both padded areas exceed
1280×720 and are below 4096×2176, so the initial three-bytes-per-pixel amount
is quartered, then 4 KiB-rounded. It is **not** BIN's size formula.
[RAW sizing](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_buffer.c#L66-L83),
[BITSTREAM sizing](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_buffer.c#L418-L444).

### Every internal allocation, independently recalculated

For this audit, the pin's original pure sizing helpers and their numeric
definitions were compiled in a temporary host harness outside the repository.
They were evaluated at coded 1280×720 and 1920×1088 with the inputs above.
A separate temporary C++ program included the unmodified native header and
printed `Geometry` and `buildLayout`. Thus equality below was checked against
the Linux calculations, not just copied from native tests. The original Linux
code is read as a specification; no GPL implementation is added to this repo.

Each size is a firmware-visible byte capacity **before** native 16 KiB arena
rounding and guards. Each cell is **Linux = ours**. Repeating the calculation
at 30 and 60 fps is deliberate: none of these seven helpers depends on fps
or target bitrate under the fixed configuration.

| Buffer, HFI type / port | 720p30 | 720p60 | 1080p30 | 1080p60 | Status |
| --- | ---: | ---: | ---: | ---: | --- |
| BIN, 7 / BITSTREAM=1 | 9,563,648 | 9,563,648 | 21,661,184 | 21,661,184 | `ours-OK` |
| COMV, 10 / BITSTREAM=1 | 436,224 | 436,224 | 983,040 | 983,040 | `ours-OK` |
| NON_COMV, 11 / BITSTREAM=1 | 392,448 | 392,448 | 542,720 | 542,720 | `ours-OK` |
| LINE, 8 / BITSTREAM=1 | 834,048 | 834,048 | 984,576 | 984,576 | `ours-OK` |
| DPB (`SCRATCH_2`), 6 / BITSTREAM=1 | 5,804,032 | 5,804,032 | 12,636,160 | 12,636,160 | `ours-OK` |
| VPSS, 13 / RAW=2 | 1,449,984 | 1,449,984 | 0, omitted | 0, omitted | `ours-OK` |
| ARP, 9 / NONE=0 | 204,800 | 204,800 | 204,800 | 204,800 | `ours-OK` |

The matching 640×480 control recalculates BIN 23,787,008, COMV 147,456,
NON_COMV 313,856, LINE 700,928, DPB 1,921,024, VPSS zero and ARP 204,800.
The smaller 720p BIN relative to this control is expected: BIN's macroblock
threshold switches branches at the padded 720p boundary, not monotonically
with active pixel count.

| Allocation | Pin calculation and audit details |
| --- | --- |
| BIN | `size_bin_bitstream_enc` → `hfi_buffer_bin_enc`; stage 2 uses three bit-bin groups, 1.7 multiplier, four-pipe split, SAO overhead and 256-byte alignment. Its size estimate includes the pin's 1.25 bit-depth allowance even for this NV12 session. `NUM_MBS_720P` is based on **1280×736**. Using active 1080 instead of coded 1088 gives the wrong BIN. [K:1126–1244](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1126-L1244), [thresholds](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.h#L144-L153). **`ours-OK`**. |
| COMV | `hfi_buffer_comv_enc`: one reference plus current picture gives two collocated-MV areas, plus six collocated-RC areas. **Do not multiply the allocation by the HFI COMV count of four.** [K:1300–1333](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1300-L1333). **`ours-OK`**. |
| NON_COMV | `hfi_buffer_non_comv_enc`: slice info/commands/headers, four-pipe frame RC, bit counts/bitmap, BSE, lambda, override and intra-refresh storage. Uses H.264 16×16 LCUs. [K:1335–1371](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1335-L1371), [K:1569–1614](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1569-L1614). **`ours-OK`**. |
| LINE | Base line storage plus **`size_vpss_line_buf_vpu33`**, four pipes, eight-bit. The VPSS *line component is always part of LINE*, independently of the standalone VPSS allocation. [VPU33 line component](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1488-L1508), [base and wrapper](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1616-L1722). **`ours-OK`**. |
| DPB | `iris_vpu_enc_scratch2_size` → `hfi_buffer_scratch2_enc`, eight-bit and one reference. One large allocation contains `(references + 3) = 4` reconstruction units, plus 4,096 bytes. Units are 1,449,984 / 3,158,016 bytes here, including Y/UV and both UBWC metadata areas. This is encoder `BUF_SCRATCH_2` mapped to HFI DPB=6, **not the decoder `BUF_DPB` count rule**. [K:1993–2053](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1993-L2053). **`ours-OK`**. |
| VPSS | `is_scaling_enabled` compares padded formats. When unequal, `hfi_buffer_vpss_enc` returns one `hfi_buffer_dpb_enc` surface; otherwise zero. At 720p the surface is 1,433,600 pixel bytes plus two 8,192-byte metadata areas. At 1080p the predicate is false. [K:1724–1804](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L1724-L1804), [wrapper](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L2055-L2064). **`ours-OK`**. |
| ARP | Session-persistent constant `HFI_BUFFER_ARP_ENC = 204800`; allocated separately from both port tables. The earlier stage-5 omission is fixed in these sources. [constant](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.h#L144), [persistent queue](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_buffer.c#L750-L778). **`ours-OK`**. |

### Counts, ordering and arena accounting

Linux's encoder port tables are input **VPSS**, output
**BIN/COMV/NON_COMV/LINE/SCRATCH_2**. Count is one for each admitted internal,
with zero-size VPSS skipped; external minimum is four per queue.
[Tables](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_hfi_gen2.c#L2057-L2067),
[counts](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.c#L2567-L2627),
[external minimum](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_vpu_buffer.h#L11-L14).

| Check | Native implementation | Status |
| --- | --- | --- |
| External counts | Four RAW + four BITSTREAM allocations/slots | `ours-OK` |
| Internal counts | One each BIN/COMV/NON_COMV/LINE/DPB/ARP; one VPSS at 720p, zero at 1080p | `ours-OK` |
| 720p fifteenth entry, raised by `code-review-batch8` | Already present. `buildLayout` adds VPSS conditionally. It is **15 total allocations**, not zero-based slot 15: VPSS itself is slot 9, DPB is slot 14. `kSlots=141` is ample. | `ours-OK` |
| Port and buffer IDs | Encoder RAW and VPSS on port 2; output internals on 1; ARP on 0; SCRATCH_2 → HFI DPB=6 | `ours-OK` |
| Input start | OPEN/CODEC → input config/capabilities → ARP → VPSS if nonzero → START RAW | `ours-OK` |
| Output start | Output config/capabilities → BIN/COMV/NON_COMV/LINE/DPB → START BITSTREAM → queue four BITSTREAM slots | `ours-OK` |
| COMV property | Four (`PropComvCount=0x03000193`) before COMV queueing, matching Linux output minimum absent a firmware override | `ours-OK` for this fixed session; `unknown` for future firmware-requested count changes |
| Cleanup | DRAIN RAW, require ACK/LAST and all frame returns, STOP BITSTREAM, STOP RAW, CLOSE; ARP backing retained until successful CLOSE | `ours-OK` |
| Device failure | Stop HFI on watchdog/system/SMMU failure, keep DMA and quarantine; exclusive core lease precedes E1 | `ours-OK` |

The native sequence is in `EncodeSelfTest::internals/transaction/shutdown`.
Linux equivalents are [stream-on](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_venc.c#L481-L549),
[port mapping](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_hfi_gen2_command.c#L112-L151),
[buffer mapping / COMV count / submission](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_hfi_gen2_command.c#L1256-L1345).

`Layout::add` places each allocation at a 16 KiB boundary, rounds its capacity
up to 16 KiB and appends a **16 KiB invalid guard**. The E1 layout sets
`hevc=false`, so its limit and backing are exactly **268,435,456 bytes**.
The total below includes every external/internal buffer, rounding and guard;
it does not sum unrounded capacities and call that an arena requirement.

| Layout | RAW ×4 | BITSTREAM ×4 | Other allocations | Guarded total | Spare within 256 MiB | Status |
| --- | ---: | ---: | --- | ---: | ---: | --- |
| 640×480 control | 462,848 each | 921,600 each | ARP + five output internals, 14 entries total | 32,980,992 | 235,454,464 | `ours-OK` |
| 1280×720, either fps | 1,413,120 each | 708,608 each | ARP + VPSS + five output internals, 15 entries total | **27,557,888** | **240,877,568** | `ours-OK` |
| 1920×1080, either fps | 3,133,440 each | 1,568,768 each | ARP + five output internals, 14 entries total | **56,180,736** | **212,254,720** | `ours-OK` |

**`ours-OK`**: no region0/extra-RAM capacity is needed. Explicitly request
`piano-extra-ram=0 piano-video-extra-ram=0` and verify XNU backing in the run
receipt. The arena is shared exclusively with decode, not allocated in addition
to a concurrent decoder arena. Firmware/queue regions and page tables are
separate from this buffer-layout total. Runtime success of the XNU reservation
on a particular boot remains **`unknown`** until its ready/backing receipt.

### Level, bitrate, frame rate and evidence limits

| Check | Finding | Status |
| --- | --- | --- |
| H.264 level | Native `Level50=14` is the HFI enum for **level 5.0**; SPS `level_idc` is **50 decimal**. Do not send 50 as the HFI enum. Linux's selected AVC capability also defaults to 5.0. | `ours-OK` |
| Profile | HFI High=4; SPS profile identifier is 100. Apple profile strings/numbers require their own translation. | `ours-OK` for E1; `ours-missing` for E2 translation |
| Level budget | Coded macroblocks: 720p **3,600**, 1080p **8,160**; at 30/60 fps: **108,000 / 216,000** and **244,800 / 489,600 MB/s**. All fit level 5's 22,080 MB/frame and 589,824 MB/s. | `ours-OK` for these level limits; `unknown` for produced SPS/HRD compliance until larger streams are inspected |
| Bitrate | E1 defaults to **2,000,000 bit/s**; accepted range **100,000–40,000,000**. Linux selected gen2 range is 1–245,000,000, default 20,000,000; matching its default is unnecessary for a client-selected bitrate. E1's ceiling is below even level 5's 135,000,000 base MaxBR. | `ours-OK` for range/representation; `unknown` for achieved rate and PSNR at larger sizes |
| Buffer dependence | Changing 30 → 60 fps or admitted bitrate does not alter any audited allocation under VBR/stage 2/reference assumptions. RC-off/CQ, rotation, B frames, layers, ten-bit or other geometries require a new audit. | `ours-OK` within the fixed envelope |
| Frame-rate property / timestamps | Q16 `fps << 16`; portable settings admit 1–60; frame PTS is `floor(frame × 1e9 / fps)` nanoseconds. RAW returns correlate by slot, BITSTREAM returns by exact scheduled PTS. | `ours-OK` |
| Existing boot control | `PianoVideo.cpp` only applies res/frames/kbps/delay. It leaves `Settings::fps=30`. There is **no `piano-video-enc-fps` boot argument**. | `ours-OK` for 30 fps; `ours-missing` for a zero-code-change 60 fps selection |
| Performance | Frames are submitted as slots free, without real-time pacing. 314 ms for the supplied ten-frame 640×480 run includes session work. | `unknown` for sustained 720p/1080p 30/60 fps, power and thermal behavior |
| Export capacity | Four DMA bitstream slots are distinct from the worker's **256 KiB aggregate Annex-B export**. `truncated` fails the result if that export fills. Ten frames at 2 Mb/s have a nominal 83,333-byte budget at 30 fps, but VBR/IDR overhead is not bounded by that estimate. | `ours-OK` for bounded observation and truncation detection; `unknown` for actual larger-size output length |

Linux level/bitrate capabilities are [K:1212–1240](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_hfi_gen2.c#L1212-L1240),
[K:1288–1318](https://github.com/yzddmr6/linux-sm8750-piano/blob/b5100d5f2e0bb80e1191d521a48596674608eb3d/drivers/media/platform/qcom/iris/iris_hfi_gen2.c#L1288-L1318)
and the `BITRATE_MAX` definition at that file's line 15. Level limits are from
[ITU-T H.264 (08/2024), Annex A, Table A-1](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.264-202408-I%21%21PDF-E&lang=e&type=items).
This level check establishes capacity, not a requirement to lower the existing
level before a RAM observation. Actual SPS crop, profile/level and software
decodability remain observation gates.

## Apple 27.3 VTEncoder wire contract

This section retains the original cache audit and its native status at
`9d23fc28a`. See [the current branch audit](#current-branch-audit) for the
implemented AVC and HEVC peer and its verification.

### Build identity and discovery closeout

The re-audited arm64e cache has UUID
`8B1E17C6-72D6-3017-91A4-916022E3612E`, 4,142 images and platform/version
macOS 27.3. `SystemVersion.plist` from the supplied OS cryptex independently
reports **27.3 / 26C5035r**. The OS image supplies the standalone encoder XPC
executable/profile; an XPC executable is not expected in the dyld image map.
Only conclusions, symbols and layouts are recorded here. Temporary extraction
and disassembly stayed outside the repository; no extracted target code was
executed.

| Question / direct 27.3 evidence | Conclusion / native verdict |
| --- | --- |
| Service discovery: support setup `0x1a7f278f4`, match at `0x1a7f27938`, open at `0x1a7f2797c` | Exact match is **`AppleVideoToolboxParavirtualizationDriver`**, `IOServiceOpen` type 0. No `AppleAVD`, `PianoVideoVTHost` or `AppleParavirtVideoEncoder` class match occurs in this setup. `PianoVideoVTHost.cpp` is our peer implementation, not the discovered class. **`ours-OK`**: existing service and `IOUserClientClass=AppleVideoToolboxParavirtualizationUserClient`. |
| Guest detection: `VTParavirtualizationIsRunningInGuest` `0x196ff7a24` and support setup | Setup status determines availability; there is no hypervisor sysctl, encoder-specific IORegistry property or AppleGVA property read in this path. **`ours-OK`**: reuse decode transport. This does not establish unrelated hardware/plugin discovery rules. |
| Encoder registration API spelling | VideoToolbox's symbols/exports contain `VTRegisterSupplementalVideoDecoderIfAvailable`, but **no `VTRegisterSupplementalVideoEncoderIfAvailable`**. Registry initialization `0x197312dc4` ends by calling `vtLoadParavirtualizedVideoEncoders` at `0x197313194`; `VTCopyVideoEncoderList` is `0x196ffd15c`. **`ours-missing`**: inventory peer; no supplemental-encoder registration call is required by this PV path. |
| Inventory loader `0x1973131b8`, registration call `0x197313470` | Reads numeric `VTCodecType` / `VTRating`, `VTCodecName`, `CMClassImplementationName`, `CMClassImplementationID`, optional Boolean `Hide`. Registers with flags **0x202**, or **0x206** when hidden. Registration helper `0x196ffde74` turns bit 1 into `VTIsHardwareAccelerated=true`, bit 2 into `Hide=true`, and flags ≥0x200 into `VTIsParavirtualized=true`. A record is therefore a hardware claim, even without a hardware Boolean in the transmitted dictionary. **`ours-missing`**: truthful E2 record. |
| Factory binding `0x196ffe46c` | Installs `ParavirtualizedVideoEncoder_CreateInstanceWithSpecification` as factory; loader prefixes implementation name/ID with `paravirtualized:` and stores original ID in `VTHostEncoderID`. **`ours-missing`**: one stable AVC host ID and working `+enc` peer. Do not copy decode's string-array codec field. |
| `VTEncoderXPCService` arm64e entry `0x1000004b8` | Passes `VTRemoteCompressionServer_ServiceConnectionHandler` to `xpc_main` at `0x1000004d4`. Its bundle ID is `com.apple.coremedia.videoencoder`; `XPCService._SandboxProfile=VTEncoderSandboxProfile`. **`ours-OK`**: Apple's remote service routes into VideoToolbox; no additional encoder selector ABI is in this launcher. |
| OS image `VTEncoderSandboxProfile.sb` | Explicitly allows `iokit-open` for **`AppleVideoToolboxParavirtualizationUserClient`**; no `virtual-device` condition surrounds that rule. **`ours-OK`** for the inspected service's static allow rule. Inherited `system.sb` behavior and actual application selection/open success remain **`unknown`** until a future authorized runtime test. |
| Encoder XPC arm64e DER entitlements | Contains `com.apple.aveservice.access-allowed`, `com.apple.private.codec-registry`, `com.apple.private.proreshw`, library-validation disable and a powerlog Mach lookup exception. None is an encoder-specific PV gate in the inspected setup. These are Apple's signed entitlements, **not requirements to add to our driver or third-party callers**. **`ours-OK`**: no new entitlement check appears in PV setup. |
| Cryptex `com.apple.WebKit.GPUProcess.sb` | `allow-paravirtualization` names the exact driver/user-client and, when message filtering is enabled, permits external methods **0,1,2,3,4**. Its invocation is filtered by **`system-attribute virtual-device`**. **`unknown`**: encode application reachability on native Piano. Existing `NativeSandboxGrantProcess=com.apple.WebKit` plus our `com.apple.rootless.storage.WebKitGPUSandbox` check is a native decode accommodation, not a stock 27.3 encoder entitlement requirement. |

No `AppleParavirtVideoEncoder` image appears in this cache map or the inspected
OS-image name listing. AppleGVA plugin directories are a separate registry input;
the PV loader above provides a complete discovery route without impersonating
an AppleAVD/AVE device. Absence from these inputs does not prove absence from
every Apple distribution. Do not rename our service or add AppleGVA properties
to solve a gate this binary path does not have.

**Opt-in design (`ours-missing`):** retain the shared decode service regardless
of encoder opt-in. Latch a separate, literal `piano-video-vt-enc=1` at boot,
default 0; require native encoder readiness before returning a nonempty `,enc`
array. Refuse `+enc` while disabled even if the caller knows an ID. E1's
`piano-video-enc=1` must not enable E2. `Hide=true` is not an OFF switch: hidden
records still register. Gate before the first inventory query because registry
population is cached per process; toggling an inventory after enumeration is
not an established refresh contract. The opt-in parser and publication rule are
implemented in the host model. Production keeps the empty encoder inventory.

### End-to-end path

```text
client / MediaToolbox
  VTCompressionSessionCreate -> CreateWithOptions
  -> VTSelectAndCreateVideoEncoderInstanceInternal
  -> encoder registry population -> vtLoadParavirtualizedVideoEncoders
  -> encs -> registry entry -> ParavirtualizedVideoEncoder_CreateInstanceWithSpecification
  -> +enc -> esta / properties / epfr
  -> VTCompressionSessionEncodeFrame -> efrm + IOSurface
  <- efrm reply (admission status/info)
  <- Epba / Efds as needed, Eemt (compressed sample), guest replies
  -> VTCompressionSessionCompleteFrames -> ecfr
  -> VTCompressionSessionInvalidate -> einv
  -> final object release -> -enc / UUID removal

All guest messages use VideoToolboxParavirtualizationSupport:
  IOServiceMatching -> IOServiceOpen(type 0)
  -> IOConnectCallScalarMethod / IOConnectCallStructMethod
  -> AppleVideoToolboxParavirtualizationUserClient
  -> native host -> future Iris encoder worker (currently absent)
```

The diagram shows the selected PV path, not an assertion that every VT session
must choose it or perform every optional operation. Public VT dispatches through
CMBaseObject/VTVideoEncoder method tables. E2 is a new native **host peer behind
Apple's existing userspace guest**, not an already implemented userspace encoder
unlocked by setting `piano-video-enc=1`.

### Discovery and registry

| Symbol / event, unslid address | Observed contract | Status |
| --- | --- | --- |
| `VTCompressionSessionCreate`, `0x196e04bbc` | Wrapper branches to `VTCompressionSessionCreateWithOptions`. | `ours-missing`: usable native compression endpoint |
| `VTCompressionSessionCreateWithOptions`, `0x196e01048` | Selects encoder, sets up session and calls methods through its class table. | `ours-missing` |
| `VTSelectAndCreateVideoEncoderInstanceInternal`, `0x197310b20` | Filters FigRegistry by codec/specification, including EncoderID, hardware preference/requirement and PV restrictions; instantiates the selected factory. | `ours-missing`: eligible native encoder entry/factory peer |
| `vtPopulateVideoEncoderRegistry`, `0x196ffceb4`; `vtInitializeVideoEncoderRegistry`, `0x197312dc4` | Populates registry once and loads PV inventory; public `VTCopyVideoEncoderList` also populates it. | `ours-OK`: Apple provides registry machinery; `ours-missing`: native encoder registration data |
| `vtLoadParavirtualizedVideoEncoders`, `0x1973131b8` | Installs inventory UUID handler; sends **`encs` request flag 1, `,ver` UInt32=6**; reads `,enc` plist array and `,ver`; registers each record. | `ours-OK`: native returns `,enc=[]`, `,ver=6`; `ours-missing`: a working record |
| `VTParavirtualizationHostCopyEncoderListReply`, `0x19730ffa8` | Apple reference host constructs inventory records from its encoder registry. This is the source to mirror, not the decoder inventory schema. | `ours-missing` |
| Proposed `com.unixnu.pianovideo.encoder` | No such encoder is published by current native code; `inventory()` adds entries only for `decs`. The proposed identifier is ours, not an Apple hardcoded discovery string. | `ours-missing` |
| ID wrapping | Loader forms **`paravirtualized:%@`** names/IDs, preserves host ID as `VTHostEncoderID`, and selection passes `kVTVideoEncoderSpecification_HostEncoderID` into the factory. `+enc` carries original host ID in `,cid`. | `ours-missing`: stable host/guest ID mapping |

Registry records consumed by the loader include `kVTVideoEncoder_CodecTypeKey`
(CFString **`VTCodecType`**, numeric codec), `kVTVideoEncoder_Rating`
(**`VTRating`**, integer), `kVTVideoEncoder_CodecNameKey` (**`VTCodecName`**),
class implementation name and ID, and optional **`Hide`**. The loader reads
codec/rating with `FigCFDictionaryGetInt32IfPresent`; the decoder's
`VTCodecType=["avc1"]` record must **not** be copied unchanged. The host
model emits these fields. Their complete optional capability set,
selection policy across sandbox/XPC clients, and visibility in real applications
remain **`unknown`** until a stock-VT round trip and application tests.

### IOKit / MIG transport and outer layout

The status columns in this section describe the production path. The G1–G6
table below records coverage in the clean-room host model.

No encoder-specific scalar selector or dedicated encoder MIG subsystem was
found on this path. The framework uses the standard IOKit external-method MIG
transport and the **same selectors as decode**; encoder operations are FourCC
messages inside its shared buffer. Mach message IDs and Apple kernel-private
dispatch layouts outside the inspected userspace/support path are **`unknown`**
and must not be invented as a new E2 ABI.

| Event / support symbol | Exact observed shape | Native status |
| --- | --- | --- |
| Setup block, `0x1a7f278f4` | Matches **`AppleVideoToolboxParavirtualizationDriver`**; `IOServiceOpen` type **0**. Notification type **0**; first send-buffer request **0x4000** bytes. | `ours-OK`: service/user-client names, type and notification |
| `vtParavirtualizationGuestSupportUpdateBuffersForSize`, `0x1a7f27cec`, selector **0** | One UInt64 input: requested size; exactly three UInt64 outputs: **capacity, task send-buffer address, task IODataQueue address**. Larger sends grow by VM-page rounding. | `ours-OK` within native 4 MiB message cap |
| `VTParavirtualizationGuestSupportRegisterGuestUUID`, `0x1a7f27d90`, selector **1** | `IOConnectCallStructMethod`, **16 input UUID bytes**; no output structure. | `ours-OK` within 32 registered UUIDs per client |
| `...DeregisterGuestUUID`, `0x1a7f27db0`, selector **2** | Same 16-byte shape; removes UUID ownership. | `ours-OK` |
| `VTParavirtualizationGuestSupportSendRawMessageToHost`, `0x1a7f27dd0`, selector **3** | Apple sends **six UInt64 scalars**: message byte length and five IOSurface-ID slots, zero padded; one scalar output carrying host status. Bytes themselves are copied into the selector-0 mapping. | `ours-OK`: native accepts 1–6, snapshots bytes, stops IDs at first zero and checks UInt32 range |
| Notification receive block, `0x1a7f27b54`, selector **4** | Dequeues host messages using 0x4000 receive capacity, dispatches them, then calls selector 4 with **zero inputs/outputs** to acknowledge queue draining. | `ours-OK` transport; `ours-missing` encoder-sized/fractured reply production |
| Completion threading | An Apple synchronous *guest API* waits for a later queued reply. Selector 3 must return promptly; no worker may wait for a guest response while holding selector/client locks. | `ours-OK` principle in decode transport; production encoder worker/reply clerk `ours-missing` |
| IOSurface IDs | Sideband handles identifying task-owned surfaces, not IOVAs, user pointers, or in-band NV12 bytes. | `ours-OK` transport representation; `ours-missing` encode ownership/validation |

| Wire structure / field | Layout | Status |
| --- | --- | --- |
| Atom header | BE UInt32 size including header, BE FourCC; first atom `vtpv`, exactly 48 bytes | `ours-OK` |
| `vtpv` body | Message FourCC at +8, flags +12, 16-byte session/guest UUID +16, BE UInt64 request/reply ID +32, eight reserved zero bytes +40 | `ours-OK` |
| Direction flags | Guest request=1, host request=2, host reply=4, guest reply=8, one-way=0 | `ours-OK` transport; `ours-missing` encoder direction/state checks |
| Parameter | `para` atom: key FourCC +8, type FourCC +12, payload +16 | `ours-OK` |
| Scalar/plist/UUID types | `=s32`, `=u32` (4 BE bytes), `=s64` (8 BE bytes), `=pls` (binary plist), `=uui` (16 bytes), `=dat` (opaque bytes) | `ours-OK` for existing helpers; encoder field schema `ours-missing` |
| Dimensions | `,vdi`, type **`=wxh`**, eight bytes: BE signed32 width then height. `AppendCMVideoDimensions` `0x1973095fc` uses helper `0x196ff97f8` to reverse each word. | `ours-missing`: encoder reader |
| Top-level time | `=tim`, 24 bytes: BE signed64 value, signed32 timescale, UInt32 flags, signed64 epoch; `AppendCMTime` at `0x197309704` explicitly reverses fields | `ours-missing`: encoder time reader/validator |
| `=fds` | Big-endian QuickTime ImageDescription, 86-byte base plus extensions; width/height at +32/+34. `AppendCMFormatDescription` calls `CMVideoFormatDescriptionCopyAsBigEndianImageDescriptionBlockBuffer`. | `ours-OK`: decoder parser; `ours-missing`: encoder writer/format-description exchange |
| `=sbf` | Nested serialized sample-buffer atoms, described below; not a C pointer or an Annex-B blob | `ours-missing` |

Header construction was checked at `VTParavirtualizationCreateMessageAndByteStream`
`0x196ff7a64`. Native helper presence establishes only the listed generic
structures; it does not establish that encoder messages are dispatched. The
existing 4 MiB send bound, 256 KiB reply queue and 16 KiB Apple dequeue bound
are different limits. Advertising E2 before handling output fragmentation and
queue backpressure would be incorrect even if input messages are small.
Complete private CMBaseObject/VTVideoEncoder vtables and object-storage layouts
are **`unknown`** as a reusable ABI; the observed method calls establish the
path, not permission to copy private object offsets into the native peer.

There is **no fixed C struct size per encoder operation**: these are concatenated
atoms. The following exact lengths are arithmetic consequences of the inspected
builders, including the 48-byte header. `B` means the actual serialized plist
length; optional fields add their own atom lengths, without C-struct padding.

| Message / parameter | Exact size / offset constraint | Verdict |
| --- | --- | --- |
| `encs` request / reply | Request 68 bytes (`48+20`); reply `84+B` for `,ver` and `,enc`. | `ours-OK`: empty native inventory; production encoder record `ours-missing` |
| `+enc` | Required codec/version prefix 88 bytes; `,gin` adds `16+B`; optional `,cid` adds `16+B`. Guest builder appends `,gin` after populating build info. | `ours-missing` |
| `esta` / `epfr` / `einv` / `-enc` | 72 / 48 / 48 / 48 bytes respectively; `-enc` has flag 0. | `ours-missing` |
| Ordinary `efrm` | `,frm` atom 24, `,pts` 40, `,dur` 40, `,uui` 32: **184 bytes** including header, before properties/attachments. Input IOSurface ID is sideband, not an extra in-band struct field. | `ours-missing` |
| `ecfr` / status reply / `efrm` reply | 88 / 68 / 88 bytes respectively. `efrm` reply must contain both 20-byte `,err` and 20-byte `,inf` atoms, including on a deliberate rejection. | `ours-missing` |
| First ordinary `Eemt` with one UUID | **144 bytes** before optional sample: header + token24 + error20 + flags20 + UUID32. `,sbf` adds `16+serialized bytes`; an error/drop can omit it. Subsequent remainder messages need not repeat token/status/UUID. | `ours-missing` |
| UUID array | `,ui+`, type **`=ui+`**, payload is consecutive 16-byte UUIDs, no plist/count prefix; parameter length `16+16N`. `AppendCFUUIDArray` `0x19730888c` iterates `CFUUIDGetUUIDBytes`. | `ours-missing` |
| Top-level CMTime offsets | Relative to parameter atom: value +16, timescale +24, flags +28, epoch +32; atom length 40. Dimensions: width +16, height +20, length 24. | `ours-missing`: typed encoder readers |

These are builder layouts, not a requirement that optional atoms always appear
in that order at receive time. Validate atom lengths/types, duplicate keys,
direction, UUID, phase, bound and permitted sideband count before acceptance.
Retain the existing 4 MiB snapshot bound and selector-3 nonblocking handoff.
The support framework's 16 KiB receive buffer bounds **the complete message**,
not just compressed bytes. No new IOKit method or encoder-specific MIG number
is needed; kernel MIG internals are outside this host-peer design.

### Session creation, properties and per-frame messages

All messages below use the session UUID. Synchronous replies echo the message
type and reply identifier with flag 4. An error-only selector status is separate
from a valid protocol reply containing `,err` and from a frame completion.
Status in this operation table refers to the production encoder path.

| Operation / guest symbol and address | Message and typed parameters / result | Status |
| --- | --- | --- |
| Create instance, `ParavirtualizedVideoEncoder_CreateInstanceWithSpecification`, `0x197316fe8` | Creates UUID, installs handler, sends **`+enc`**: `,cod` SInt32 codec, `,ver` UInt32 **6**, optional `,cid` plist host ID, `,gin` dictionary guest info. Reply reads host `,ver` and `,hin`; Apple reference host appends `,err`, `,ver=6`, `,hin`. | `ours-missing` |
| Reference host creation, `VTParavirtualizationHostEncoderSessionCreate`, `0x197327590` | Extracts UUID/codec/version/ID/info, creates queue, timestamp queue, reply clerk and pending-frame groups. Prevents recursively selecting PV as its host encoder. | `ours-missing` |
| Start, `ParavirtualizedVideoEncoder_StartSession`, `0x197091208` | **`esta`**, `,vdi` dimensions; synchronous `,err`. | `ours-missing` |
| Prepare, `...PrepareToEncodeFrames`, `0x197091f5c` | **`epfr`**, synchronous `,err`. Does not submit a frame. | `ours-missing` |
| Copy property, `...CopyProperty`, `0x197317b48` | **`ecop`**, `,key` plist; reply `,err`, `,val` plist. | `ours-missing` |
| Set property, `...SetProperty`, `0x197090d10` | **`eset`**, `,key` / `,val` plists; reply `,err`. Special handling exists for multipass storage. | `ours-missing` |
| Set properties, `...SetProperties`, `0x197317d10` | **`emul`**, `,pro` dictionary; reply `,err`. | `ours-missing` |
| Supported properties, `...CopySupportedPropertyDictionary`, `0x197091cb8` | **`esup`**; reply `,err`, `,sup` dictionary, cached on guest. | `ours-missing` |
| Serializable properties, `...CopySerializableProperties`, `0x197317f1c` | **`esav`**; reply `,err`, `,pro` dictionary. | `ours-missing` |
| Public encode, `VTCompressionSessionEncodeFrame`, `0x196e07ef0`; `vtCompressionSessionEncodeFrameCommon`, `0x196e07fe8` | Validates/routes through encoder methods; guest `...EncodeFrame` at `0x19709144c` verifies dimensions, retains a per-frame pixel buffer under a UUID and obtains its IOSurface. | `ours-missing` |
| Frame message builder, `ParavirtualizedVideoEncoderCreateEncodeFrameMessage`, `0x197090648` | **`efrm`**: `,frm` SInt64 opaque frame token, `,pts` / `,dur` CMTime, optional `,fpr` dictionary, `,uui` pixel-buffer UUID, pixel-buffer/IOSurface attachments; one sideband input IOSurface for ordinary frames. | `ours-missing` |
| Frame admission reply | Guest sends with `GuestSendMessageWithIOSurfacesToHostAndCopyReplySync`; reads **`,err` SInt32 and `,inf` UInt32**. Submission success does not retire the pixel buffer or produce compressed output. | `ours-missing` |
| Pixel attributes, `VTParavirtualizationHostEncoderSessionSetPixelBufferAttributes`, `0x19711fad0` | Host **`Epba`**, `,pba` plist/dictionary; guest calls `VTEncoderSessionSetPixelBufferAttributes`. Host supports one-way or synchronous exchange; synchronous guest reply has `,err`. | `ours-missing` |
| Format, `...CreateVideoFormatDescription`, `0x19711fd24` | Host **`Efds`**, `,cod`, `,wdt`, `,hgt` SInt32 and `,ext` dictionary. Guest calls `VTEncoderSessionCreateVideoFormatDescription`; reply carries `,err` and format parameter **`=fds`** of type `=fds`. | `ours-missing` |
| Output, `...EmitEncodedFrame`, `0x19711ffd4` | Host **`Eemt`**, `,frm` SInt64, `,err` SInt32, `,efl` UInt32 encoding flags, `,uui` UUID or `,ui+` UUID array, optional `,sbf` serialized sample. Guest calls `VTEncoderSessionEmitEncodedFrame` and replies. | `ours-missing` |

Native HFI already returns bounded Annex-B output and frame PTS (**`ours-OK`**
as an E1 primitive). E2 still needs translations for average bitrate, expected
frame rate, profile/level, real-time mode, frame reordering, keyframe interval
and per-frame forced keyframes, plus truthful supported-property dictionaries
(**`ours-missing`**). Exact accepted property combinations and dynamic-update
behavior are **`unknown`**. Unsupported properties must receive an explicit
error rather than silently claim a capability the fixed E1 script cannot honor.

### IOSurface input: NV12 and BGRA are separate requirements

Apple's reference handler
`vtParavirtualizationHostEncoderSession_HandleEncoderEncodeFrame`
(`0x19711ce20`) extracts a single IOSurface, calls
`CVPixelBufferCreateWithIOSurface`, restores attachments/PTS/duration, and tracks
pixel-buffer UUIDs until output. The interface carries a surface and its metadata,
not an implicit promise of Iris-compatible pixel layout.

| Check | Finding / required E2 behavior | Status |
| --- | --- | --- |
| NV12 (`420v` / `420f`) | E1 generates native NV12 internally; VT input needs actual format, active size, plane count, row strides, offsets, allocation bounds, task ownership, lock/cache synchronization and lifetime validation before copying to guarded RAW. Full/video range and color attachments require an explicit policy. | `ours-missing` |
| BGRA | E1 HFI is configured NV12. A BGRA source requires tested color conversion to NV12 or an explicit unsupported result/negotiated source format. Existing decoder output copying supplies neither conversion nor encode input access. | `ours-missing` |
| Pixel attributes | `Epba` must negotiate honest formats and IOSurface-backed source buffers; arbitrary source buffers cannot be assumed to have IOSurfaces. | `ours-missing` |
| Attachments | `AppendPixelBufferAndIOSurfaceAttachments` (`0x196ff86c0`) sends propagating CV attachments as `,pat` plist after removing `kCVImageBufferCGColorSpaceKey`; optional `,bat` opaque data is a **132-byte** bulk-attachment block; `,dp0`…`,dp4` carry optional IOSurface data properties as `=dat`. | Wire keys `ours-OK` as evidence; bulk content/color mapping `unknown`, native readers `ours-missing` |
| Ownership | Retain submitted surface/pixel-buffer UUID until exactly-once completion or proven cancellation/quiescence; EBD and compressed-output completion are separate. No DMA after release or invalidation. | `ours-missing` |
| Native surface machinery | Current host is a decoder writing output surfaces, including task mapping/cache publication/disposal. These routines are evidence for reusable mechanisms, not a read-side encoder ownership proof. | `ours-OK` for decode; real encoder read/copy bridge `ours-missing`; synthetic model audited below |

### Annex-B to AVCC and serialized CMSampleBuffer output

The guest's `paravirtualizedVideoEncoder_HandleMessageFromHost`
(`0x19708dab4`) reads `Eemt`, reconstructs a sample with
`VTParavirtualizationMessageCopyCMSampleBuffer` (`0x1973093c0`), forgets pending
pixel buffers by UUID/UUID array, then calls `VTEncoderSessionEmitEncodedFrame`.
The synchronous `efrm` reply and asynchronous `Eemt` must both be correct.
The token `,frm` is an opaque guest value echoed on completion, not an HFI
session ID or a kernel pointer to dereference.

The transport does not prescribe NV12 pitch: the guest checks active width and
height (`0x1970914e8` / `0x197091500`) and obtains an IOSurface
(`0x197091548`); the host peer calls `CVPixelBufferCreateWithIOSurface`
(`0x19711cf60`). No 128-byte/32-row alignment check is in these frame wrappers.
Those alignments belong to **our Iris RAW allocation**, not every guest plane.
Proposed first E2 envelope is two-plane, 8-bit **`420v` only**, active even
dimensions, with validated per-plane offset/row bytes and bounded allocation.
Copy active Y/UV rows into our padded RAW and initialize padding. Reject
`420f`, BGRA, packed/tiled/protected or incompatible color metadata before DMA;
advertise exactly that through `Epba`. Full-range conversion or a tested HFI
color/range mapping is **`unknown`**, and must precede any `420f` advertisement.
Actual task surface lookup/read locking and cache synchronization are
**`ours-missing`**; the model's byte-vector pin is not that implementation.
The [G2 read-lease design](#gate-g2--iosurface-input-read-lease-and-layout-contract)
below specifies these obligations without claiming a production bridge.

The host model builds a compressed AVC sample from a scripted Iris access
unit. It extracts SPS/PPS, builds `avcC`, replaces Annex-B start codes with
four-byte lengths and writes PTS/DTS/duration, active dimensions and sample
dependency attachments. The stock-VT app-visible result remains
**`unknown`** until the 27.3 reconstruction path is exercised.

There are **two distinct format layouts**. Outer `=fds` is a big-endian
ImageDescription. Inside `=sbf`, Apple's inspected modern serializer emits a
`sbuf` tree with **`fdsc` child atoms**, not that same flat ImageDescription.
`VTParavirtualizationCreateSerializedAtomDataBlockBufferForSampleBuffer`
(`0x197346740`) and its inverse (`0x1972d26f4`) establish:

| Nested atom / layout | Observed representation | Host-model status |
| --- | --- | --- |
| `sbuf` | Parent containing timing, sample data/sizes, format and attachments; atom headers retain BE size/type | `ours-OK` |
| `opts` | Optional output PTS, **24 native-memory bytes** of CMTime | Optional field outside the modeled envelope |
| `stia` | Sample timing array, **72 bytes per entry**: duration, PTS and DTS, each 24-byte native CMTime | `ours-OK` |
| `nsmp` | Number of samples, **native 32-bit** value | `ours-OK` |
| `ssiz` | Sample sizes narrowed from host `size_t` to **native 32-bit entries**; payload is not BE-converted | `ours-OK` |
| `sdat` | Raw compressed sample bytes; AVC NAL length prefixes within these bytes follow the chosen AVC format convention | `ours-OK` |
| `fdsc` | `mdia` native UInt32 media type; video `vdim` native pair of 32-bit dimensions and `codc` native UInt32 codec; `extn` encodes format-extension dictionary | `ours-OK` |
| `satt`, `sat2`, `sary` | Serializer emits propagating/nonpropagating attachment dictionaries and sample-attachment array respectively; reader also recognizes `sat1`. Nested dictionaries/arrays carry typed values. | `sary/aray/dict` is `ours-OK` for dependencies. Optional attachment classes and full value grammar are outside the envelope. |
| Cached format | Serializer compares current/prior format and can omit unchanged format; receiver keeps prior format state | `ours-OK` |
| Protected/multipass/tile cases | Additional code exists, including `crpt` and other message families. No support is claimed for the bounded first AVC encoder. | `unknown` outside proposed E2 envelope |

The native-memory observation is instruction-backed: the `opts`/`stia` paths
pass CMTime/timing-array memory directly to
`vtParavirtualizationAtomWriterAppendAtomWithMemoryBlock` (`0x197347290`), which
appends bytes without swapping. `...AppendNumSamples` (`0x1972d3798`) stores
`w0` directly; `...AppendSampleSizeArray` (`0x197346f08`) stores 32-bit values
without reversal. On this arm64e cache these fields are little-endian. This is
distinct from the explicit reversals in **top-level** `AppendCMTime`.
The existing wire header's “big endian throughout” comment applies to the
top-level codec. The host sample writer handles the nested byte order.

The common nested attachment/format dictionary grammar can be narrowed further
from the 27.3 writers, without treating a whole `extn` as a binary plist:

| Writer / address | Verified common grammar | Verdict |
| --- | --- | --- |
| `vtParavirtualizationAtomWriterAppendCFDictionary`, `0x19734730c` | `dict` contains `keyv` pairs. Each key is `idxk` with **native UInt16** table index, or `strk` containing a serialized CFString; value is a nested typed atom. | Bounded writer and existing decode readers `ours-OK` |
| `...AppendCFType`, `0x1972d37e8`; `...AppendCFPropertyList`, `0x197347574` | Numbers `nmbv`, Booleans `bulv`, strings `strk`, data `datv`, dates `dtev` carry serialized CF property lists, not raw integer/Boolean/data bytes. Dictionaries recurse. | String, Boolean and data writer `ours-OK` in the model |
| `...AppendCFArray`, `0x19734763c` | `aray` containing serialized typed values; sample attachments use `sary` around this array. Empty-value/container handling must match the writer's context flags. | Sample attachment array `ours-OK` in the model |
| Indexed-key initializer, `0x1972d1a04` | In version 6, `SampleDescriptionExtensionAtoms` index 49 and `avcC` index 105, consistent with current decode `sampleFormat` reader. An explicit `strk` spelling is also supported by that grammar. | Decode parser and modeled E2 output `ours-OK` |

For bounded AVC, construct `fdsc` with active `vdim` and codec `avc1`, then
`extn/dict` → `SampleDescriptionExtensionAtoms` → `dict` → `avcC/datv`, with
`datv` holding the plist-encoded configuration data. Use four-byte **BE NAL
lengths** and `lengthSizeMinusOne=3` in `avcC`. This is the proposed CoreMedia AVC
representation; the inspected guest **does not convert Annex-B start codes**.
`Eemt` transports a serialized CMSampleBuffer, not an independently specified
NAL byte stream. Preserve NAL payloads, derive sync from IDR NAL type 5 and HFI
picture type (an intra non-IDR is not necessarily a random-access point), and
describe sample dependency with attachments such as `NotSync`. `,efl` carries
VT encode-info flags, **not an IDR flag**. The SDK defines async=1, dropped=2;
the 27.3 guest forwards that UInt32 unchanged to `VTEncoderSessionEmitEncodedFrame`.
The SDK names explain flag meaning; the binary establishes field forwarding.

Keep original rational input PTS/duration in the frame ledger. With zero B
frames a bounded design can use DTS=PTS, but must preserve invalid duration
when supplied. The model serializes the original value, timescale, flags and
epoch, including negative and epoch-bearing PTS. It uses a separate monotonic
HFI correlation ID so equal or near-equal rational PTS can coexist. The
1080p test reads the coded crop from the fixture SPS and checks the serialized
active dimensions with the repository reader. Stock 27.3 reconstruction
remains **`unknown`**.

For output fragmentation, Apple's host
uses `AppendCMSampleBufferWithLimitAndCopyRemainingData` (`0x196ff85c0`) with
**0x4000** message limit, then emits remainder `,sbf` pieces. Nonfinal messages
replace direction bits with **flags 0x10** (continuation); the final message
has **host-request flag 2**. This follows the masked replacement in
`MessageChangeMessageFlags` (`0x1973081a8`), not an assumption that every piece
has flags `2|0x10`. The guest appends block-buffer references until complete.
Only the completed emission retires the guest frame/UUIDs and receives the normal
guest acknowledgment. A large IDR cannot be sent as one queue entry merely
because the native reply queue has 256 KiB capacity.

### Admission, retirement and errors: additional 27.3 evidence

`paravirtualizedVideoEncoder_forgetPendingFramePixelBufferByUUID`
(`0x1970909bc`) records **two independent Booleans**:
`PVEncodeFrameDidComplete` and `PVFrameWasEmitted`. It removes the retained
`PVPixelBuffer` dictionary entry only when both are true (`0x197090a68`–
`0x197090a94`). The successful synchronous `efrm` path marks the first
(`0x197091610`–`0x197091620`); `Eemt` UUID/UUID-array handling marks the second
(`0x19708dcb0`–`0x19708dcf4`). Thus even output racing ahead of admission must
not lose the source lifetime. Our host ledger must tolerate either order.

The guest reads **both** `,err` and `,inf`, then a nonzero error takes its local
null-sample completion path (`VTEncoderSessionEmitEncodedFrame` call at
`0x197091944`). **Do not additionally emit a second terminal `Eemt` for a frame
rejected synchronously.** Once we reply success/asynchronous admission, a later
failure must be settled by exactly one `Eemt`, with original token and source
UUID, error/drop flags and no sample as appropriate. Reply loss, partial
acceptance or an ambiguous transport failure must not be silently retried as a
new frame. The host model exercises both arrival orders and holds the
surface credit until synchronous admission and final emission are observed
and the `Eemt` acknowledgment arrives.

| Error layer / binary evidence | Value / interpretation | Verdict |
| --- | --- | --- |
| Support setup failure `0x1a7f27a54` | **-19090** (`0xffffb56e`) if discovery/open/notification setup leaves no usable connection. Not an Iris firmware error. | `ours-OK`: observed constant; runtime failure cause `unknown` |
| Malformed inventory branch `0x1973134dc` / `0x197313500` | **-19093** (`0xffffb56b`) for bad array/record shape. | Nonempty native schema `ours-missing` |
| Guest frame dimension/no-IOSurface rejects | Cold paths `0x197318398`, `0x1973183d4`, `0x197318410` call shared helper `0x197093a84`, which supplies **-12902** (`kVTParameterErr`). | Input validation/reply mapping `ours-missing` |
| Host method dispatch fallback | Invalidate `0x19711f2b0` / `0x19711f2b8` use **-12782 / -12780** for missing method/object paths. These are private framework fallbacks, not a native codec error taxonomy. | `ours-OK`: observed constants only |
| Protocol / frame status | Signed32 `,err`; frame admission also has UInt32 `,inf`; output has UInt32 `,efl`. IOKit `IOReturn`, selector-3 scalar status and these protocol statuses are separate channels. | Encoder mapping `ours-missing` |

Proposed native E2 status mapping uses SDK-defined `kVTPropertyNotSupportedErr`
(-12900), `kVTPropertyReadOnlyErr` (-12901), `kVTParameterErr` (-12902),
`kVTInvalidSessionErr` (-12903), allocation (-12904), encoder malfunction
(-12912), and encoder temporarily unavailable (-12915). This is **design**,
not a claim the Apple PV transport chooses each of those for Iris. Preserve
the internal HFI error separately; do not leak `-19`, a model `Status` ordinal,
or decode-specific -12909/-12910/-12911 as the encoder status mapping.

### Flush, invalidate, release and cancellation

| Event / symbol | Observed contract and required invariant | Status |
| --- | --- | --- |
| `VTCompressionSessionCompleteFrames` → `ParavirtualizedVideoEncoder_CompleteFrames`, `0x197091a24` | **`ecfr`**, `,pts` CMTime cutoff, synchronous `,err`. Reference host handler at `0x19711dadc` calls encoder CompleteFrames. Retire eligible pending frames and complete their emissions; do not equate this blindly with permanent Iris CLOSE. | `ours-missing` |
| `VTCompressionSessionInvalidate` → `ParavirtualizedVideoEncoder_Invalidate`, `0x1973176a8` | **`einv`**, synchronous reply; reference handler `0x19711f1f4` invokes encoder invalidation. Must prevent further submissions and account for outstanding work and callbacks. | `ours-missing` |
| `ParavirtualizedVideoEncoder_Finalize`, `0x197317870` | Sends **`-enc` one-way**, removes UUID handler and releases object state. Distinct from `einv`. | `ours-missing` |
| Host session removal, `vtParavirtualizationInvalidateHostEncoderSessionAndRemoveItFromHostSession`, `0x196ff71b0` | Calls **HostEncoderSessionInvalidate** and **CompleteInvalidate** before removing session from dictionary. | `ours-missing` |
| `VTParavirtualizationHostEncoderSessionInvalidate`, `0x1971211ac` | Marks invalid, invalidates reply clerk and serializes shutdown on encoder dispatch queue. | `ours-missing` |
| `...CompleteInvalidate`, `0x1971212e4` | Waits for pending frame/tile dispatch groups; contains diagnostics for pending emit calls. A scalar acknowledgment alone does not prove quiescence. | `ours-missing` |
| Frame/error completion | `Eemt` corresponds to decode's `Demt`; `einv` corresponds to `dinv`. Errors, dropped frames and teardown must retire each accepted token/UUID exactly once, even without sample data. | `ours-missing` |
| Per-frame cancel | No decoder-style **`dcan` → `ecan` equivalence** is established in the inspected encoder dispatcher. Decode `dcan` is not evidence for an encoder cancellation opcode. Exact independent cancel API/wire behavior is **not established**. | `unknown` |
| Client close / guest death / timeout | Must quiesce native session, discharge surfaces and credits, reject stale UUID/reply IDs, quarantine held DMA on unproven firmware shutdown. Current client close only destroys a decoder session. | Production bridge `ours-missing`; synthetic model audited below; behavior under real client death `unknown` |
| Optional passes / tiles | `BeginPass` / `EndPass` use `ebps` / `eeps`; tile and multi-image handlers also exist. Do not advertise these before implementing or explicitly rejecting them. | `ours-missing` for explicit bounded-E2 rejection policy; optional support `unknown` |

The observed Apple host uses separate queues, reply tracking and pending-frame
groups. E1's single bounded synthetic transaction cannot serve as E2's session
lifecycle without a new ownership/state model. In particular, Iris DRAIN/LAST,
STOP/CLOSE, VT flush cutoff, `einv`, `-enc`, `Eemt` acknowledgments and UUID
deregistration are different events. The mapping and timeout policy are
**`ours-missing`**, not implied by the successful resident-core E1/decode handoff.

The 27.3 `ecfr` guest serializes the supplied CMTime unchanged
(`0x197091ad0`–`0x197091af0`), and the host reads/passes it through
(`0x19711db84`–`0x19711dbc0`). It is **not** a frame count. The local SDK's
`VTCompressionSession.h` specifies completion **up to and including** a numeric
cutoff, or **all pending frames** for a nonnumeric cutoff. This supplies the
semantic interpretation; the binary verifies that no alternate PV cutoff
encoding intervenes. The model uses exact rational comparison at a finite
cutoff and treats a nonnumeric CMTime, including invalid, as a request for all
frames pending at dispatch.

At `0x197317748`–`0x197317758`, guest `einv` completion clears the callback
session pointer under lock even when the reply reported an error. Consequently
the safe host rule is to settle all accepted frames **before replying to
`einv`**. An early reply can make a later `Eemt` unable to complete its public VT
token. This is the encoder counterpart of the ordering fixed for decode in
`a426ce70`, with direct encoder evidence rather than a renamed decode opcode.
The host's `CompleteInvalidate` waits for frame/tile dispatch groups at
`0x197121340` / `0x197121518`, with repeated diagnostics while emissions remain
pending. Neither scalar transport success nor STOP by itself joins those groups.
`-enc` removes the guest UUID handler (`0x197317a04`); late output must not be
sent after that lifetime ends. `-enc` also needs to clean up creation/start
failures or missing `einv`. The model stops new work and discharges accepted
frames locally after the shutdown fence when the guest handler is gone.

Timeout constants are also recoverable: at `0x19735c050`, codec-operation reply
timeout is CMTime **10/1 seconds**; default reply timeout at `0x19735c068` is
**11/10 seconds**. `efrm` and `ecfr` use the former; `+enc` and `einv` use the
latter. A long HFI cleanup or waiting for a guest `Eemt` reply cannot run in
selector 3 or under the client lock. The model exercises both windows with a
scripted clock, expires the pending reply and retains DMA backing when CLOSE
is unconfirmed. A timely CLOSE permits reclaim even if the transport later
times out.

### Iris VPU 3.5 mapping and admission policy

The actual portable encode implementation is
[`VideoEncode.h`](../../package/PianoVideo/VideoEncode.h) and
[`VideoEncodeSession.h`](../../package/PianoVideo/VideoEncodeSession.h), driven
by [`PianoVideo.cpp`](../../package/PianoVideo/PianoVideo.cpp). There is no
`PianoVideoEncode.cpp` or `PianoVideoVTHost.h` at this revision. The existing
native VT header exposes decoder operations only. This mapping describes a
future encoder worker. The verdict column distinguishes existing primitives,
the host model and remaining native integration.

| Verified Apple operation | Proposed Iris/native action | Verdict |
| --- | --- | --- |
| `encs`, `+enc` | Boot-gated numeric AVC inventory; validate selected host ID/codec/version=6; allocate UUID/phase/reply/credit ledger and return host version/info. No synthetic E1 run or recursive VT host encoder selection. | Empty production inventory and modeled gate/wire peer `ours-OK` |
| `esta` | Validate active dimensions; establish session configuration. Reserve the **same exclusive owner** used by decode/E1 before HFI use; reject a busy owner without modifying it. Acquire on explicit prepare or the first valid frame. | Geometry/owner primitives and modeled start `ours-OK` |
| `eset`, `emul` | Stage settings transactionally before START. AverageBitRate → `PropTotalBitrate` **0x0300013b**, RAW port 2; frame rate → Q16 `PropFrameRate` **0x0300010c**, BITSTREAM port 1; GOP → **0x03000146**, RAW. High/5.0 → HFI enum **4/14**, not SPS values 100/50. Reject dynamic changes not actually supported. | Static E1 setters and modeled VT staging `ours-OK`; live changes unsupported |
| `ecop`, `esup`, `esav` | Report only implemented properties, exact types/access modes and current values; include truthful `UsingHardwareAcceleratedVideoEncoder`, `AllowFrameReordering=false`, bounded profile/level/rate settings. The bounded property set excludes multipass, color conversion and arbitrary profiles. | Modeled replies `ours-OK` |
| `epfr` | OPEN / codec AVC=2 → input config/capabilities → ARP(type9,port0) → VPSS if nonzero → START RAW(2) → output config/capabilities/internals → START BITSTREAM(1) → four output buffers. Prepare is idempotent at the VT layer; never reset an active decoder. | Proven E1 sequence `ours-OK`; reusable VT prepare implementation `ours-missing` |
| Host `Epba` | Negotiate `420v` IOSurface attributes and active size before frame admission. Source pitch remains IOSurface metadata; destination RAW stride/scanlines come from `Geometry`. | Synthetic surface model `ours-OK`; real read-side lease/attributes `ours-missing` |
| `efrm`, `,fpr` | Validate/pin source and retain original token/UUID/timing; copy rows on worker, queue RAW type2/port2, apply per-frame ForceKeyFrame through `PropRequestSyncFrame` **0x03000145** (enum1) before that input. Keep four RAW slots and bounded software credits. A header constant/startup setter is not a tested per-frame keyframe implementation. | E1 submit/copy primitives and modeled admission `ours-OK`; per-frame HFI changes `ours-missing` |
| Iris EBD and FBD → host `Eemt` | EBD releases RAW slot by slot identity (timestamp may be zero); correlate FBD via internal HFI timestamp, validate data offset/size and copy compressed bytes before requeue. Preserve guest token/UUID separately; emit once after required native ownership fences. | E1 FBD validation and synthetic out-of-order model `ours-OK`; production E2 ledger `ours-missing` |
| Host `Efds` / `Eemt` | Extract joined Annex-B SPS/PPS/IDR, build `avcC`/sample timing/dependency/format atoms, serialize, fragment to ≤0x4000 total bytes, await guest reply without stopping HFI polling. An `Efds` reply does not replace the format inside the first sample. | Modeled `Eemt` sample writer/transport `ours-OK`; stock reconstruction `unknown` |
| `ecfr` | Keep pumping/requeueing output; wait until eligible frames have completed emissions/ACKs. An empty flush is immediate. Do not STOP/CLOSE, release owner, clear format or synthesize a new GOP merely to answer a finite cutoff. | Modeled cutoff and wire reply `ours-OK`; nonterminal HFI progress `unknown` |
| `einv`, `-enc`, guest death | Stop new submissions; fence queued DMA with proven STOP BITSTREAM → STOP RAW → CLOSE/error cleanup; terminally settle accepted frames/UUIDs and join worker; reply to `einv` only then. Disconnected clients get local accounting, not callbacks to a dead port. Quarantine on unconfirmed shutdown. | E1 close fence and modeled lifecycle/deadlines `ours-OK`; production bridge `ours-missing` |
| `ebps`, `eeps`, tile/multi-image/multipass families | Explicit bounded-E2 unsupported response with no DMA/state mutation; do not advertise capability. Inventory/properties must agree. | Modeled rejection `ours-OK`; optional families outside the envelope |

**Concurrency decision:** first E2 is **single owner across AVC decode, HEVC
decode, E1 and E2**, using `gNativeState`/`stream::Owner`; independent user
clients do not create independent firmware owners. If decode owns the core,
reject encoder prepare/start as temporarily unavailable. Never cancel or
reconfigure decode to admit encode. While E2 owns it, decode is busy until
clean join; a failed CLOSE retains the arena and poisons admission. Inventory
describes implemented capability, not momentary idleness. This preserves the
existing admission invariant, not a guarantee simultaneous playback will be
available during opt-in encoding.

Do not infer concurrency from Linux's maximum 16 sessions or four VPP pipes.
Those are hardware/firmware capacities, not proof our singleton queues, arena,
interrupt pump and teardown support mixed sessions. A concurrent design and
its resource/QoS accounting remain **`unknown`** and are not needed for this
first single-owner contract. The supplied 480p/1080p E1→AVC reuse proves
sequential handoff only. Keep E2 OFF for daily use so normal decode admission
does not change. Proposed AVC envelope is 480p/1080p30 at the qualified fixed
settings first; 720p, 60 fps and generalized settings need their own evidence.

## Gate G2 — IOSurface input read-lease and layout contract

This section retains the earlier requirements and resource oracle. The
current branch implements the 1080p copy path described in the
[current branch audit](#current-branch-audit). The direct read-only SMMU
importer remains a separate design.

This is a host-only specification, checked against the native decode sources
and the 27.3 findings already recorded above. The new
[lease model](../../package/PianoVideo/tests/VTEncodeG2Lease.h) and
[resource/cache oracle](../../package/PianoVideo/tests/vt_encode_g2_lease_host.cpp)
contain no Apple implementation, private selectors, payloads or runtime driver
changes. Their `Op` values name obligations for a future adapter; they are
**not IOKit selector numbers**. Production G2 remains **`ours-missing`** and
its real lock/fence/authorization behavior remains **`unknown`**.

### Exact transport path and the remaining source-access boundary

1. The client passes a `CVPixelBuffer` to `VTCompressionSessionEncodeFrame`.
   A buffer without an IOSurface cannot use this bounded PV envelope. Apple's
   guest frame method checks active dimensions, retains the pixel buffer in a
   UUID ledger, and obtains its IOSurface; see the pinned addresses above.
2. Selection can run the encoder bridge in the caller's process or through
   `VTEncoderXPCService` and `VTRemoteCompressionServer_ServiceConnectionHandler`.
   The XPC launcher and its static PV user-client sandbox allow are established;
   the precise per-application selection, remote pixel-buffer serialization,
   IOSurface rights transfer and effective owning task are **`unknown`** here.
   Do not assume that the original application's task is the PV connection task.
3. The selected PV guest sends ordinary `efrm`: `,frm`, `,pts`, `,dur`,
   `,uui`, optional properties/attachments, plus **one sideband IOSurface ID**.
   Support opens `AppleVideoToolboxParavirtualizationDriver`, type 0, uses
   selector 0 for shared send/receive mappings and 1 for UUID registration,
   then selector 3 with message length plus five ID slots (four zero for this
   envelope). The ID is neither a user pointer nor a physical/IOVA address.
4. [The user client](../../package/PianoVideo/vt/PianoVideoVTParavirt.cpp)
   bounds/snapshots the message, checks 32-bit surface IDs and passes the
   connection's owning task plus IDs to
   [the host](../../package/PianoVideo/vt/PianoVideoVTHost.cpp).
   Production dispatch currently handles decoder sessions and empty `encs`;
   it has **no `efrm` source lease or encoder worker**. This is the exact end
   of the implemented path, not an implied call to a native encoder.
5. The designed worker must resolve the surface through authorized task/shared
   rights, retain the object/backing, synchronize producer access, snapshot and
   revalidate its metadata, then prepare/map for reading. Its copy-first path
   feeds guarded native NV12 RAW to `VideoEncodeSession`'s HFI transaction.
   Apple's reference host instead reconstructs a `CVPixelBuffer` with
   `CVPixelBufferCreateWithIOSurface`; that is userspace reference behavior,
   not a kernel facility we can call from PianoVideo.
6. RAW `BufRaw=2`, `PortRaw=2` input returns via EBD; BITSTREAM `BufBitstream=1`,
   port 1 returns via FBD. EBD validates slot/index, IOVA, capacity and session
   ledger; its timestamp may be zero. The guest token/UUID stays separate from
   HFI correlation. Host `Eemt` and its guest ACK settle encoded output through
   the existing selector-4 queue-drain mechanism. Neither synchronous `efrm`
   admission, FBD nor selector 4 alone is a source DMA fence.

Unsupported input is rejected **before admission/DMA** with the bounded
unsupported/parameter error contract and truthful `Epba` attributes. The caller
can select a software encoder or convert into a negotiated buffer. This does
not establish automatic VideoToolbox software fallback after an accepted frame.
Production's empty inventory continues to prevent selection of this E2 peer.

### Decode comparison: reuse mechanisms, establish a separate lease

The native decoder SMMU-maps its **own guarded arena**, obtains a frame loan,
and CPU-copies active NV12/P010 rows into the guest's IOSurface. In
`lookupSurface`/`copyFrame`, the conventional lookup owns a handle and buffer
reference; `WriteLock=2` / `WriteUnlock=3` are the pinned **write** external
methods. `copyFrame` prepares a task descriptor with `kIODirectionInOut`, maps
it in the kernel, copies rows, cleans written destination cache lines with
`dc cvac` followed by `dsb sy`, unmaps/completes, unlocks and disposes references.
`vtsurface::Lease` tracks invalidate-56 and release-1 separately, including
partial failures; a borrowed IOSurface client must never be closed per frame.

The current default `copyFrameKernel` alternative retains the kernel surface
under the root table lock, checks its ID/plane/bounds at pinned 27.3 offsets,
maps the surface descriptor's allocation slice, copies/publishes, then releases
the mapping/prepare/object reference. It bypasses the conventional lookup and
write-lease path. Neither alternative installs the **guest IOSurface's pages**
in the VPU SMMU. Table-offset access and diagnostic foreign-client/owner lookup
are not a general encoder authorization or read-lock API. G2 must not silently
reuse them as one.

`a426ce70` supplies the cancellation pattern: fence success sends, stop native
work, discharge resources, settle each accepted token exactly once, and defer
the invalidate reply until worker cleanup. The decoder's `Demt`/`dinv` protocol
does not substitute for the encoder's `Eemt`/`einv` protocol. Real G2 requires
a separately verified read acquisition/release pair and producer synchronization;
**no read selector is inferred by renumbering the known write methods**.

### Layout, alignment and color policy

First admission is **linear, nonprotected, two-plane 8-bit `420v`, 640×480 or
1920×1080 at the bounded E1 settings**. `420f` has the same NV12 storage shape:
the layout checker accepts valid bounds for either range. Admission still
rejects `420f` until explicit range/color conversion or HFI signaling is
qualified. BGRA, three-plane YUV420, P010, tiled, UBWC/compressed, protected and
unknown layouts fail closed. No BGRA conversion or decompression is invented.
Matrix/transfer/primaries/range and propagating attachments need a tested policy;
unrecognized/incompatible color metadata is rejected in the model. The older
wire model continues to reject extra attachments entirely.

The source allocation is a checked slice of its retained descriptor. Plane
offsets are relative to that slice, not to a task VA or the entire descriptor.
For each plane, validate logical width (Y=`w`, UV=`w/2` chroma pairs), accessible
storage rows ≥ active rows (`h`, `h/2`), row bytes ≥ **`w` for both planes**, and
nonoverlapping extents. The checked last byte is
`offset + (storageRows-1)*stride + w`; subtraction/division bounds precede
multiplication so hostile 64-bit offsets/strides cannot wrap. The contract caps
the allocation at 64 MiB, checks descriptor offset/length independently, and
rechecks the immutable metadata snapshot under the acquired read access to
prevent preflight/lookup races. Storage rows are an adapter-proven accessible
extent; do not substitute padded rows for CoreVideo's visible plane height.

Copy-first accepts arbitrary valid guest strides/offsets, copies only active
samples and initializes **all** destination padding/page-tail bytes. Iris's
alignment applies to the destination, not to every guest buffer:

| HFI input geometry | 480p | 1080p | Status |
| --- | ---: | ---: | --- |
| Visible Y / UV rows | 480 / 240 | 1080 / 540 | `ours-OK`: existing E1 geometry and host checks |
| RAW Y / UV stride, bytes | 640 / 640 | 1920 / 1920 | `ours-OK`: 128-byte alignment |
| RAW Y / UV storage rows | 480 / 240 | 1088 / 544 | `ours-OK`: 32 Y-row / 16 UV-row alignment |
| RAW Y / UV offsets, bytes | 0 / 307,200 | 0 / 2,088,960 | `ours-OK` |
| RAW capacity, 4 KiB rounded | 462,848 | 3,133,440 | `ours-OK` |
| Coded AVC dimensions / bottom crop | 640×480 / 0 | 1920×1088 / 8 | `ours-OK`: 16×16 macroblocks |

“16-byte macroblock alignment” must not become a pitch rule: H.264 uses
**16×16 pixel macroblocks**, whereas this Iris input uses **128-byte pitch**,
32/16 storage-row padding, 4 KiB capacity rounding and the native arena's
16 KiB placement/invalid guards. The E1 `v131y12u-e1fix1` and
`v131y12u-e1-1080p` results prove these **native generated RAW** configurations,
not arbitrary IOSurface input. The matching HFI input descriptor uses the RAW
capacity, zero data offset and the correct active/configured geometry; never
send packed visible `w*h*3/2` in place of the padded RAW size.

### Read, mapping and retirement contract

**Copy-first is the initial design.** Resolve/retain → read-access acquisition
→ producer fence → locked metadata revalidation → descriptor
`prepare(kIODirectionOut)` → read-only CPU mapping of the checked allocation
slice → source cache synchronization for CPU reads → row copy/pad → publish RAW
cache/WC writes and barrier → release the temporary source map/prepare/read
access → reserve/queue the native RAW slot. The IOSurface object/UUID reference
remains until the accepted frame's terminal settlement. The source has **no
SMMU pin** in this route; the model's `PinRawSlot` tracks per-frame firmware
ownership of already resident native RAW backing. Releasing that pin at EBD
does not physically unmap the shared session arena or free its session backing.

The SDK `IOMemoryDescriptor.h` direction/readBytes contract defines
`kIODirectionOut` as memory output to an external device: the VPU reads it.
This does not request read-only CPU protection or enforce read-only SMMU PTEs;
those are separate requirements. The SDK `IOSurfaceRef.h` lock contract bounds
CPU access and exposes modification seeds. A seed comparison, a retained
object, `prepare`, or a `dsb` alone proves neither exclusive producer ownership
nor GPU/DMA completion. Wait for the actual producer and use the proper cache
ownership transition; do not discard dirty CPU producer data with an unfenced
invalidate or publish stale aliases over GPU-written data. Installed SDK header
inspection establishes API semantics, not a new 27.3 kernel-private ABI.

**Direct-read is a prospective alternative, exercised only as a specification.**
It additionally requires the exact padded Iris layout above, allocation-page
alignment, supported physical pages and an isolated bounded IOVA/guard aperture.
Pin every prepared page, map it **device-read-only**, clean CPU-produced bytes
to PoC as appropriate, publish page tables, complete TLB synchronization and
barriers before `HFI_BUFFER_INPUT` submission. Keep read access, descriptor,
surface reference and pin until validated RAW EBD (or stronger quiescence).
Current `VideoSmmu::pageDesc` creates **RW** leaves, and `VideoArena::extend`
maps the native arena; neither implements this per-IOSurface read-only importer.
The host adapter scripts permissions/page publication/TLB success; it does not
build or qualify that importer. An IOSurface ID must never be translated as a PA.

`ENCODE_FRAME_DONE` in the new model is a **logical terminal signal**, not a
claimed Apple/HFI opcode. It can arrive before RAW EBD; retirement waits for
both. EBD ends DMA input ownership, while encoded-output settlement ends the
guest's UUID/frame credit. Duplicate or stale callbacks cannot decrement either
twice. Keys contain the native owner session and an increasing frame serial;
the adapter must correlate validated HFI slot/IOVA returns to that ledger, not
assume firmware echoes the synthetic serial. Source-ID reuse alone never
identifies a frame. Terminal notifications are once-only; client death settles
locally without sending to a dead connection.

Pending cancel stops admission/submission and releases a never-submitted read
lease immediately. Submitted input waits for EBD or the ordered STOP BITSTREAM
→ STOP RAW → successful CLOSE fence; invalidate completion follows terminal
settlement and worker join. The model uses a **1,100 ms simulated cancellation
budget**, consistent with the existing E2 default reply model; it is not a
measured native teardown duration. Deadline expiry or a VPU/SMMU fault poisons
the shared owner and transfers unreleased mappings/pins/references to a visible
quarantine ledger. It must survive connection/task destruction. No timeout,
client death or STOP attempt proves DMA stopped. A separately proven full reset
can discharge quarantine, complete TLB invalidation and reopen admission.

Failed unpin/TLB sync, unmap, descriptor completion, unlock or reference disposal
keeps the outstanding obligation visible and retryable. Never clear a failed
obligation to make a leak count appear zero. Tests require zero resources after
normal completion, confirmed close or **proven** reset; during unconfirmed DMA,
retained quarantine is required safety containment, not permission to free it.
Adapter acquisition failures must report a known unacquired/rolled-back result;
an ambiguous HFI queue submission is explicitly different from rejection and
quarantines the still-pinned input rather than unwinding it as never submitted.

### Full G2 check table

Each `ours-OK` below names its scope; a host pass never closes a production row.

| Check / invariant | Evidence or required behavior | Status |
| --- | --- | --- |
| In-process guest → PV transport | Recorded 27.3 frame builder and selectors 0–4; one source ID | `ours-OK` (prior binary evidence) |
| XPC service route / sandbox | Recorded launcher, handler and static allow | `ours-OK` (prior binary evidence) |
| App/XPC rights and effective task | Real remote surface import, task/connection authorization | `unknown` |
| Real source lookup/read API | Retained authorized object/descriptor; no global scan/write-selector substitution | `ours-missing`; private read ABI `unknown` |
| Task, ID, snapshot race | Reject wrong task/ID, compare locked snapshot before prepare | `ours-OK` (host model); native bridge `ours-missing` |
| NV12 storage / range separation | `420v`/`420f` bounds accepted; only `420v` admitted | `ours-OK` (host model) |
| Other formats/storage | BGRA, planar-three-plane, 10-bit, compressed/tiled/protected fail before DMA | `ours-OK` (host model); runtime detection `ours-missing` |
| Color/range attachments and `Epba` | Honest supported range/formats; reject unknown metadata | Host policy `ours-OK`; real negotiation/mapping `unknown` |
| Dimensions/planes/bounds | 480p/1080p, two planes, byte widths, extents/nonoverlap, slice bounds, overflow/cap | `ours-OK` (host model) |
| Native stride/height/crop/capacity | 128-byte pitch, 32/16 rows, 16×16 coded alignment, checked padding | `ours-OK` (E1 primitives and host model) |
| Arbitrary guest stride copy | Copy active Y/UV, zero all RAW padding, source unchanged | `ours-OK` (host model); native read/copy integration `ours-missing` |
| Read descriptor and CPU protection | Prepare/complete Out balanced separately from CPU read-only map | `ours-OK` (scripted obligations); native adapter `ours-missing` |
| Producer/cache ownership | Real producer fence, source CPU synchronization, RAW publication before DMA | Ordering/failure oracle `ours-OK`; actual IOSurface/GPU fences `unknown` |
| Direct source SMMU import | Physical-segment validation, RO pages, isolated IOVA/guards, page-table clean/TLB sync | `ours-missing`; scripted obligation sequence `ours-OK` |
| Native arena vs source pin | Copy mode never pins source in SMMU; direct mode cannot unpin early | `ours-OK` (host model); runtime direct mapper `ours-missing` |
| Session backing / ARP | Core backing survives per-frame EBD; ARP retained until successful CLOSE | `ours-OK` (existing E1 and G6 model) |
| RAW EBD vs output/frame-done | Slot/session/IOVA validation; EBD fence separate from UUID retirement | `ours-OK` (E1/G2 models); E2 native ledger `ours-missing` |
| Refcount/mapping balance | Repeated ID/rewrite, shared reads, once-only unmap/unpin/release | `ours-OK` (independent host resource oracle) |
| Partial acquire / dispose failure | Unwind known acquired prefix; quarantine ambiguous queue submission and failed disposal; retry without duplicate unmap/unpin | `ours-OK` (host fault injection); runtime quarantine owner `ours-missing` |
| Pending / in-flight cancel | Pending freed promptly; submitted kept until EBD or proven STOP/CLOSE | `ours-OK` (host model); native E2 worker `ours-missing` |
| Death, fault/reset, bounded wait | No dead callbacks; poison on deadline/fault; no release without DMA-stop proof | `ours-OK` (host model); real reset proof `unknown` |
| Frame identity / teardown | Session+serial ledger, duplicate/stale rejects, join before ledger destruction | `ours-OK` (host specification); native enforcement `ours-missing` |
| Decode isolation | Same `stream::Owner`; busy encode touches no source/HFI/decoder state | `ours-OK` (host AVC/HEVC isolation checks) |
| Daily containment | No production edits; empty encoder inventory, both encoder boot settings OFF, `encs=0` | `ours-OK` (repository containment) |

The oracle checks each operation's prerequisites, independently counts references,
locks, prepared descriptors, CPU maps and DMA pins, and tracks a noncoherent
device view which is updated only by publication. It exercises 480p/1080p,
both completion orders, repeated IDs and rewritten contents, stale CPU data
after a simulated GPU producer, four shared read leases, each acquisition/disposal
failure, ambiguous queue submission, pending/in-flight cancel, client
death, deadline quarantine and proven reset. Busy encoder attempts preserve
the active AVC/HEVC owner's ID, layout and arena bytes; disabled publication
causes no source or owner mutation. Simultaneous **hardware encode+decode is
not advertised**: shared-owner rejection is the isolation mechanism.

## Earlier E2 host model

The [E2 contract test](../../package/PianoVideo/tests/vt_encode_e2_contract_host.cpp)
uses the production atom/plist codecs, guarded geometry/layout and
`stream::Owner` primitives. Its [wire helper](../../package/PianoVideo/tests/VTEncodeE2Wire.h)
and test peer script Iris, source surfaces, guest delivery, selector-4
wakeups and time. The scripted queue carries `Eemt` fragments. Synchronous
replies are handed to the test caller as typed wire bytes. This model predates the production encoder dispatcher.

| Gate | Host contract and evidence | Status |
| --- | --- | --- |
| G1 — publication and properties | The independent boot latch defaults OFF and also requires native readiness. E1 enable alone leaves the inventory empty and `+enc` fails with `kVTPropertyNotSupportedErr`. The enabled model publishes one numeric AVC record with the stable `com.unixnu.pianovideo.encoder` ID. The peer validates direction, request ID, UUID, parameter type/size, duplicate fields, sideband count and phase. `esta` sets dimensions once. `epfr` is idempotent and the first valid `efrm` can prepare implicitly. `eset` and `emul` transact before prepare, with rollback on errors. `ecop` reports fixed High/5.0, no reordering, simulated hardware capability and current numeric settings. `esup` reports types, modes and bounds. `esav` serializes the three settable numeric properties. | **`ours-OK`** (host model) |
| G2 — real source envelope | The original wire peer copies synthetic `420v` and rejects extra attachments/properties. The new G2 model specifies checked 480p/1080p NV12 storage, range/format rejection, copy-first vs prospective direct read, descriptor/cache/pin/refcount ordering, cancel/death/reset quarantine and decode isolation. | Layout/lease design **`ours-OK`** (host model). Real IOSurface/color negotiation **`unknown`** and production bridge **`ours-missing`**. |
| G3 — compressed sample | Version-6 `sbuf` carries the original rational timing, including invalid duration and epoch, plus `fdsc/extn/dict` using indices 49 and 105 and a plist `avcC/datv`. `sary/aray/dict` carries `DependsOnOthers` and non-IDR `NotSync`. The model uses four-byte BE NAL lengths, omits AUD/SEI/filler, preserves multiple slices within a scripted access unit and rejects mixed slice types and changed SPS/PPS. It omits unchanged format only after the initial emission and clears the cache at teardown. | **`ours-OK`** (host model). Stock 27.3 AVC reconstruction, including 1080 crop and attachment interpretation, is **`unknown`**. |
| G4 — fragments and credits | A 320 KiB synthetic IDR fills a scripted 256 KiB reply queue. Complete messages fit `0x4000`, with first-chunk token/status/UUID and remainder-only `,sbf`. The reader checks length, type, session, request and sequencing. Nonfinal flags are `0x10` and final flags are 2. Selector 4 resumes the blocked writer at the same offset. FBD returns and RAW-slot reuse progress under backpressure. Only the final acknowledged emission can return the frame credit. | **`ours-OK`** (host model) |
| G5 — completion and shutdown | Separate `PVEncodeFrameDidComplete` and `PVFrameWasEmitted` Booleans cover either arrival order. A synchronous `efrm` error carries `,err` and `,inf` and schedules no `Eemt`. `ecfr` covers inclusive finite and nonnumeric cutoffs, plus empty and prepared-only sessions. `einv` waits for accepted-frame settlement and STOP/CLOSE, including during a fragment wait. `-enc` and client death settle locally. The scripted 1.1 s default and 10 s codec reply windows expire late transactions and quarantine unconfirmed DMA backing. | **`ours-OK`** (host model). Nonterminal Iris flush progress is **`unknown`**. |
| G6 — shared owner | The model uses the same `gNativeState`/`stream::Owner` instance for AVC decode, HEVC decode, E1 and E2. Busy E2 requests preserve the running owner's ID and backing. Confirmed CLOSE permits sequential handoff. Failed CLOSE retains the arena and poisons admission in every direction until a scripted reset proves DMA stopped. | **`ours-OK`** (host model) |

The test envelope covers ordinary single-surface AVC frames. The model rejects
multipass, protected, tiled and multi-image operations. It gives each admitted
frame a unique synthetic correlation ID and retains four RAW slots and eight
frame credits. It uses FIFO delivery for remainder fragments, which carry no
per-fragment sequence number. The supported property replies cover the model's
fixed profile and pre-prepare bitrate, frame rate and GOP interval. Dynamic
settings, nonempty frame properties and an independent `Efds` exchange are
outside the implemented model.

The audited 27.3 private sample reconstruction path remains untested. The [installed-framework serializer test](../../package/PianoVideo/tests/vt_serializer_host.mm)
and the repository decoder reader cover their own paths. Real source negotiation still needs runtime evidence for `Epba`, IOSurface
producer synchronization and color handling. Real `ecfr`
progress needs a nonterminal Iris design. The E1 DRAIN/LAST evidence covers a
terminating transaction. Native application selection and sandbox reachability
also remain **`unknown`**.

## E1 observation status

The original scale-up plan is historical. **480p and 1080p30 are already
qualified for the supplied bounded ten-frame/2 Mb/s cases**; do not schedule
another 1080p run merely because this document's previous gate was stale.
720p30 retains static sizing/VPSS readiness but no supplied hardware pass.
60 fps remains unselectable through the existing RAM boot controls and
unqualified. The E1 fixed-batch 120-frame/256 KiB export limit is a diagnostic
limit; it is not an E2 lifetime/output contract.

The installed daily behavior stays `piano-video-enc=0`,
`piano-video-vt-enc=0` and **`encs=0`**. Even the qualified
`piano-video-enc=1` E1 runs returned no VT encoders.

## Current branch audit

E2 registers through the 27.3 PV encoder inventory on the same
`AppleVideoToolboxParavirtualizationDriver` / user-client type 0 and selectors
0–4 as the working decoder. The guest factory uses the host ID from the
inventory when it sends `+enc`. Encoder records carry a numeric `VTCodecType`.
Decoder records use an array of codec strings and retain their existing
capabilities and discovery behavior. AVC (`avc1`) publishes as
`com.unixnu.pianovideo.encoder.avc` with both encoder switches enabled.
HEVC (`hvc1`) publishes as `com.unixnu.pianovideo.encoder.hevc` only when
`piano-video-enc-hevc=1` is also present. The daily route still replies with
an empty encoder inventory. See the [user client](../../package/PianoVideo/vt/PianoVideoVTParavirt.cpp),
[decoder and host dispatcher](../../package/PianoVideo/vt/PianoVideoVTHost.cpp),
and [encoder wire codec](../../package/PianoVideo/vt/PianoVideoVTEncodeWire.h).

| Contract | Host evidence and scope |
| --- | --- |
| IOConnect and session validation | Selector 3 checks scalar bounds, snapshots up to 4 MiB, checks UUID ownership, and rejects out-of-range IOSurface IDs or nonzero IDs after zero padding on the enabled encoder route. One source ID is required for an ordinary `efrm`. The encoder checks typed fields, duplicates, direction, version, codec/host ID and phase. Output mapping setup publishes the reply queue only after mapping succeeds, so setup can retry after allocation or mapping failure. |
| NV12 input and color | The encoder uses an IOSurfaceRoot client for the owning task. Lookup and read-lock results must agree on the surface and layout before descriptor preparation or mapping. Both active planes must be linear, in bounds and nonoverlapping, with supported dimensions and `420v` format. Copies accept independent guest strides and zero the 128-byte-pitch Iris RAW padding. The source is unlocked and released before submission. Only the guarded native arena is mapped for Iris. E2 currently admits 1920×1080 at 30 fps. Runtime authorization, producer fences, cache ownership and protected/color metadata negotiation remain open. |
| Properties and forced IDR | Rate and GOP are validated and committed before preparation. The GOP is 1–300, bitrate is 100,000–40,000,000 bit/s for AVC High/5.0 and up to 25,000,000 bit/s for HEVC Main. A Boolean `ForceKeyFrame` is accepted in `,fpr`. The native submitter queues Iris `REQUEST_SYNC_FRAME` on RAW immediately before the selected RAW buffer, after a slot is available. The host rejects a forced frame if its corresponding output is a delta picture. Other per-frame options and extra attachments are outside the envelope. |
| Bounded output and format | HFI buffer returns are checked against the arena slot and copy capacity. The worker bounds returned bytes again, looks up the pending frame by native timestamp, and serializes four-byte NAL lengths, inline `avcC`/SPS/PPS or `hvcC`/VPS/SPS/PPS, original timing and dependency flags. The shim parses reassembled `Eemt` messages bounded to 16 KiB each. Public CoreMedia on 27.2.1 accepts both emitted configuration records and sample payloads. Private 27.3 PV reconstruction and application selection remain open. |
| Flush, cancel and abort | The host tests exercise inclusive finite and all-pending flush, drain/LAST/RAW-return fencing and resume. Invalidate stops admission, converts unpublished successful output to a terminal error, and retires accepted frames before replying while the guest transport is responsive. A partly published sample retains its payload through the rest of its fragments. A 1.1-second invalidate budget stops further emission attempts. One-way release and UUID deregistration mark the session abandoned and let the worker close without holding the selector for an HFI wait. Client close joins the worker and unwinds its buffers and surface client. A stalled native CLOSE can still run past the guest's deadline. |
| Iris and SMMU ownership | Decode, E1 and both E2 codecs acquire the same exclusive owner. The shim checks refusal in both directions, rejection without surface or HFI side effects, and handoff after confirmed close. STOP BITSTREAM, STOP RAW and CLOSE are exercised with a scripted HFI peer. Failed shutdown poisons admission and retains firmware DMA dependencies with the core. Apple client death and real fault/close timing require tablet evidence. |

Apple's public API defines the per-frame Boolean and the inclusive numeric
flush cutoff. [ForceKeyFrame](https://developer.apple.com/documentation/videotoolbox/kvtencodeframeoptionkey_forcekeyframe?language=objc)
and [CompleteFrames](https://developer.apple.com/documentation/videotoolbox/vtcompressionsessioncompleteframes%28_%3Auntilpresentationtimestamp%3A%29?changes=l_1_6&language=objc).

## Application selection and property contract (2026-11-29)

This host audit of the 27.3 selection path explains why enabling E2 alone would not give applications hardware
encode, and records the change that closes that gap. It is host evidence only. No tablet run has used it yet.

| Step, 27.3 evidence | Finding | Status |
| --- | --- | --- |
| Filter, `vtFilterRegistryItemByCodecTypeAndVideoEncoderSpecification` `0x197311734` | A PV record is dropped only for `AllowParavirtualizedEncoder=false`. `RequireHardwareAcceleratedVideoEncoder` keeps it, because the loader marks it hardware-accelerated. | `ours-OK` |
| Sort, `vtSortRegistryItemsByVideoEncoderRating` `0x1973121ec` | `VTRating` decides first. Our record has 400. Apple's software H.264 encoder has 200 and its software HEVC encoder has 0. With E2 enabled, every default H.264/HEVC session picks the Iris encoder first. | `ours-OK` |
| Fallback, `VTCompressionSessionCreateWithOptions` `0x196e01c30`–`0x196e01cfc` | If StartSession fails, VT releases the instance and tries the next candidate. Our `esta` admits only 1920×1080, so other sizes fall back to software. | `ours-OK` |
| Properties after creation | Errors reach the application and do not trigger a fallback. Apple's software H.264 encoder accepts the standard set applications send. The Iris encoder refused most of it (`AllowFrameReordering`, `H264_High_AutoLevel`, fractional frame rates, interval 0, BT.709 tags, `RealTime`). | **root cause**, fixed |
| HEVC profile filter `0x1973119a4` | Works only when the record has a `SupportedProfileArray`. The PV loader copies none, so a Main10 request still selects our HEVC record and then fails at `ProfileLevel`. | `ours-missing` (HEVC opt-in) |
| Remote or in-process encoder, `0x197311204`–`0x197311358` | The selector uses `VTEncoderXPCService` when encode-server mode is on. Otherwise it creates the encoder in the caller. Which mode each application gets is unknown. | `unknown` |

The property table in [the encoder wire codec](../../package/PianoVideo/vt/PianoVideoVTEncodeWire.h) accepts these values:

- `RealTime`.
- `AllowFrameReordering`, as a permission. The stream never reorders.
- `AllowTemporalCompression`. `false` makes every frame an IDR frame.
- `ProfileLevel`: `H264_High_5_0` or `H264_High_AutoLevel`, and `HEVC_Main_AutoLevel`.
- `H264EntropyMode`: CABAC.
- The three colour keys, BT.709 only.
- `FieldCount`: 1.
- `ExpectedFrameRate` from 1 to 60, as an integer or a real. Reals are decoded without kernel floating point and returned bit for bit.
- `MaxKeyFrameInterval`. 0 means no limit, and values are capped at 300.
- `MaxKeyFrameIntervalDuration`.

Native rate control stays at the qualified 30 fps. The programmed bitrate is the target × 30 / expected frame rate, so the delivered bitrate matches the target. `emul` applies the keys it knows and still returns NotSupported for unknown keys.

These remain refused:

- Main, Baseline and Main10 profiles.
- CAVLC.
- Colour spaces other than BT.709.
- Changes after preparation.

The emitted format description has no colour extension yet. The daily settings are unchanged.

`vtenc-probe` ([source](../../tooling/native/vtenc-probe.c), userland unit `vtenc-probe`) makes the tablet check runnable with the public API only:

- It lists encoders.
- It creates a session the way an application does and applies the application property set.
- It encodes IOSurface-backed NV12 or BGRA frames, optionally with a forced IDR.
- It decodes the output back.
- It prints one `VTENC` line per result.

Its build self-tests against Apple's software encoder on the build host.

## Repository verification

The [PianoVideo host suite](../../package/PianoVideo/tests/run-bringup-host.sh)
runs ASan/UBSan with `-Wall -Wextra -Werror`. It covers the production VT
dispatcher/worker with scripted IOSurface, IOConnect scalars and Iris
operations, the native HFI transaction with a scripted firmware peer, the
earlier E2 wire and G2 resource models, decoder lifetime and handoff tests,
and local CoreMedia framing for both codecs. The optional private sample
serializer leg is skipped on the installed framework because its entry points
are unavailable to the harness.

The arm64e PianoVideo kext build and import check against the 27.3
`kernel-k273-0070-s0001-native.macho` passed with 433 kernel imports, six
declared library imports and zero unresolved imports. The privacy diff scan
against `main` and the relative documentation link check passed.

## Fix-image gate

**HOLD (OWNER-1037).** Host validation covers the opt-in encoder bridge and
its error paths. The recorded E1 480p and 1080p30 passes cover bounded AVC
hardware self-tests. Before E2 RAM qualification can be considered complete,
verify the following on stock 27.3 in a separately authorized run.

- In-process and remote VT selection, `Epba` negotiation and authorized
  IOSurface reads from real producers, including synchronization and color.
- Reconstruction and decode of compressed AVC and HEVC samples through VT,
  with correct 1080p crop, frame timing, keyframes and parameter sets.
- Iris drain/resume, forced IDR, deadline and client-death behavior, plus
  confirmed teardown and sequential AVC/HEVC decode handoff.

Keep `piano-video-enc=0`, `piano-video-vt-enc=0` and `encs=0` for daily use.
