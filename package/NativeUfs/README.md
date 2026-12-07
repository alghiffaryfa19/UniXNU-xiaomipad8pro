# ShengUfs

SM8550 UFS transport and sheng persistent storage.

The historical native UFS root qualification applies to the iOS 17 path.

Build and interface details: [documentation](https://unixnu.com/drivers/sheng-ufs). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).

UniXNU's `scripts/build-sheng-source-drivers.py --with-storage-family`
compiles this driver and public IOStorageFamily 337.100.1 against XNU 12377
for arm64e iOS 26. Verified-root read policy remains enabled. These archives
still require family/APFS linkage and device qualification; they do not establish
an iPadOS 26 root boot. See the [migration procedure](https://unixnu.com/porting/migration#source-drivers).

The arm64e `build-arm-driver.py ShengUfs` entry now selects
`build-sheng-source-storage.py`. It builds a deferred public-source
IOBlockStorageDevice adapter and the board's SourceStorage runtime. The runtime
loads the original IOStorageFamily and APFS, checks the original base class
size, authenticates the 23F84 policies, registers the source classes, and starts
NativeUfs on the platform root. Its runtime metadata has a separate name and
inherits the original storage metaclass; its C++ class name is preserved for
compiler-generated arm64e pointer authentication.

`native-source-storage=1 native-ufs-root=1` selects this path. The root policy
tables travel in `kernel.macho.vroot`; only the owner public anchor is linked
into the kernel. On sheng it serves the iPadOS 27.0.1 (24A446) root and Data.

## Command path

Up to 32 commands run at once, one per command slot. The request list sits on
a write-combined page of its own, so slot s uses list entry s; without that page
16 slots use the even entries of the DMA region, so no two entries share a cache
line on this non-coherent stream. Region A holds slots 0 to 15 (slot 0 keeps the
original layout), region B slots 16 to 31. The last slot serves the panic path;
a full pool hands a freed slot to its oldest waiter.

Completion is polled by default (a 2 microsecond spin per waiting command).
With `native-ufs-irq=1` it uses the controller interrupt (GIC SPI 265) with
UTRCE, the fatal status bits and the UTRD interrupt bit, as Linux ufshcd in
legacy doorbell mode (`CompletionIrq.h`). The handler wakes the waiters of the
commands whose doorbell bits cleared. A wait polls for its spin budget
(`native-ufs-irq-spin=US`, default 200), then sleeps until its entry is
announced or a timeout of 1 to 8 ms; it always rechecks its own doorbell bit
and status, so a lost interrupt costs time and never a command. Bring-up, the
panic path, a system sleep's link commands and a caller that cannot block poll.

Page-aligned buffers are read and written by DMA straight into their pages
through a PRDT of up to 64 entries and 1 MiB per command; other buffers use the
slot's 128 KiB data area. A command answered with BUSY or TASK SET FULL is sent
again after a pause. Root window reads each take their own bounce buffer.

`native_ufs_dme_get` reads UniPro attributes. The sheng link runs HS-G5 Rate A
on two lanes in FAST mode, as the boot firmware leaves it.

## Tests

`tests/RootCommands.cpp` runs the production command code against a host model:
per-slot entries, descriptors, tags and data, the pool, busy retries, the panic
slot and the one-slot fallback. `tests/check_arm64_root_commands.py` runs it on
QEMU's UFS controller at EL1 with real cache maintenance, including eight
outstanding commands and a 512 KiB zero-copy read.

## Wi-Fi DMA window

The optional WCN7850 window maps 128 MiB at IOVA 0x10000000 using 64 two-MiB
blocks in its own SMMU context bank. The Wi-Fi allocator reports current use,
peak use and failures. sheng device checks reach interface readiness and
network traffic with zero DMA allocation failures.

The consuming kernel build compiles the driver. The board's
`scripts/check-wifi-dma.py` checks window capacity and allocation boundaries.

## UniXNU-piano copy

ShengUfs b11de87 (`UPSTREAM`) with the piano/SM8750 deltas, built as a k27 native kext by `tooling/k27/build-native-ufs.sh`:
- SM8750 register facts from the SoC layer: `GccUfs.h` and `SmmuTakeover.h` include `UniXNU-sm8750-common/kits/Sm8750Platform`
  (`NATIVE_UFS_SM8750=1`), the 1 MiB apps-SMMU window and the TLB sync after the stream bypass (as the SM8750 UniXNU ports).
- Root partition `UFS_ROOT_PARTITION` = `linux_rootfs` (SHNGROOT manifest, `tooling/native/make-root-manifest.py`).
- Phase A uses `native-ufs-root-part=macos_root data-store-part=macos_data` for persistent XNU boots.
  The root and Data labels must identify unique non-ESP GPT entries on LUN 0.
  An explicit name is matched in full, and a missing or ambiguous Phase A partition stops root publication.
  The legacy `linux_rootfs` and `linux_data` arrangements continue to use their existing arguments and defaults.
- Development build: no `NATIVE_VERIFIED_BLOCK` (windows published read-only without owner-signed block policies).
- Completion interrupt (opt-in, off by default): `native-ufs-irq=1` attaches SPI 265 through the kernel's `armcpu_spi_attach`
  (`package/common/PianoIrq.h`'s `SpiLine`; this kernel has no mask call, so the source is masked with IE and a storm at the
  distributor) and proves it with one TEST UNIT READY; refused or unproven, completion stays polled. Live: `machdep.native_ufs_irq`
  (0/1), `machdep.native_ufs_irq_spin` (microseconds), `machdep.native_ufs_irq_stats` (interrupts, completions per interrupt,
  sleeps and slept time, wake latency, misses). Eight lost interrupts in a row, a storm or a fatal status switch back to polling.
  MCQ is not used (no ITS in ArmCpu, and it needs a controller re-initialisation the takeover does not do).
  Host tests: `tests/CompletionIrq.cpp` (the model), `tests/CompletionIrqRace.cpp` (threads, also under TSan).
- `gScratch` allocated at start (the KC has no gap for a 128 KiB `__bss`).
- Power (`RootPower.h`, opt-in): `native-ufs-suspend=1` puts the link into Hibern8 for a system sleep and undoes everything on any
  failure; `native-ufs-ahit=MS` the controller's auto-hibernate at run time. [docs/drivers/ufs.md](../../docs/drivers/ufs.md) §12.
- Auto-hibernate with error recovery (`RootRecover.h`, 2026-11-29; off by default): `machdep.native_ufs_ahit` (live timer, ms),
  the auto-hibernate / UIC error rule at every poll, a link tier (Hibern8 exit) and a host reset (HCE, link start-up, power mode,
  device init) behind a doorbell gate, the commands in flight rung again; `native-ufs-recover=N` / `machdep.native_ufs_recover`,
  `_recover_test`, `_ah8_clk`, `_ahit_stats`. Host tests: `tests/RootRecover.cpp`. [docs/drivers/ufs.md](../../docs/drivers/ufs.md) §12.10.
- Interrupt aggregation (`RootQueue.h`/`CompletionIrq.h`, 2026-12-02; off by default): `native-ufs-iacr=1` writes UTRIACR (0x4c)
  with Linux ufshcd's legacy doorbell parameters — 31 completions or 2 x 40 us = 80 us per batch, whichever first — where the
  takeover otherwise keeps the hard disable; the read-back verifies IAEN and the parameters only (IAPWEN is write-only and never
  reads back), and a genuine mismatch disables aggregation again and falls back for this boot to the normal unaggregated IRQ
  mode — a boot-log notice, never a refused takeover. While active, the SCSI entries carry no I bit (one would bypass the
  coalescing; admin commands keep it) and the counter and timer reset before every handled batch; the word is re-written after
  a host reset (RootRecover.h's tier 2) and on the wake (RootPower.h), each re-arm verified the same way. Only meaningful with
  `native-ufs-irq=1`. Host tests: `tests/RootCommands.cpp` (the encodings, the enable, the fallbacks),
  `tests/CompletionIrq.cpp` (the per-batch reset, the I-bit rule), `tests/RootPower.cpp` (the wake).
  [docs/drivers/ufs.md](../../docs/drivers/ufs.md) §18.
- Read path speed (opt-in, all off by default): `native-ufs-perf=1` (per-second timing with `native-ufs-iolog`),
  `native-ufs-async=N` (read workers), `native-ufs-bounce=KiB` (up to 1 MiB per command), `native-ufs-maxio=KiB`,
  `native-ufs-nap=US`, `native-ufs-direct=1` (DMA into the client's pages), `native-ufs-fast=1`.
- Device state (every boot: `ufs-state:`, `ufs-clocks:`, `perf link:` lines) and `native-ufs-wb=1` (WriteBooster on as Linux
  `ufshcd_configure_wb`): [docs/drivers/ufs.md](../../docs/drivers/ufs.md) §14.
  [docs/drivers/ufs.md](../../docs/drivers/ufs.md) §13.
- Host tests: `tests/run-tests.sh` (the command, queue, link and power code against `tests/UfsModel.h`; the window reader's bounce
  sizes, `tests/RootWindowRead.cpp`; the direct reads' PRDT and command, `tests/RootDirect.cpp`;
  the legacy and Phase A GPT layouts and ESP discovery, `tests/StartupDiskEsp.cpp`).
