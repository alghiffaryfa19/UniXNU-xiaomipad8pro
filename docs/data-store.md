# The Data store: format, the store guard, flatten, plugin staging

## Installed baseline (2026-11-27)

Both disk boots of **v13.1y12q** resumed and verified the owner's 200 GiB Data store on `linux_data`. M4 concurrent mode
was active during the second boot and is enabled by default after Data mounts. M5 stays opt-in on `main` with
`data-store-write-back=0` and `data-store-queue=0`.
[November 27 results](results-2026-11-27.md) · [Support status](STATUS.md#known-gaps) · [27.3 line](k273-line.md#current-line-2026-11-27)

The installed system's Data volume is `package/NativeRamBlock`: a RAM **seed** (the payload's `scratch-data.img`) plus a persistent
**store** of the pages the system changed, in a 200 GiB window over `linux_data` served by `package/NativeUfs`
(`data-store-part=linux_data`, LBA 71859642; `native_ufs_store_open/read/write/sync`).
[Whole-disk layout](persistent-boot.md#138-the-whole-disk-layout-the-root-on-linux_rootfs-the-owners-data-grown-over-linux_data-2026-11-14)

### Historical store guard bring-up (2026-11-11 to 2026-11-14)

Before the 2026-11-14 layout, the store window was at the end of `linux_rootfs`. Before the guard, booting with a different seed
silently re-initialised the store (`Data store state 3`, fresh). A rebuilt Turnip plugin, a staged file or a RAM test image with
another seed dropped every Data change. The store at the old place had generation 10 at the install. The `esp-daily-macos` /
`esp-gpu-macos` collection and seed `aced5bf9…` belonged to the retired 27.0.1 line. Section 7 records the original experiment.

## 1. The pieces

| | What | Where |
|---|---|---|
| seed | packed `DBRDISK1` disk (12 GiB logical in the original example; the installed seed is 200 GiB), with its nonzero pages kept in RAM (`SeedDisk.h`) | `EFI/UniXNU/Payloads/scratch-data.img` on the ESP or in a RAM image |
| seed identity | `SeedDisk.h seedIdentity`: SHA-256 of `SHNGSEED2`, the size and every nonzero page with its index (plain SHA-256 of the disk up to 2 GiB). `tooling/persist/common.py seed_info` computes the same; checked on the then-installed seed (`aced5bf9…`) with `Test/seed-identity.cpp`; the installed seed is now `9bd6f902…` | the store header; printed as 8 hex digits |
| store window | current: 52430401 blocks of 4096 bytes (200 GiB), first LBA **71859642** in `linux_data`; the retired 12 GiB example was W = 3145825 blocks at LBA 68119455 in `linux_rootfs` | LUN 0 |
| `data-persist` | 0 off; 1 read only (NativeUfs refuses every store write); 2 read-write (direct mode) | boot argument |

In direct mode (`data-persist=2`, `DirectDisk.h`) a changed page lives only in the window. A page whose bitmap bit is set is read
from the window, any other page from the seed (or as zero). Writes go to the window with FUA: first the run of pages, then the
bitmap blocks that gained bits, both before the write completes.

### Concurrent direct I/O

`data-store-concurrent=1` opts a read-write direct store into up to eight concurrent requests, each with its own
stage (128 KiB by default). The startup line `NativeRamBlock: Data I/O mode … depth …` reports the mode and the allocated depth.
An omitted argument or `=0` uses the single gate. If stage allocation stops early, concurrency uses the available
depth. A failed commit-lock allocation falls back to the single gate.

Read requests can share page ranges. Writes hold their entire 4 KiB page range exclusively, including 512-byte partial
updates. Every data write uses FUA. The bitmap publisher can merge runs that have already completed data FUA, with
one FUA write per affected bitmap block in that group. A writer never waits for a batch to form. Readers see each new
bit after its bitmap write succeeds, and the request completes after all its bits are durable. Overwrites of present
pages send only data FUA. Interrupted multi-page writes can leave a partial update, as with the single gate.

Synchronization fences admission and drains prior admitted requests. A successful fence requires no extra device
flush because data and bitmap writes complete with FUA. Sleep drains before the existing store cache sync and holds
new requests until wake. A failed sleep sync reopens admission and vetoes UFS suspend. Stop closes admission and
drains before releasing storage. A write failure latches state 5 and closes further writes for the boot. A stage that
the controller may still DMA into or out of stays quarantined until reboot.

For same-boot A/B after booting with `data-store-concurrent=1`, root can set `machdep.piano_data_concurrent` to 0
for the single-gate control or back to 1. A diagnostic boot with `data-store-concurrent=2` prepares that same switch
and starts in the single-gate control, including the Data mount. See the [M4 procedure](drivers/data-store-m4-m5.md#first-ab-on-the-bound-store).
The switch drains I/O first and refuses after a write failure or DMA quarantine. Switching from single-gate to
concurrent also refuses a store degraded by a read failure. `sysctl machdep.piano_data_io` reports the active mode, stage depth, maximum inflight requests, requests
that waited in stage/range/fence admission, and successful bitmap publications. These counters reset when the mode
changes. Since 2026-11-25 it also ends with the store window's device commands since boot (`store_rd=OPS/USus
store_wr=... store_sync=... store_max=USus`, not reset with the mode). The single-gate wait counter excludes lock contention. Open, seed/window binding, read-only probes, the
volatile fallback and flatten use the same paths and on-disk bytes in either mode.

### Larger direct I/O runs

`data-store-large-io=1` opts an open read-write direct store into 1 MiB stages in single-gate and concurrent modes.
The driver allocates each stage before publication, aligned to 16 KiB, and falls back to 128 KiB per stage if allocation
fails. The startup log reports how many large stages were allocated. NativeUfs checks every 4 KiB DMA address against
the controller's reach and uses up to 64 PRDT entries of up to 256 KiB each. An ineligible 1 MiB mapping uses the
existing 128 KiB subdivision and slot bounce as needed. A contiguous, fully present 4 MiB read or overwrite can use
four data commands instead of 32. First-touch data uses FUA before bitmap FUA. In both opt-in modes, a bitmap update
uses the request stage as its snapshot and publishes each block in memory only after that block's FUA succeeds.
Cached overwrites still use the existing flush fences. The store operation counters count provider calls, which can split
into several CDBs on DMA fallback. The default 128 KiB configuration remains in use unless the argument is set to `1`.

### Pipelined cached writes (`data-store-pipeline=N`)

Default off; not run on the tablet yet. It needs `data-store-concurrent=1|2` and `data-store-write-back=1` and is refused with
`data-store-queue=1`. N is 0..stages minus two (6 at the default 8 stages); `data-store-pipeline=0` arms nothing and only registers the live limit
`machdep.piano_data_pipeline`.

The Data disk completes every request in its caller's thread, so writes that the layers above issue one after another (the
buffered path XNU uses for writes below 16 KiB, write-behind pushes, small files) reach the device one command at a time. With
the pipeline, a non-forced write of whole pages that fits one stage (128 KiB) and has no per-run durability step (a cached
overwrite; with batch publication also a first touch) is copied into its stage, its command is started, and the request is
completed at once. The request keeps its page range and its stage until the command is collected: by the next pipelined write
once N are pending, by any request that needs the stage or touches the pages, and by every fence (synchronize, sleep, mode
switch, batch publication, stop) before its cache sync. A first touch sets its live presence bits when it is collected, after
its data command completed. A command that fails when it is collected fails the store: no further writes, no publication, and
every synchronize reports the failure. Nothing is collected on a timer; a pending command holds one stage and one transport
slot until then. `machdep.piano_data_io` reports `pipe pipe_max pipe_issued pipe_reaped pipe_pending pipe_peak pipe_fail`, and
`rd_sz=`/`wr_sz=`: the Data requests by size (up to 4, 16, 64, 128, 512 KiB, 1, 4 MiB, more), reads and writes.
Host test: `package/NativeRamBlock/Test/pipeline.cpp`.

### Depth 31, the small-request reserve, split streams, asynchronous large requests (2026-11-29, `claude/ufs-slots`)

Default: today's behaviour (8 stages, one split at a time, every request completed in its caller). Not run on the tablet yet.
Analysis: the maintainer's notes for the ufs-slots change (not in this repository).

- `data-store-depth=N` (2..31, default 8): N stages, so up to N requests in flight. All N admit while NativeUfs's completion waits
  sleep on its proven interrupt (`native-ufs-irq=1`); while completions are polled (no switch, not proven, lost, storm) only
  `data-store-depth-poll=M` (default 8) admit, as every polled command keeps a core busy. Live: `machdep.piano_data_depth` (0 =
  that automatic choice, 1..N fixed). 1 MiB stages (`data-store-large-io=1`) only for the first eight.
- `data-store-small-reserve=K` (default 4 while more than 8 stages are open, else 0): the top K open stages take only requests of
  one stage (128 KiB) or less, which take them first. Admission stays first come, first served among the requests that compete
  for the same stages; a small request on a reserved stage waits for no large one. Host test: of 6000 4 KiB reads beside 35
  large streams none slept in admission with the reserve, all 6000 without it.
- `data-store-split=N` now up to 31; `data-store-split-streams=S` (1..4, default 1, live `machdep.piano_data_split_streams`): S
  requests may split at once, each with its own lane set. A lane past a request's first command is a spare command for
  NativeUfs (`native-ufs-slot-reserve`).
- `data-store-async-large=K` (0..8, default 0, live `machdep.piano_data_async_large`): a request larger than one stage, not
  forced, is admitted in its caller's thread (range and stage taken there, so the order is the admission's) and then served and
  completed by one of K workers; the caller returns at once. XNU issues read-ahead, write-behind and its direct I/O several
  commands ahead as asynchronous I/O; completed in the caller each of them waited for the device before the next was issued. Only
  while a worker is free, otherwise the caller serves it as before. Fences wait for the handed-off requests (they are active);
  a worker never starts a batch publication while a request is queued for a worker. Refused with `data-store-queue=1`.
- The pipeline's limit follows the open stages (open minus two: 29 at 31).
- `machdep.piano_data_io` adds, before the final `store_state=N` (which stays the last field: `package/NativeRamBlock/DataIoLine.h`), `stages open depth_poll depth_live small_reserve small_waits reserved_takes open_changes ufs_irq
  split_sets=LIVE/ALL split_peak async_large=LIVE/ALL large_handed large_inline large_queue_us large_peak large_publishes`.

Host tests: `package/NativeRamBlock/Test/depth.cpp` (threads at 31 stages: ordering and range exclusion, every stage in use, the
reserve and its control, no starvation of large requests, the open count changed live, the hand-off of one caller's stream to
workers with fences), `pipeline.cpp` (31 stages, up to 29 pending, every power cut).

### Zero-copy split runs (`data-store-zero-copy=1`, 2026-11-29, `claude/ufs-qos`)

Default off; live `machdep.piano_data_zero_copy` (0 off, 1 reads only, 2 reads and writes; since ufs-defaults `=1` is reads only: zero-copy writes measured 11 % slower, seqw 4M QD1 1935 -> 1721 MB/s). A split request's runs go straight in or out of the request's own pages (no stage,
no `readBytes`/`writeBytes` copy) when they are whole pages the UFS stream reaches; any other run uses its lane's stage as before. The
one thread of a split request copied every 128 KiB lane, which held one request near 2.2-2.6 GB/s (the tablet's 11-29 rows: 398-605
us per lane at 8 lanes); `cp` is one such request after another (a 64 MiB read, then a 64 MiB write). Durability is unchanged (the
same commands, the same ends); a command that may still own the client's pages keeps them wired. With it, the asynchronous hand-off
(`data-store-async-large`) now takes a request only with a lane set reserved for it: a worker without one ran a 512 KiB read-ahead's
four commands one after another. Host test: `package/NativeRamBlock/Test/split.cpp` (byte-identical to the serial loop, runs not
lendable through their stage, failures).

### Batched first-touch publication (`data-store-batch-publish=1`)

Default off; not qualified on the tablet yet. It needs `data-store-write-back=1` and is refused with `data-store-queue=1`.

With write-back alone, a write that touches a page the store does not hold yet still uses the write-through protocol: data
with FUA, then the bitmap block with FUA, per 128 KiB run. Filling 16 GiB of new pages on the installed system ran at
about 0.5 GB/s for that reason, against 3 GB/s for overwrites.

In batch mode such a run is written through the device cache like an overwrite, and its presence bits are set only in
memory. Reads, later overwrites and 512-byte merges see the page at once. The bitmap on the medium gains the bits later,
once per batch, in this order:

1. admission closes and every admitted request finishes;
2. SYNCHRONIZE CACHE for the whole LUN succeeds, so every completed data write is on the medium;
3. each bitmap block with new bits is written with FUA from a private snapshot.

No bit is set between steps 2 and 3. The store's rule therefore holds at every instant: a bit on the medium names a page
whose data is on the medium. A power cut before step 3 completes loses some or all of the batch's bits, and those pages
read as the seed's again. That is the contract of a write-cached disk for writes no completed synchronize covered. A
synchronize request (`F_FULLFSYNC`, a barrier, the media sync calls) returns success only after step 3, so an
acknowledged one keeps the data and the bits. A forced-unit-access write runs alone and performs all three steps before it
completes.

A batch is published by every fence the write-back mode already has (synchronize, sleep, the mode switch, shutdown and
stop) and by the writer that brings the pending pages to the limit, 256 MiB by default (`data-store-batch-mib=N`, 16 to
4096). While the mode is armed nothing else writes the bitmap at run time.

After any failed write, read-for-merge, cache sync or bitmap write, the store is failed for the boot as before, and it
never publishes again: a later successful sync cannot prove that the device kept the data of the failed one. Pages that
were live but unpublished read as the seed's after the next boot. Synchronize reports the failure.

`machdep.piano_data_io` adds `batch` (armed), `batch_pending` (live pages not yet on the medium's bitmap), `batches`,
`batch_blocks`, `batch_pages` and `batch_limit` (publications started by the limit).

### Split requests (`data-store-split=N`)

Default off; not qualified on the tablet yet. N is 2 to 31 (8 before 2026-11-29) and needs `data-store-concurrent=1` or `=2`.

A request is served run by run: one command, wait, copy, next command. A single 4 MiB request is 32 consecutive 128 KiB
commands, whatever the number of free transport slots, which is why one stream reaches about 1.1 to 1.3 GB/s while eight
streams reach 3 GB/s. `data-store-large-io=1` shortens that chain to four 1 MiB commands and leaves it serial.

With the split armed, one request at a time gets N - 1 extra stages and keeps up to N commands in flight, started in
order and collected in order. It applies to whole-page reads, cached overwrites and batch-mode first touches of more than
one run. The write-through path never splits. An extra command takes a transport slot only when one is free; otherwise
the request collects its oldest command first, and with nothing in flight it falls back to the serial call. Every command
that was started is collected before the request completes. The request reports the bytes done before the first failure.
A command that may still own a stage disables the split for the rest of the boot and quarantines the request's stage as
before. Other concurrent requests are served as before, each with its own stage.

`machdep.piano_data_io` adds `split` (commands in flight per request, 0 when off), `split_reqs` and `split_cmds`. It also
reports `admits` and `depth_sum` for every mode: their deltas over an interval give the mean number of Data requests in
flight.

Host tests: `package/NativeRamBlock/Test/batch.cpp` recovers a snapshot of the medium at every step of every command,
with none, all and random parts of the device cache, and includes two negative controls. `split.cpp` compares the split
with the serial loop byte for byte and injects failures. `package/NativeUfs/tests/LargeStore.cpp` runs both over the
transport's command code.

### Concurrent mode at boot (`piano-data-concurrent`, 2026-11-26)

Installed v13.1y12q uses `data-store-concurrent=2`. This arms the stages and lets Data mount in single-gate mode. The
`piano-data-concurrent` daemon switches the resumed store to concurrent admission once per boot.
[November 27 results](results-2026-11-27.md) · [Userland manifest](../configs/userland.toml)

The daemon switches only when all of these hold:
- `PIANO_DATA_CONCURRENT_AT_BOOT=1` is in its plist;
- `machdep.piano_data_concurrent` exists and reads 0;
- the Data volume is mounted;
- `machdep.piano_data_io` reports `mode=single-gate` and live `store_state=2` (resumed).

It polls for the mount for up to 180 s of sleep and checks the mount again before writing. With an older kernel that lacks
the live state field, it leaves the mode as it found it. It never writes 0. Its one
console line, and the same text in `/private/var/run/piano-data-concurrent.status`, says what it did.

Rollback:
- on a running boot: `sudo sysctl -w machdep.piano_data_concurrent=0`;
- for good: remove the key or the plist.

### Installed A/B and scratch-window durability (2026-11-26)

The Data-volume A/B on installed **v13.1y12o** measured concurrent mode against serial mode.
[November 26 storage results](results-2026-11-26.md#data-storage)

| Workload | Concurrent vs serial |
| --- | --- |
| 4 KiB random read, QD8 | 4.9× IOPS |
| 4 KiB random read, QD32 | 5.6× IOPS |
| 1 MiB sequential read, QD8 | 4.8× throughput |
| Reader p99 latency with a 1 MiB writer | 2528 → 269 µs |
| 1 MiB sequential write, QD8 | 1.5× throughput |
| 4 KiB random write, QD8 | 0.9× IOPS |

The concurrent-mode canary survived a clean reboot. The separate scratch-window power-cut tests used a direct reset.
Concurrent, write-back and queue modes each **passed 32/32**, retaining every record acknowledged after `F_FULLFSYNC`
and resuming without recovery errors. The unacknowledged tail could be lost.
[November 26 storage results](results-2026-11-26.md#data-storage) ·
[M4/M5 driver notes](drivers/data-store-m4-m5.md) · [Durability procedure](tools/durability.md)

### Scratch-window throughput and latency A/B (2026-11-27)

The Disk M5 speed A/B closed on three RAM boots with zero store or UFS kernel errors and the owner's Data store
untouched. M4 concurrent returned `VERDICT GAIN` against serial. Against M4 concurrent:

- **M5 write-back (`data-store-write-back=1`, `data-store-queue=0`) passed.** Write throughput rose 1.71×–4.12×,
  reaching 3,089.8 MB/s at 1 MiB QD8 and about 11.1k–12.0k IOPS for 4 KiB random writes. Sync p50 fell 42%–58%,
  and mixed-reader p99 fell 7% to 243.7 µs. Write-back is a scratch-qualified daily candidate with a prior 32/32
  power-cut pass. Daily promotion requires an owner decision and a fresh owner-store backup.
- **M5 queue (`data-store-write-back=0`, `data-store-queue=1`) failed.** With worker dispatch at 256–289 µs,
  4 KiB random-read IOPS fell to 0.51×–0.57× and 128 KiB write throughput to 0.57×. Mixed-reader p99 and
  `fsync` p50 rose to 1.62× and 1.39×. All 401 queue-full refusals came between P1 and P2, with zero during
  timed read/write phases. Queue mode is unsuitable for daily use.

[November 27 scratch-window results](results-2026-11-27.md#disk-m5-scratch-window-ab) ·
[Full driver comparison](drivers/data-store-m4-m5.md#scratch-window-throughput-and-latency-ab-2026-11-27)

## 2. Store format (`PersistOverlay.h`)

All integers little endian. Block 0:

| Bytes | Field |
|---|---|
| 0-7 | `SHNGDATA` |
| 8-11 | version 1 |
| 12-15 | header bytes 64 |
| 16-23 | page count |
| 24-55 | seed identity (SHA-256) |
| 56-59 | generation (counts re-initialisations) |
| 60-63 | CRC-32 of bytes 0-59 |
| 64-71 | `SHNGEXT1`: the extension (UniXNU-piano, 2026-11-11); all zero when absent |
| 72-75 | flags: bit 0 `kSelfContained`, bit 1 `kBound` |
| 76-79 | 0 |
| 80-87 | pages the flatten wrote (diagnostic) |
| 88-95 | absolute window start LBA when `kBound` is set, otherwise zero |
| 96-123 | 0 |
| 124-127 | CRC-32 of bytes 0-59 followed by bytes 64-123 (`extensionCrc`) |

Blocks 1 through B hold the presence bitmap, with one bit per page and B = ceil(page count / 32768).
B is 96 for 12 GiB and 1600 for 200 GiB. Page i is at block B + 1 + i and is valid only when its bit is set.

Compatibility. Bytes 0-63 are the version 1 header every earlier kernel writes and reads. With flags 0 the encoder writes it byte
for byte as before; `Test/guard.cpp` and `tooling/persist/test-data-store.py` check this against a hand-built old header. The
extension's CRC also covers bytes 0-59 (not the CRC field: a CRC over data that ends in its own CRC is a constant, so bytes 0-63
would bind nothing). An extension left behind after something rewrote the version 1 part is therefore void. Old headers resume
unchanged. A kernel without the extension sees a flattened store as an ordinary store of its seed. It reads exactly the same
disk from it, because every nonzero seed page is present.

## 3. The store guard

`Overlay::open` reads block 0 and decides:

| Header on the medium | `data-persist=1` | `=2` | `=2 data-store-replace=1` (or `=0x<its 8 hex>`) | `=2 sheng-data-reset=1\|2` |
|---|---|---|---|---|
| this seed's | resumed, read only (6) | **resumed (2)** | resumed (2): replace acts only on another seed's store | fresh (3), generation + 1 |
| self-contained, same page count, any seed | 6 | **resumed (2)**, the seed is not read | 2 | 3 |
| **another seed's** (or another page count) | kept (7) | **kept (7): untouched, Data volatile** | fresh (3), generation + 1 | 3 |
| bound to a different LBA, or binding required and missing or invalid | kept (7) | kept (7) | kept (7) | kept (7) |
| blank (no `SHNGDATA`) | blank (1) | fresh (3), generation 1 | 3 | 3 |
| damaged with recognizable or requested binding | 1 | refused (4) | refused (4) | refused (4) |
| damaged legacy header (version, size, CRC) | 1 | fresh (3) | 3 | 3 |

A kept store gets no writes at all. Its bitmap is read only to count its pages, so the console line can report them.
NativeRamBlock checks an existing binding against the actual start LBA supplied by NativeUfs, including boots without
`data-store-lba`. NativeUfs refuses a requested LBA mismatch before it reads block 0.
`data-store-replace=0x<8 hex>` replaces only the store whose seed starts with those digits, so an ESP that keeps the argument
can never replace any other store. `sheng-data-reset=1|2` starts over after the window passes the binding guard.

States (`native_data_persist_state`): 0 off, 1 blank, 2 resumed, 3 fresh, 4 refused or failed, 5 degraded after a store I/O error
(writes refused), 6 resumed read only (probe), 7 kept. Every state except 2, 3 and 5 runs Data **volatile**.

With `data-persist=0`, the Data attachment skips the persistent window entirely, including its header, bitmap, reset and flatten.
NativeUfs independently refuses store open, writes and sync in this mode. The host tests replay a volatile boot and an
out-of-budget write against a byte-for-byte copy of a bound store, then reopen the same store in mode 2.

Volatile mode for the 12 GiB disk is new (`VolatileDisk.h`). Before this change, a seed above 2 GiB had no write path without the
store: its writes failed with `kIOReturnNotReady`, so `data-persist=0` or a refused store meant a Data volume that could not be
written. Pages written now go into RAM: a directory of one pointer per 2 MiB of disk (48 KiB), plus 4 KiB leaves and pages taken
on first write. They are gone at the next boot. The read-only probe (`data-persist=1`) of a large disk also used to dereference
the missing sparse page array once the store was valid. It now reports the store and applies nothing (state 6).

**The volatile disk's memory (`VolatilePool.h`, fixed 2026-11-12).**

The problem. The first version took every page with `IOMallocZero(4096)` inside `doAsyncReadWrite`, with the disk's lock held.
Three attended `data-persist=0` runs on 2026-11-11 hard-reset the tablet 1 to 2 minutes after the login, under Spotlight's first
import: every kernel line stopped at once, and the Gunyah watchdog reset the tablet. The cause:
- That allocation is a kalloc zone allocation, and this kernel's zone maps are bounded (`zone_init: map DATA 2457M`, 1843M per
  general map).
- A zalloc that finds no free page waits for the pageout daemon, and the daemon's writeback of dirty Data pages needs this disk's
  lock.
- Nothing ever failed a write: the system stopped.

`Test/volatile-stress.cpp` part C reproduces that deadlock in a model.

**The second problem: refused writes corrupt the volume (2026-11-12, the first desktop session).** 26 minutes into the session
(owner logged in, Finder, Dock, Terminal; `logs/usb-console/20261112-170043-port0.txt`, data-persist=0), at 1080 MiB held of a
2048 MiB budget, the status line said `writes refused: 0 no space, 13 no memory; 55 waits, 87474 chunk failures`. The console then
showed `disk2s1: memory allocation error.` (3393 times) and `cluster_push() failed with 12`, then `disk2: memory allocation error.`
(a container write), and right after it APFS read that object (`oid 0x7f2 ... paddr 0x14458`) as zeros:
`obj_checksum_verify ... cksum 0x0, oid 0x0` and `nx_corruption_detected_int` (28275 times).
- Evidence: the refusals (no memory, `kIOReturnNoMemory`, ENOMEM to APFS), the container write's error, and then the zeros of that
  write's block. A block never stored reads as before the write: the seed's page, here zeros.
- Evidence (the code): every 2 MiB chunk was one `IOMallocAligned`, which is `kernel_memory_allocate` with `KMA_DATA_SHARED`. On
  this kernel that is kmem's shared data range, 4536 MiB (`kmem_data_shared_range` in the boot log). The GPU's kernel buffers
  (`IOBufferMemoryDescriptor` in `kernel_task`) live in the same range: PianoA830's 1 GiB BO pool and 920 MiB of BOs outside it.
  A chunk short of physical pages waits in `vm_page_alloc_list` (`VM_PAGE_WAIT`); it does not fail.
- Inference: the 87474 fast failures were that address range (exhausted or without a 2 MiB hole), not RAM. No jetsam or
  memory-pressure line appeared in the session.
- A second bug: after a failed chunk the refill thread woke the writers and slept 50 ms on the event the writers wake it with. Each
  waiting writer cut the backoff short: a busy loop (87474 failures in seconds), and no status line after it (the line came only
  from the idle path).

Now:
- **The boot reservation.** The refill thread starts when the disk is set up, before the GPU and the desktop. It first takes
  `data-volatile-reserve-mib` while memory and the kernel's ranges are unfragmented. The default is a sixth of the RAM XNU manages,
  at most 2 GiB and the budget:
  - 2048 MiB with DarwinBoot's 13 GiB window;
  - 1365 MiB with today's 8 GiB (DarwinBoot caps the window; the tablet has 16 GB).
  The two desktop sessions of 2026-11-12 peaked at 1080 and 1552 MiB held. A write under the reservation never waits for the system.
  Once it is complete: `NativeRamBlock: volatile: N MiB reserved at start in T ms (...)`. Its pages are wired RAM for the whole boot
  (desk-dev, 17:27-17:40, with 8 GiB: 5.8 GiB wired, 40 MB free, Data about 1.4 GiB, then WindowServer died on a GPU out-of-memory).
  Past the reservation the pool grows as Data is written. The allocators below protect those writes: the address range that ran out
  is now the second choice, not the only one.
- **Allocation.** Chunks are taken by the refill thread with no lock held. It may wait for memory as long as the VM needs. Each chunk
  is as large as can be had: 2 MiB, then 512, 128 and 32 KiB, then a single page. At each size it tries three allocators, in this
  order:
  - `IOMallocData`: kmem's private data range (`kalloc_large`, `KMA_DATA`), not the GPU's;
  - `IOMallocAligned`: the shared data range;
  - `IOMalloc`: the default heap's pointer ranges, or a zone for a single page.
  The records of the chunks grow as needed. Only when every size of every allocator failed does the thread back off: 10 ms, doubling
  to 1 s, on an event the writers do not signal. Beyond the reservation it keeps 64 MiB ready, doubled after each wait up to 256 MiB.
- **Writes.** The I/O path takes only pages that are already there. A write first admits every page it may take (its data pages
  and leaves):
  - past the **budget** it is refused at once;
  - otherwise it waits at most **10 s** (was 2 s) for the refill thread, the lock released, then is refused.
  A refused write, or a short one, completes with `kIOReturnIOError` (EIO, what a disk says when it cannot store the data). It was
  `kIOReturnNoSpace` / `kIOReturnNoMemory`. It is never reported as written. Reads and overwrites of resident pages need nothing.
- **What happens at the budget.** The disk holds at most the budget: writes needing new pages fail with an I/O error and never wait
  without a bound. What APFS makes of a failed write is APFS's (the session above: a corrupt container). The budget is the RAM
  limit, not a feature: it should stay above what the session writes. With unmap that is about the live new data.
- **Unmap.** The disk advertises `Unmap` (only when volatile; it is decided before the disk is published). APFS's freed blocks
  then go back to the pool, so the disk holds about the live data, not every block APFS ever wrote. Copy-on-write metadata and
  Spotlight's index churn a lot of blocks. An unmapped whole page reads as the seed's page (zeros where the seed has none) until it
  is written again. Parts of pages are kept. A page given back is zeroed (and the seed copied) before it is reused for any block.
  APFS trims only blocks its space manager has freed, so it never reads them back expecting data (`Test/volatile-pool.cpp` part U).

| Boot argument | Default | Meaning |
|---|---|---|
| `data-volatile-mib=N` | a quarter of the RAM XNU manages, within 256 MiB to 4 GiB: 2048 MiB with 8 GiB, about 3.3 GiB with the 13 GiB window | the budget (64 to 65536) |
| `data-volatile-reserve-mib=N` | a sixth of the RAM XNU manages, at most 2 GiB and the budget | taken at start (0: none, the pool grows as Data is written, as before 2026-11-12) |
| `data-volatile-unmap=0` | 1 | do not advertise unmap |

**The budget and the sessions.** All of Data's written pages are wired RAM. A smaller budget does not make Data need less: it
turns the excess into failed writes, and a failed metadata write corrupts the container (above). The two sessions of 2026-11-12:

| session | live Data at its peak (resident) | held |
|---|---|---|
| desk-a, 17:00-17:26 | 1079 MiB (26 min) | 1080 MiB |
| desk-dev, 17:27-17:40 | 1535 MiB | 1552 MiB |

Both sessions write and delete blobs of several hundred MiB. In desk-dev resident swings 1349, 1056, 1416, 910, 1531, 1167 MiB;
the first jump, 714 to 1349 MiB, came within one 10 s interval minutes after the login. desk-a's refusals hit a 261 MB file
(`ino 35906`, `cluster_pageout`). The jumps come with crash reporting and asset or settings processes (`ReportCrash`,
`coresymbolicationd` clearing purgeability on its caches). That is an inference: the file was not logged. The pool does not give
memory back yet: after unmaps, `held` stays at the peak (1552 MiB held, 866 to 1167 MiB resident). Pages APFS freed are reused
first, but not returned to the system.

Lines (8 GiB; with the 13 GiB window the budget is about 3.3 GiB and the reservation 2048 MiB):

```
NativeRamBlock: volatile: budget 2048 MiB (data-volatile-mib), 1365 MiB reserved at start (data-volatile-reserve-mib), chunks of 2 MiB down to a page; a write past the budget (no space) or after 10000 ms without pages (no memory) fails as an I/O error; unmap on
NativeRamBlock: volatile: 1365 MiB reserved at start in T ms (C chunks, F of them fallbacks, A failed allocations): writes under it never wait for memory
NativeRamBlock: volatile: N pages, M MiB resident (H MiB held in chunks, peak P MiB, budget B MiB); U pages unmapped; writes refused: X no space, Y no memory; W waits, F chunk failures; R MiB ready (reserve S MiB), K fallback chunks, E rounds with nothing to be had
```

The third line comes from the refill thread, never from the I/O path. It appears at most every 10 s while the numbers move, and
within a second of a new refusal (also while the thread backs off). On a healthy run `writes refused` stays `0 no space, 0 no
memory`. `H` is at least the reservation from the start.

Not done (options for the RAM, 2026-11-12):
- **Giving memory back.** Return a chunk to the system once all its pages are free. This needs per-chunk free counts (a page's chunk
  found by address) and per-chunk free lists.
- **Pageable or compressible pages** (`KMA_PAGEABLE`, so the compressor could take them). The I/O path copies under the disk's lock.
  A pool page the VM has swapped out would fault there. This kernel swaps (`vm_compressor_mode` 4, compressor with swap), and macOS
  keeps its swap files on a volume of the system's container (not checked here: whether that is this disk's container). If it is,
  that is the lock-order deadlock of section 3 again. It would need the copies done outside the lock, with per-page pinning. Data
  written as downloaded archives would not compress anyway.
- **A UFS scratch region for test images**, so their Data goes to UFS instead of RAM. The store window is the owner's store
  (section 1). The only other room is the 1 GiB reserve after it in `linux_rootfs`, smaller than desk-dev's live Data. It would be
  a new region of `linux_rootfs` for test boots, which this repository does not have yet.

What this does not cover: small seeds (up to 2 GiB: `SparseDisk.h ramSparseIO`) still take a zone page per written page in the lock.
No seed in the original 2026-11-12 test set was that small (all were 12 GiB). The installed seed is now 200 GiB; only RAM-test
seeds may remain small.

Console lines (`grep NativeRamBlock`; the `aced5bf9` / LBA 68119455 examples are from the retired 12 GiB store):

```
NativeRamBlock: the store belongs to seed aced5bf9 (this seed 469ed440): kept; Data is volatile this boot; data-store-replace=1 starts over
NativeRamBlock: the store was started over on request (data-store-replace or sheng-data-reset): a new store for seed …, generation N
NativeRamBlock: read-only probe: the store's P pages are not applied to a large disk; Data is the seed's this boot
NativeRamBlock: self-contained store (made with seed …, M pages flattened; this seed …): the seed is not read
NativeRamBlock: Data is volatile this boot (state S, data-persist=N): its changes stay in RAM and are gone at the next boot
NativeRamBlock: Data store state S (1 blank, 2 resumed, 3 fresh, 4 failed, 7 kept), header H, first LBA 68119455, 3145728 pages,
                direct D, seed <this>, store seed <store's>, flags F, generation G, present P
```

The current installed boot instead reports first LBA 71859642 and 52430401 blocks, with seed/store seed `9bd6f902`.

The old collection's line is `Data store state S (1 blank, 2 resumed, 3 fresh, 4 failed), header H, first LBA L, 3145728 pages,
direct D`. `generation` and `present` describe the store as found (or as made). A boot after a kept one shows the same two
numbers if nothing wrote to the store.

`native-ram-trace=1` (off by default; not a `data-*` name, so `PIANO_EXTRA_ARGS` and `build-esp.py --arg` take it) adds a line
before and after each step of the set-up, `NativeRamBlock: store +<ms> ms: …`: the waits for IOBSD and NativeUfs's root layout,
the GPT check, the window, `header read: SHNGDATA v1, <pages> pages, seed <8 hex>, generation G, flags F` (the store as found,
before any decision), the bitmap read or clear (first block, every 32nd, last), each cache sync, the header write, the disk's
registration ([forensics-2026-11-11.md](forensics-2026-11-11.md) §4). A set-up that stops names its step.

Across a system sleep (`native-ufs-suspend=1`, opt-in, not run yet: [drivers/ufs.md](drivers/ufs.md) §12): with the store open
read-write the disk is NativeUfs's power child; before the link goes into Hibern8 it syncs the store (every acknowledged write is
FUA already) and holds new requests until the link is back; a failed sync keeps the link up for that sleep.

## 4. Flatten: a store that no longer needs its seed

`data-store-flatten=1` (`Overlay::flatten`, `NativeRamBlock::flattenStore`) works only on this seed's store, opened read-write
(`data-persist=2`), and runs in `attachStore` before the disk is published:

1. Every nonzero seed page whose bit is clear goes into the window with its bit, in runs of up to 256 pages (1 MiB) through
   `writeRun`: the pages, then the bitmap blocks that gained bits, each run durable before the next one starts. Pages the system
   already changed are skipped. The disk reads the same at every point of the pass.
2. Then it checks that every seed page is present, and that bytes 0-63 on the medium are the header the store was opened with.
3. Last, block 0 is rewritten: the same bytes 0-63 plus the extension with `kSelfContained`.

From then on the store is **self-contained**. `DirectDisk.h` reads a clear bit as zero, the store is resumed with any seed of its
page count, and a seed only matters when a store is started (blank, `sheng-data-reset`, `data-store-replace`). For the retired 12 GiB `aced5bf9` seed, the pass wrote at most 30433 pages (118 MiB, 261 extents), about 400 runs. The 2026-11-14
carry-over of the owner's current store instead copied 554062 present pages ([results-2026-11-14.md](results-2026-11-14.md)).

Power loss. Every run leaves a valid store of the same seed with more pages present, so a cut anywhere means the next boot
resumes the same disk. `data-store-flatten=1` again skips what is there and finishes. Two cases are left to check:
- A torn header write in step 3 can only damage the extension. Bytes 0-63 are rewritten with the bytes they already hold, so the
  store stays a valid store of its seed, just not yet flagged.
- A store error during the pass behaves like any direct-mode write error. The line is `flatten stopped by a store error after N
  pages: the store stays seed …'s and valid; Data writes are off this boot; data-store-flatten=1 again resumes it` (state 5).

`Test/guard.cpp` cuts the power before each of the pass's 125 writes, and inside the header write at 12 byte offsets. After each
cut it checks a same-seed boot (same disk), a second flatten, and a boot with another seed (same disk again).

Older kernels and a flattened store:
- The same seed: an older kernel resumes it as before and sees the same disk.
- Another seed: an older kernel still replaces it, as it replaced every store. The tooling refuses `data-persist=2` for a seed
  that is not known to be the installed one with such a collection (section 6).

After a flatten:
- A test image with **any** seed and `data-persist=2` resumes the owner's Data and writes into it. The guard no longer separates
  them. `build-ram-images.py` defaults another seed's image to `data-persist=0`.
- Files staged into a later seed (a new Turnip plugin, `tu-debug`, boot job changes) **no longer reach the tablet's Data**, which
  keeps the files it has (section 5).
- The store keeps its `/Library/GPUBundles` plugin, so the ESP's trust cache must still hold that plugin's CDHashes, or
  WindowServer cannot load it. `build-esp.py` compares the installed trust cache with the new one and prints a loud note.
  Measured 2026-11-11: the current Turnip staging lacks the installed Turnip's CDHash `eaa367a2…`.

## 5. Plugin staging (part b): evaluated; superseded by section 9 (2026-11-12)

Section 9 replaces the choice below: the store keeps its seed as its base, the plugin is a file of the system layer, and no flatten
is needed for a plugin update. What follows is the evaluation of 2026-11-11; its facts about the plugin's search path and the trust
cache still hold.

How macOS finds the plugin:
- PianoA830's `AGXAccelerator` publishes `MetalPluginName NativeAdrenoMetal`.
- IOGPU looks for `<name>.bundle` first in `/Library/GPUBundles`, then in `/System/Library/Extensions` (`stage-soft-metal.py`,
  as the VM-era `stage-gpu-plugin.py` did). `/Library` is a firmlink into the **Data** volume.
- The plugin's Mach-Os are ad hoc signed. They load only while their CDHashes are in the static trust cache, the ESP's
  `kernel.macho.trustcache`, which AMFI and libsystem_sandbox's `gpu_bundle_find_trusted` consult.

Today `build-native-image.sh` stages the bundle into a copy of the Data seed (`out/turnip-a830/stage`), so every plugin build is a
new seed.

- **(b1) The OS window** (`/System/Library/Extensions` on the root volume, writable in the development build:
  `NATIVE_UFS_UNVERIFIED_ROOT`). Not clean:
  - The Data copy in `/Library/GPUBundles`, which every store has from its seed, is searched first. It would have to be deleted
    once anyway, which is a Data change.
  - Changing the root means changing macOS's sealed system volume in place: offline on the Mac (mounting it read-write breaks
    the seal; the k27 root mounts that volume) or live on the tablet.
  - A mistake there leaves the tablet without a root, whereas a mistake on Data loses only Data. None of it can be tested offline.
- **(b2) A separate "system additions" disk or window.** Not clean:
  - DarwinBoot hands the kernel one RAM disk (`PackedRAMDisk`). A second disk needs a loader change (UniXNU firmware) or a split of
    the seed.
  - Something must also mount it on `/Library/GPUBundles` before WindowServer's first Metal device. That means a launchd job on
    Data, itself a Data change and a race with WindowServer, or a kernel mount, which would be a k27 patch.
  - A symlink to `/Volumes/...` would most likely fail `gpu_bundle_find_trusted`'s path trust and the sandboxed Metal clients'
    read rules.
- **Chosen: (a) flatten, then update the plugin in place.** After a flatten the store is the system's Data like any Mac's, and a
  plugin update becomes a file update on it:
  1. Stage the new bundle's CDHashes into a trust cache that keeps the installed one's modules:
     `stage-soft-metal.py --trust <installed trust cache> --out out/turnip-a830/update <bundle>`. Its `trust_bundle` puts the new
     module first and keeps every input module, so both the old and the new plugin load. Install an ESP with that trust cache
     (`build-esp.py --trust …`, `maint-session.py … esp-final`).
  2. On the running tablet (the root shell over the USB link, `piano-usb-shell=1`, or the network link `piano-usb-net=1`), copy
     the new bundle next to the old one and swap them. Keep the old one as `NativeAdrenoMetal.bundle.prev` for the way back. Then
     reboot.

  Still to build: a host step that pushes and swaps the bundle, with the CDHash check before the swap. Keep staging the current
  plugin into the ESP's seed too: a store that is ever started over (blank, `sheng-data-reset`, `data-store-replace`) begins
  from that seed.

## 6. Tooling

| Tool | Data store behaviour |
|---|---|
| `tooling/bootimg/build-ram-images.py` | `data-persist` of a RAM macOS image (`data_store_args`, note on stderr). Without `PIANO_DATA_PERSIST`: **2 only when the image's seed is the installed one**; another seed gets **0**; an unknown installed seed gets 2 with a collection that has the guard, else 0. `PIANO_DATA_PERSIST=0\|1\|2` overrides, but 2 is refused when the seed is not known to be the installed one and the collection has no guard. `PIANO_DATA_STORE_REPLACE=1\|<8 hex>` and `PIANO_DATA_STORE_FLATTEN=1` (need 2 and the guard). `data-*` in `PIANO_EXTRA_ARGS` is refused, and so is 2 for a seed whose size is not the installed store's (section 8). The build record has `data_store` |
| M5 scratch store (RAM only) | `PIANO_SCRATCH_PLAN=<plan.json>` in `build-ram-images.py` (M5 durability qualification): a disposable bound store in the unused tail of `linux_rootfs`, which the size gate otherwise refuses. `common.check_scratch_plan` requires the plan's status `CONFIRMED` (checked against a fresh maintenance map), the window `scratch_window` computes (the same rule as `run_durability.py`: after the root image and a 1024-block guard, below the log reserve, clear of every protected extent), the plan's pinned seed (not the installed one), `PIANO_EXACT_ARGS` binding exactly that window (`native-ufs-root-part` and `data-store-part` `linux_rootfs`, `data-store-lba`, `log-reserve`, `log=0`, `data-persist=2`, `data-store-concurrent=1` or `=2`, `piano-durability=1`, `piano-reset-after` with `piano-reset-to=bootloader`), `PIANO_BOOT_ARGS_SPLIT=1`, no replace/flatten/`sheng-data-reset`, the installed store inside a protected extent, and a collection with the binding and the M5 switches. The effective line is checked again after the split. The build record's `data_store.scratch` has the window, plan hash and seed. The ESP builders keep `check_store_size` unchanged |
| installed seed | `PIANO_INSTALLED_SEED`: the identity (8 to 64 hex digits) or an ESP build record (`.json`); else `out/persistent/installed.json`, written by `maint-session.py`. Use the current installed record for the 200 GiB store (seed `9bd6f902…`). |
| `tooling/k273/build-k273-image.sh` | current 27.3 builder with `K273_KERNEL`: `out/ram` as above; the dump image `out/ram-dump` keeps `data-persist=0`; root-layout caveat in `k273-line.md` §4 |
| `tooling/persist/base-seed.py` | section 9: `pin` the installed ESP's seed and trust cache as the store's base (`out/base/<identity16>/`, read only, never replaced); `show`, `path`, `diff` |
| `tooling/persist/build-esp.py` | the daily profile takes the pinned base's seed and trust cache (`--seed base --trust base`); `--layer DIR` the system layer's trust cache (section 9). The macos entries keep `data-persist=2`. `--replace-data [1\|HEX8]` adds `data-store-replace` for an intended one-time switch; `--flatten-data` adds `data-store-flatten=1` (a no-op once the store is self-contained). A seed that is not the installed one gets a loud note (with the guard: kept, Data volatile, unless the store is self-contained). With a collection without the guard it is refused unless `--replace-data`. The installed trust cache's CDHashes are checked against the new one (`--installed-trust`). `--arg data-*` is refused. The record has `data_store` |
| `tooling/persist/store-test-images.py` | the RAM images of section 7: `out/ram-store-probe` (`data-persist=1`, reset 90 s), `out/ram-store-guard` (`=2`, another seed, 240 s), `--flatten`: `out/ram-store-flatten` (the installed seed, trust cache and ADT from `--installed-esp`, `data-store-flatten=1`, 180 s) |
| `tooling/persist/maint-session.py` | step `map` reads 128 bytes of each store header (flags, self-contained), and once installed says whether the store at its place is the one the ESP resumes; `esp`/`esp-final` refuse an ESP whose seed is not that store's unless its record has `--replace-data` (section 9); `--store auto` moves a self-contained store whatever the ESP's seed; the RAM tests accept state 7 |

Host tests (offline, about 10 s in all):

```sh
package/NativeRamBlock/Test/run-tests.sh [SEED.img]   # sparse, persist, direct, seeddisk, guard, volatile, volatile-stress, power (+ the seed's identity)
python3 tooling/persist/test-data-store.py            # header reader vs the driver's encoder, installed seed, every tooling decision
python3 tooling/persist/test-scratch-plan.py          # the M5 scratch plan: window rule, every refusal, data_store_args with the plan
python3 tooling/persist/test-persist.py               # the install session against a fake tablet with synthetic disk fixtures
```

## 7. Procedure (historical 2026-11-11/12 RAM test; use the current §13.8 layout and k273 images now)

On the Mac, from a checkout with these commits. The installed ESP image is the one `maint-session.py` wrote, in the persist
checkout's `out/persistent/`:

```sh
PIANO_A830_METAL=0 K273_KERNEL=<prepared kernel-k273-...-native.macho> tooling/k273/build-k273-image.sh  # current builder; root-layout caveat in k273-line.md §4
python3 tooling/persist/store-test-images.py --installed-esp <persist checkout>/out/persistent/esp-daily-macos.img
```

(`esp-gpu-macos.img` if that is the one installed; both have seed `aced5bf9`, and the tool prints the seed it found.)

The tablet waits in ABL fastboot (from macOS: power + volume-down, 15-20 s). Each run: `tooling/native/native-loop.sh IMAGE`,
then `grep NativeRamBlock logs/native-runs/<time>-loop/xnu-console.txt`.

**T0, probe** (`out/ram-store-probe/boot-piano-macos-ram-A-bundled.img`; seed 469ed440, `data-persist=1`, nothing can be
written). Expected when the store is the installed system's:

```
NativeRamBlock: the store belongs to seed aced5bf9 (this seed 469ed440): kept; Data is volatile this boot; data-store-replace=1 starts over
NativeRamBlock: Data is volatile this boot (state 7, data-persist=1): its changes stay in RAM and are gone at the next boot
NativeRamBlock: Data store state 7 (…), header 3, first LBA 68119455, 3145728 pages, direct 0, seed 469ed440, store seed aced5bf9, flags 0, generation G, present P
```

For the current installed store the equivalent identity is `9bd6f902`, first LBA 71859642, 52430401 blocks (200 GiB).

Write down G and P. Other outcomes:
- `store seed 469ed440`, state 6: a store an earlier RAM test left, not the owner's. Rebuild the guard image with another seed
  (`store-test-images.py … --guard-seed out/turnip-a830/stage/scratch-data.img --guard-trust out/turnip-a830/stage/kernel.macho.trustcache`).
- Any other store seed: an earlier test image replaced the store and the installed system has not booted since; the owner's Data
  is not in it. T1 still tests the guard.
- State 1 (header 1 or 2): there is no store to keep; skip T1.
- No `Data store state` line: stop and read NativeUfs's lines.

**T1, guard** (`out/ram-store-guard/…`; seed 469ed440, `data-persist=2`: the case that used to wipe the store). Expected: the
same three lines with `data-persist=2` in the second one and the **same G and P**. Then the boot goes on with volatile Data
(Data mounted, launchd's boot tasks) until the 240 s reset.

**Stop at once** on `Data store state 3` or `the store was started over`: the guard did not hold. Boot no other image with
`data-persist=2` and keep the log.

**T2, probe again** (the T0 image): the same lines as T0, the same G and P. T1 wrote nothing.

**T3, the installed boot**: `fastboot -s $PIANO_SERIAL reboot`. The owner's macOS comes up with its Data as before; the current
installed collection is 27.3 with the store guard.
- With the daily ESP's USB console, `tooling/native/usb-console.py --capture 200` shows the resumed store. The historical example
  was `state 2 ..., first LBA 68119455, 3145728 pages, direct 1`; the current installed boot resumes the grown `linux_data` store
  at LBA 71859642 (52430401 blocks, seed/store seed `9bd6f902`).
  The console's `reset fastboot` gets back to ABL.
- The old `esp-gpu-macos` / old-kernel cases below belonged to the retired collection and are not current outcomes.

**T4, flatten (optional, tomorrow, with the owner's go-ahead).** It writes the store. A NAS copy of the store region first is
cheap insurance: since 2026-11-12 `maint-session.py maint-boot map store-backup maint-exit` takes one (the store window at its
installed place, verified on the NAS; `rollback store-backup` writes it back).

```sh
python3 tooling/persist/store-test-images.py --installed-esp <…>/esp-daily-macos.img --flatten
tooling/native/native-loop.sh out/ram-store-flatten/boot-piano-macos-ram-A-bundled.img
```

Historical expected output for the retired `aced5bf9` / 12 GiB store (M at most 30433, a few seconds); not the current 200 GiB
store's expected line:

```
NativeRamBlock: flatten: seed aced5bf9, P of 3145728 pages present; writing the seed's other pages into the store
NativeRamBlock: flatten done: M seed pages written now (P present before, P+M now); the store is self-contained: any seed boots it from now on, a seed only starts a new store
NativeRamBlock: Data store state 2 (…), header 0, first LBA 68119455, 3145728 pages, direct 1, seed aced5bf9, store seed aced5bf9, flags 1, generation G, present P+M
```

Then:
- T2: state 6, `self-contained store (made with seed aced5bf9, M pages flattened; this seed 469ed440): the seed is not read`, flags 1.
- The installed boot: state 2, header 0. The old kernel reads the flattened store as before.
- An interrupted flatten (reset, power): boot the flatten image again.
- `flatten stopped by a store error`: stop.

From now on the guard image (`data-persist=2`, any seed) resumes the owner's Data. Do not boot it unless that is meant.

**T5 (done on the installed system): the guard.** The installed 27.3 collection carries it. The original build recipe below is a
retired 27.0.1 record, not a command for the current installation:
`PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh`, then `build-esp.py --profile daily --default macos` (since section 9 its
default seed and trust cache are the pinned base's: `--seed base --trust base`), then `maint-session.py … esp-final …`
(docs/persistent-boot.md §11). Once the store is self-contained, the ESP's seed may change; the trust cache rule of section 4 still
holds.

**V1, the volatile disk under load (after the 2026-11-11 hangs).** Use the attended desktop image (`ram-attend3`'s arguments:
`data-persist=0`, GPU, USB console) built from a collection with `VolatilePool.h`:

```sh
PIANO_GPU=2 PIANO_VMM_PRESENT=0 PIANO_RESET_AFTER=1200 PIANO_DATA_PERSIST=0 \
PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-usb-hid=1 piano-power=1 piano-keyboard=2 piano-keyboard-gestures=1 piano-backlight=2 piano-backlight-keys=1 exec-log=1 stderr-log=1 piano-touch-flip=2" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-volatile1 && cp -R out/ram out/ram-volatile1
tooling/native/native-loop.sh out/ram-volatile1/boot-piano-macos-ram-A-bundled.img     # with tooling/native/usb-console.py --capture 1500
```

Log in and use the desktop as in the hung runs (let Spotlight import). Expected in the console:
- `NativeRamBlock: volatile: budget … MiB …; unmap on` once at boot.
- `NativeRamBlock: volatile: N pages, M MiB resident …` every 10 s while Data is written. M should level off below the budget,
  with `U pages unmapped` growing if APFS trims.
- No hard reset over at least 10 minutes. The kernel's periodic lines (PianoDwc3, PianoTouch) keep coming.

If the budget is reached, the line shows `writes refused: X no space` and APFS reports write errors. That is the designed limit,
not a hang. To see the limit on purpose, add `data-volatile-mib=512` to `PIANO_EXTRA_ARGS` for a second image.

Since the boot reservation (2026-11-12), also expected:
- `NativeRamBlock: volatile: N MiB reserved at start in T ms` (1365 with 8 GiB, 2048 with the 13 GiB window) within a second or
  so of the first line;
- `H MiB held in chunks` at least the reservation from the start;
- `0 no memory` for the whole session. If `K fallback chunks` grows, the private data range or 2 MiB holes ran short and the
  fallbacks carried the writes.
A `no memory` count above 0 below the budget means the system had no memory at all for 10 s (look for jetsam and pageout lines),
or a bug.

## 8. Risks and open items

- **Historical volatile-Data notes (2026-11-11/12).** The first version of the large RAM-backed disk hung the tablet under load
  (section 3). The pool version was host-tested at the time:
  sustained writes, budget, low memory, unmap, threads and the hang's own model (`Test/volatile-stress.cpp`).
  - At the budget, APFS gets write errors, and a failed metadata write corrupts the container (2026-11-12, section 3).
  - APFS sends unmaps to this disk: 100817 pages in the 2026-11-12 desktop session.
  - The boot reservation and the fallbacks were host-tested against the session's model (`Test/volatile-pool.cpp`:
    the old pool refuses, the new one does not, with or without a reservation;
    fragmented and exhausted ranges; the backoff; bursts; unmap and the reads after it). Things to watch on the first run:
    - the `reserved at start` line;
    - `0 no memory` in the status line;
    - `EIO` instead of `ENOMEM` if a refusal still happens (APFS's handling of either is its own).
  - The RAM: Data's pages are wired. A desktop session can hold 1.5 GiB of them (section 3), which the GPU then lacks.
- The installed 27.3 collection has the guard, so the installed store is protected today. Any RAM image **built before the guard**
  with `data-persist=2` and another seed remains unsafe; use the current k273 collection and the store checks.
- After a flatten the guard no longer separates test images from the owner's Data (section 4). Staged files no longer reach it,
  and the trust cache must keep the store's plugin CDHashes.
- `data-store-replace=1` left in an ESP replaces any store that is not its seed's (a test image's, after a `sheng-data-reset`
  elsewhere). Prefer `--replace-data <8 hex>`, which names the one store meant.
- A flatten error turns writes off for that boot (state 5, as any store write error). The store stays valid.
- **A seed of another logical size** is the one case the guard cannot see. The window's place depends on its size
  (`first = end - reserve - W`), so such a seed reads its "header" from inside the installed store. That block is blank, so the
  first `data-persist=2` boot can initialise a store there, over the owner's pages. The original store was 12 GiB.
  `build-ram-images.py` and `build-esp.py` refuse `data-persist=2` for any other size (`common.INSTALLED_STORE_PAGES`) unless
  `PIANO_DATA_STORE_RELAYOUT=1` (a deliberate re-layout, with `maint-session.py --store fresh` and a backup first).

## 9. The store's base and the system layer (2026-11-12)

This section records the 2026-11-12 design and offline host tests before tablet qualification.

### 9.1 What the seed identity is made of

The identity (`SeedDisk.h seedIdentity`, `common.seed_info`) is SHA-256 over `SHNGSEED2`, the logical size, and every nonzero
4 KiB page of the 12 GiB Data disk with its index. The disk is one APFS container with the volume Data. Every byte of it counts:

| Layer | What | Where it comes from |
|---|---|---|
| input seed | the Data volume of the macOS 27.0.1 install (users, preferences, `settime.sh` and its boot job `org.droidvm.run.0`) | `out/inputs/scratch-data.img`, identity `469ed440…` |
| Metal plugin | `/Library/GPUBundles/NativeAdrenoMetal.bundle`: `Contents/Info.plist`, `MacOS/NativeAdrenoMetal` (plugin, frontend, Rust bridge), `MacOS/libvulkan_freedreno.dylib` (Turnip) | `tooling/metal/build-turnip-a830.sh`, staged by `tooling/k27/stage-soft-metal.py` |
| debug file | `/private/var/ngpu/debug/tu-debug` (`PIANO_A830_TU_DEBUG`, default `sysmem`) | `build-native-image.sh` |
| boot job edits | `--log-errors` loops, Reduce transparency (soft Metal), the userland installer's command | `stage-soft-metal.py`, `tooling/userland/stage.py` |
| APFS itself | the container superblock, checkpoints, transaction ids, inode times: every staging mounts the volume read-write | the Mac's APFS during the staging |

The plugin is in the seed because IOGPU looks for `<MetalPluginName>.bundle` in `/Library/GPUBundles` first, and `/Library` is on
Data (section 5). So every plugin build, and every restage even of the same files (APFS writes times and transaction ids), is a new
identity. A seed is therefore never reproduced: neither from another checkout nor from the same one.

The installed base, `8f3331104e03c970` (file `23a5ec59…`, the daily2 ESP), against tonight's Turnip stage with patch 0006
(`f6176467…`), measured with `base-seed.py diff`: **3913 pages differ**: page 0 (the container superblock), 4 pages of the checkpoint
descriptor area, 13 of the checkpoint data area, 11 pages that were zero in the base, and **3884 pages that are in use in the base**.
Those hold the old `libvulkan_freedreno.dylib`: both stagings start from the same input seed, and APFS put the new dylib (the same
17678800 bytes) where the old one is.

### 9.2 Why no block-level migration

The store's disk is the store's page where its bitmap bit is set, else the seed's. Two ways to carry a store over to a new seed:

- **Rebase when the store's pages and the changed pages are disjoint.** Every read-write mount writes page 0 and checkpoints, on
  the tablet as in a staging, so a store's pages and a new seed's changed pages always meet there: the check always refuses.
  Relaxing it to ignore the superblock and checkpoints is unsound. The 3884 changed pages above are file data that the store's
  filesystem still refers to (the base's plugin, unless something rewrote it). A store that never rewrote them passes, and the
  rebased disk then shows the new dylib's bytes under the old file's inode and extents. That happens to be a whole new file here
  (same size, same place), but in general it is a mix of two filesystems: APFS checksums each metadata block, not a tree against
  another tree, and file data not at all.
- **Rebase where the store's pages win** (copy the base's pages the store lacks into it, then relabel). The disk is byte for byte
  what it was, so it is safe. It also delivers nothing: the store's checkpoint is the filesystem, and the new seed's files sit in
  its free space, unreachable. Flatten (section 4) already gives the same seed independence.

Files reach an existing Data volume only through its filesystem, on the running system.

### 9.3 The design

1. **The base is immutable.** The store's seed stays its base. `tooling/persist/base-seed.py pin --esp <installed ESP image>`
   extracts the seed and trust cache with the independent FAT32 reader and checks the identity against `PIANO_INSTALLED_SEED`.
   It writes them read only to `out/base/<identity16>/` (or `PIANO_BASE_DIR`), and never replaces a base. `common.pinned_base`
   checks both files' sha256 and the identity again at every use.
2. **Every ESP that keeps the store carries the base byte for byte.** `build-esp.py --profile daily` takes `--seed base --trust base`
   by default. The kernel collection, the device tree, the arguments and the trust cache are separate payload files and change
   freely.
3. **The files that change are the system layer**: the Metal plugin and our userland. `tooling/userland/stage.py --live DIR
   --gpu-bundle out/turnip-a830/NativeAdrenoMetal.bundle --installed-trust <the base's trust cache>` builds the bundle
   (`userland-update.tar`, `apply-update.sh`). The plugin is one more unit, `gpu-nativeadrenometal`, at
   `/Library/GPUBundles/NativeAdrenoMetal.bundle/...`, root:wheel. `DIR/kernel.macho.trustcache` is the base's trust cache with one
   module of the layer's new CDHashes first.
4. **The ESP trusts the layer before the layer is installed**: `build-esp.py --layer DIR` takes `DIR`'s trust cache. It refuses a
   layer made against another trust cache, and any trust cache that lacks one of the base's CDHashes while the ESP resumes the
   store, because the resumed Data still has the base's plugin.
5. **The layer goes in as files**, by `install.sh --live` on the running system (`docs/userland.md` §7):
   - Each file is replaced by `install -S`, a new file renamed over the old one, so each file is either the old or the new.
   - Before the installer first takes over a file it did not put there (the base's plugin), it keeps a copy in
     `/private/var/db/piano-userland/prev/<path>`. Without that copy it does not touch the file.
   - When the layer drops the unit, the copies go back. Taking the layer out restores the base's files byte for byte.

Why it is safe:
- The ESP's seed is the store's own, so the guard's existing rule (resume only the store's seed; keep any other untouched, Data
  volatile) decides as before. Nothing in the kernel changes, and no store is ever relabelled.
- The trust cache only grows: the base's modules stay as they are, so the base's plugin and the layer's both load, and no binary
  is ever installed before it is trusted (ESP first, files after).
- APFS sees only file operations of its own system. The base's files can always be restored.
- The install session checks the same rule on the tablet: once installed, `maint-session.py map` reads the store at its place,
  and `esp`/`esp-final` refuse an ESP whose seed is not that store's unless its build record says `--replace-data`
  (`tooling/persist/test-persist.py`).

What it does not do:
- **The first layer installation needs root on the running system.** The base's Data has no installer, no USB root shell and no
  network job: only `settime.sh`. So the first time is the owner's: Terminal, `sudo sh apply-update.sh` with the owner's password
  (`docs/userland.md` §7.5), over the USB network link (`piano-usb-net=1`). After that, `pianousb-shell` is on Data, and an ESP with
  `piano-usb-shell=1` gives later updates without the owner. That ESP argument opens an unauthenticated root shell on the cable, so it
  is the owner's decision.
- Until the layer is in, the system runs the base's plugin (Turnip without 0006) on the new kernel. The kernel ABI is unchanged
  (ABI v2, `20ac9298…`). PianoA830's NoResources fix is kernel-side. 0006's BadArgument fix (a device whose connection lands in
  another slot) waits for the layer.
- RAM test images keep their staged seeds (`out/turnip-a830/stage`, `out/userland/stage`), which run Data volatile against the
  installed store as before.

### 9.4 Reproducible from every checkout

The ESP's seed is the pinned base, the same file from every checkout. The layer's plugin must be the same bytes too, since its
CDHashes are in the trust cache. A worktree on 2026-11-12 built another `libvulkan_freedreno.dylib` (`919c6fb9…` against
`8c6958ba…`):
- Its `out/turnip-a830` had been copied from main, build directory included. Meson's coredata still named main's source tree.
- The `-Dtu-darwin-abi-dir` option names this checkout's `out/turnip-a830/abi`, so it differed and triggered `meson configure`. That
  regenerated every compile command against main's tree: `../../../../../../out/turnip-a830/mesa/src/...` instead of `../mesa/src/...`.
- Mesa's `vk_error`/`mesa_log` embed `__FILE__`, so the 51 longer strings moved everything after them.

Builds from fresh worktrees give main's bytes. Another worktree's fresh build that night gave the same dylib. On 2026-11-12, this
change's own worktree built Mesa from scratch and linked the plugin itself, and all three files equal main's: `NativeAdrenoMetal`
`d4ffaf27…`, `libvulkan_freedreno.dylib` `8c6958ba…`, `Info.plist` `9595a4d2…`. Its staged test seed did not (`f16615ae…` against
main's `f6176467…`, with the same staging stamp): APFS again. Two fixes:
- `build-turnip-a830.sh` sets the build directory up again when meson configured it for another source or build directory.
- The current `tooling/metal/check-bundle-paths.py` checks the linked inputs before staging. It rejects checkout and input-tree
  names, paths climbing out of `out/turnip-a830`, and home or per-user temporary paths. Plugin linking uses `ld -S` to omit the
  archive's debug map. Rust source paths also need to be remapped when building the bridge archive.
  [Metal bridge host audit](drivers/gpu-userspace.md#metal-bridge-host-audit)

### 9.5 Commands and tests

```sh
python3 tooling/persist/base-seed.py pin --esp <persist checkout>/out/persistent/esp-daily2-macos.img   # once: out/base/8f3331104e03c970/
python3 tooling/persist/base-seed.py show                       # checked again
python3 tooling/persist/base-seed.py diff out/base/8f3331104e03c970/scratch-data.img out/turnip-a830/stage/scratch-data.img
python3 tooling/userland/stage.py --live out/layer --gpu-bundle out/turnip-a830/NativeAdrenoMetal.bundle \
        --installed-trust out/base/8f3331104e03c970/kernel.macho.trustcache
python3 tooling/persist/build-esp.py --profile daily --default macos --layer out/layer ...   # docs/persistent-boot.md section 11
PIANO_SEED=$(python3 tooling/persist/base-seed.py path) ...      # a RAM image with the base (build-native-image.sh)
```

Host tests:
- `tooling/persist/test-data-store.py` part 5: pin from files and from an mtools ESP image, the refusals, a changed base, the daily
  profile's inputs, `--layer` and its refusals, `check_trust` for a resuming ESP, `diff` on seeds with an APFS superblock.
- `tooling/userland/test-stage.py` parts 1-2: `--gpu-bundle`, `dest_kind`, and the take-over with a kept copy under `/bin/sh` and
  `/bin/dash`: an update, the copy kept as the base's, the base's files back, a file the owner changed left alone, and no take-over
  when no copy can be made.
- `tooling/metal/check-bundle-paths.py --self-test`.
## Fix-image gate

**2026-11-28, host audit.** The audited installed configuration is `data-store-concurrent=2 data-store-write-back=1 data-persist=2`.
The audit preserves the v1 `SHNGDATA` encoding, bitmap layout and first-touch FUA order.

- **M4 transport.** Each in-flight request owns its UTRD, tag, command buffer and DMA range through a checked completion. A
  timeout or fatal interrupt quarantines the transport and retains potentially live DMA. A controller reset that clears
  doorbells without posting OCS leaves the transfers unconfirmed. A bad response tag fails its command while neighbors with
  valid completions can retire normally. The audit fixed concurrent publication of transport health and removed the one-slot
  panic path's ability to take a slot still owned by another CPU.
- **M5 barriers.** An earlier I/O or flush error used to block subsequent attempts to flush already acknowledged cached
  writes. A failed epoch now retains its dirty state and refuses writes for the boot, while a later fence may retry the
  whole-LUN flush. A successful retry clears dirty state and preserves the original error. For sleep, Data drains and flushes
  before the parent can enter Hibern8. Wake restores the link and verifies it with NOP before admission reopens. If Data's
  flush fails, the UFS parent leaves its link up. Write-back registers for sleep and clean shutdown even when link suspend
  is disabled, and uses write-through if registration fails. Reboot, power-off and detach close admission before the final
  flush and log an unconfirmed epoch if the bounded retry fails.
- **Store selection and Startup Disk.** Alternate Data partitions come from the CRC-checked LUN 0 GPT used at root start.
  NativeUfs rechecks that GPT before opening the store and refuses ambiguous entries. The read-only Startup Disk sysctl
  uses only the unique EFI System Partition from that GPT, with checked READ(10) bounds and a bounded FAT walk. It rejects
  truncated and cyclic directory or file chains and ambiguous names. Startup Disk validates the complete supported UniXNU menu in user space
  before probing configured paths. Independent Ubuntu file discovery remains available on a valid ESP.

**Host checks passed.** NativeUfs ran the eight suites in plain and ASan/UBSan builds with warnings treated as errors,
including 6,144 operations per write mode at depth eight, malformed responses beside valid requests, timeout/fatal/reset
recovery, flush failure and retry across sleep and shutdown, bound-store isolation, and 4,000 FAT mutations. NativeRamBlock's
regressions passed, including a byte-identical legacy serial transcript. Startup Disk passed its Swift tests with and
without ASan/UBSan, including 4,000 malformed TOML mutations. The arm64e NativeUfs and NativeRamBlock objects linked against
the 27.3 Mac17J collection on the 0077 kernel with zero unresolved imports and zero incompatible storage vtable slots. [NativeUfs host runner](../package/NativeUfs/tests/run-tests.sh) · [M4/M5 driver notes](drivers/data-store-m4-m5.md)

**Hardware gate pending under OWNER-1037.** The host models do not establish APFS's on-device callback ordering, cache
durability under physical power loss, or the installed link's behavior across sleep and wake. A controller that cannot
complete a flush cannot certify cached writes, and a clean-shutdown callback can log that failure but cannot veto power-off.
The fix image remains unqualified until an authorized disposable-store run exercises clean restart, power-off, sleep,
wake and cold-power recovery. The owner's store must resume with the same bound LBA, seed and generation before any
installed qualification.
