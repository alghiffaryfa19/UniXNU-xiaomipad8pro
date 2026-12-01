# B1 direct scanout and two-plane design

Goal #12 is to scan out the original fullscreen app IOSurface when Core Animation detaches it. The fullscreen desktop handoff
is enabled by default on the fixed internal flip profile. The existing `piano-dpu-direct-scanout=0` argument serves as the A/B control. The display publishes
`MaxNumLayers=1`. [NativeGopDisplay](native-gop-display.md) · [PianoDpu](dpu.md)

## Fullscreen desktop handoff

With `piano-dpu=2 piano-dpu-flip=4`, the new path admits a fresh, exact-panel slot 0 frame when that is the only active slot.
It requires the IOMFB layer-ready bit, a retired A830 watermark captured for that swap, and matching descriptor and IOSurface
unlock seed across the handoff. It accepts linear BGRA and verifies the explicit BGRA-compatible plane of `&BGA`. The display
engine pins and maps the backing into a guarded SMMU window, verifies CPU page
attributes, and cleans the backing before the flush. The live CTL, mixers and source split must match the single-plane plan.

The departing backing remains wired through the next confirmed frame latch. If latch state is unknown, both windows stay pinned
and the copy worker holds swap completion until the shadow latches. A supported fallback draws the current layers into the
shadow. If an unsupported slot move or an unreadable layer prevents that, the last complete image stays visible. Blanking,
panel sleep and the explicit 60/120 Hz mode selector settle to shadow first. Autonomous `piano-dpu-refresh=auto` uses the shadow
path, since its timer can request a timing change outside the display worker. `machdep.piano_dpu_direct_scanout` reports
confirmed hits and fallback decisions with refusal counts.

### A830 producer lease

PianoA830 answers the kernel-only `native-adreno-display-lease` request for the current IOSurface descriptor and unlock seed.
It prepares the descriptor, matches its physical pages to one writable imported BO, and refuses ambiguous aliases. With the
ring issue lock held, it requires a current producer and reset epoch, completion covering the swap, and completion of the
latest issued fence. The VM marks the BO leased before submissions can issue again. This is a whole-ring proof. The
per-allocation write targets in upstream Adreno740's `surfaceFenceProgress` are a separate refinement.

The base submit ABI lists indirect buffers. Manifest accesses are advisory. Work from a connection whose GPU window can
reach the BO retries until retirement, as does any unscoped submit. New aliases, unmapping and cache-mode changes are
blocked while leased. A pending writer asks the display worker to return to shadow. The worker also detects producer
close, WindowServer exit, and reset while swaps are idle. The DPU rechecks the retained lease after wiring and after the latch.
Final release clears the exclusion once the old window can no longer fetch. Last display-client close, blanking, mode transitions, and stop use the
same shadow handoff. Ordinary flip and copy remain available for refused frames outside an active direct handoff.

Detached app surfaces and hardware overlays need the additional evidence and fallback support in the design below. The host
tests exercise simulated frame latches and DMA backing ownership. Tablet qualification remains open.

## Admission and visible fallback

The IOMFB request has four slots. Each changed bit replaces its slot or clears it when the incoming surface is null. Each
clear bit preserves the previous slot. Apply the entire change before resolving roles. In `20261117-flash2242` swap 1952
turned slot 0 off, moved the fullscreen `&BGA` desktop to slot 1 and put `420v` video in slot 2. The fixed slot mapping
treated the desktop as cursor input and ignored the video. A missing slot 0 must never erase a visible frame.
[Admission model](../../package/NativeGopDisplay/GopDirectScanout.h)

| Opt-in mode | Required layer roles |
|---|---|
| `MaxNumLayers=1` | One detached, opaque RGB surface covering exactly 3200×2136 at the origin in both source and destination. Require `0x1000` in the incoming CA detach flags, before translation to IOMFB flags. Any of the four slots can carry the plane. |
| `MaxNumLayers=2` | Allow a single detached fullscreen surface or one opaque fullscreen base and one premultiplied overlay above it in verified Z-order. At least one surface must be detached. Base and overlay can arrive in either slot order and must use distinct backing identities. |

Every direct surface requires identity geometry, matching SDR color, an unscaled and in-bounds integer rectangle with even
coordinates and extents, and a linear four-byte plane. BGRA accepts zero or one explicit plane. `&BGA` requires exactly one
explicit plane proven to hold linear pixels. Pass its plane-0 offset and pitch to scanout as BGRA. Pitch and offset use
64-byte alignment, pitch fits the 16-bit SSPP field, and the final pixel and fetch margin fit the allocation and guarded
SMMU window under the existing flip policy. Each plane requires a retired GPU producer fence tied to the backing and seed.
Verify the backing page attributes for either cache mode. Write-combined pages require an initialized clean epoch and
barrier. Write-back pages require a completed clean after producer retirement. Missing layout, color, fence or visibility
proof refuses the entire direct request.
[DPU validation and SMMU mapping](dpu.md)

A refusal can switch only to a ready composited image for that exact swap revision, including every active layer in its
current role. Otherwise keep the last confirmed scanout, or the initial visible target during bootstrap. Keep the shown and
pending backings pinned. Publish the new frame and retire the old backing only after its matching latch is confirmed.
A timeout with unknown hardware state keeps both pinned and blocks further presentation until readback or a confirmed
revert settles it. This contract needs a compositor fallback that can consume every requested role and format. The
existing slot-0/slot-1 composition path cannot supply that guarantee on its own.
[Swap state and latch model](../../package/NativeGopDisplay/GopDirectScanout.h)

## SM8750 DPU 12.0 contract

The panel route uses one video CTL, LM0 at `0x44000` and LM1 at `0x45000`, with VIG0 and VIG1 fetching 1600 pixels each.
Read back this exclusive topology and the base stage before enabling. The model accepts the background selector or a
verified foreground stage, with the overlay immediately above it. The saved survey used foreground register index 5 on
both mixers, which puts the overlay at index 6. [Panel survey](dpu.md)

| Pipe pair, left then right | DPU-relative bases | Fetch and pipe active bits | CTL flush bits |
|---|---|---|---|
| VIG0 + VIG1, base | `0x4000`, `0x6000` | 16, 17 | 0, 1 |
| DMA0 + DMA1, first choice | `0x24000`, `0x26000` | 0, 1 | 11, 12 |
| DMA2 + DMA3 | `0x28000`, `0x2a000` | 2, 3 | 24, 25 |
| VIG2 + VIG3 | `0x8000`, `0xa000` | 18, 19 | 2, 18 |

Lease each required pipe exclusively. DMA4/5 stay reserved by this model. Intersect the overlay destination with
`[0,1600)` and `[1600,3200)`. Advance source X by the matching destination delta. For a split, the two source widths must
sum to the original width with no shared pixels or gap. The right pipe uses the pair's panel X coordinate in `OUT_XY`.
Both mixers select the same ordered pair for a split. A wholly left or right overlay uses only that half's pipe and mixer.
The SSPPs use one linear rectangle each and enable pixel alpha only for the overlay.
[Geometry and pipe planner](../../package/PianoDpu/DpuOverlayPlan.h)

On v12, use `LM_BG_SRC_SEL` at LM `+0x14` and foreground `FG_SRC_SEL` at `+0x44 + 0x30 × index`. There are two byte
selectors per stage with `0xc0` for no source. The base split is `0x4140`, DMA0+DMA1 is `0x0100`, and an unused stage is
`0xc0c0`. The blend-op word at `+0x40 + 0x30 × index` is `0x100` for an opaque foreground or `0x600` for
premultiplied foreground over the base. The 10-bit constant alpha word at `+0x48 + 0x30 × index` is `0x03ff0000` for
each. `LM_OP_MODE` bit 31 marks the right mixer. The model provides equivalent pre-v12 `CTL_LAYER` and `EXT1..4` words for
comparison only. DPU 12.0 programs stage selection through the LM crossbar.
[Upstream CTL register change](https://lkml.iu.edu/hypermail/linux/kernel/2506.2/04706.html)

Replace `CTL_FETCH_PIPE_ACTIVE` at `+0xfc` and `CTL_PIPE_ACTIVE` at `+0x12c` with `0x00030000` plus the new overlay
bits. `CTL_LAYER_ACTIVE` at `+0x130` is `0x3`. Flush once at CTL `+0x18` with base `0x000200c3` (VIG0/1, LM0/1 and
CTL), plus the arriving and departing SSPP flush bits. Teardown writes empty overlay selectors and replaces the active
masks with the VIG-only image in the same transaction. For a full DMA0/1 overlay this gives a teardown flush of
`0x000218c3` and a latched fetch and pipe mask of `0x00030000`. Keep INTF, DSC, MERGE_3D, PCC and panel timing outside
these writes.
[Register and transition model](../../package/PianoDpu/DpuOverlayPlan.h)

Register facts were checked against the Linux SM8750 catalog and `dpu_hw_ctl.c`, `dpu_hw_lm.c` and `dpu_hw_sspp.c` at
`b5100d5f2e0bb80e1191d521a48596674608eb3d`. The model code is GPL-2.0-or-later and was written from those facts.

## Installed `detach-diag` gate

1. On frozen installed `v13.1y12w`, run the observation-only `detach-diag` control at the original 60 fps. Record successful
   positive samples over drawable reuse and across windowed/fullscreen, pointer visibility and overlay transitions. Keep
   display capabilities and the installed scanout configuration in their control state.
2. Correlate monotonic time, frame, IOSurface ID and seed with raw `IOSurfaceGetDetachModeCode`, raw
   `displayCompositingInternalStatus`, real FourCC, plane/offset/pitch/allocation, effective color, geometry, opacity,
   cursor and visibility. Decode CA, server and display reasons from bits 0–15, 16–31 and 32–47. Capture the incoming
   detach flags (especially `0x1000`) and accepted IOMFB slots, rectangles and flags for the same candidate where
   observable. `0x002200070017` would show the ordinary layer-count rejection for that attempt. An earlier rejection
   needs its own identified condition. Zero, stale or missing values leave the gate open.
3. Establish original versus submitted versus displayed IOSurface identity with separate GPU completion and DPU latch
   evidence. Before enabling, qualify real producer ordering, cache/page visibility, SMMU guards and reuse after
   retirement. Demonstrate visible fallback and clean latch/revert in attended RAM tests across cursor and Z-order
   changes, fullscreen/app exit, color, screenshot and sleep/wake. Require optical continuity, no DPU faults or
   underruns, a qualified bandwidth vote, and active thermal protections. Installed enablement requires its own
   qualification after RAM.
   [Presentation feedback](presented-time.md) · [Cache-clean qualification](dpu-m2-analysis.md)
