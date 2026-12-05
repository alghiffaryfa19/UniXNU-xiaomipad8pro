# UFS: NativeUfs (ShengUfs lineage) for qcom,sm8750-ufshc

Status: §1-§11 are the design as written on 2026-11-10; since 2026-11-11 NativeUfs is the root disk of native macOS (the
windows on `linux_rootfs`, the Data store's window: [`../data-store.md`](../data-store.md)). §12, the power side (system sleep and
auto-hibernate), 2026-11-11: **built, host-tested, linked into a KC; not run on the tablet**; off unless its boot argument is set.
Template: `README.md`.

## 1. Purpose and gate

Block storage for the macOS root (read-only, verified) and the Data volume (read-write window) on piano's UFS, so
that native sessions stop depending on the RAM seed. Gates **M3** (plan §5). Until M3 the boots use `RamBlock` + the Data
seed, and UFS is probed read-only.

Scope: adopt the link that UEFI left up (no PHY/clock cold init), single-doorbell transfer requests, LUN 0 only for
writes, named windows inside our own partitions. Out of scope: ICE/inline crypto, MCQ, clock gating, writes outside the
Data window. Hibern8 for a system sleep and the controller's auto-hibernate: §12 (opt-in).

## 2. Hardware facts

| Item | Value | Source | State |
|---|---|---|---|
| Host controller | `ufs_mem_hc: ufs@1d84000`, `qcom,sm8750-ufshc` / `qcom,ufshc` / `jedec,ufs-2.0`; `std` 0x1d84000 len 0x3000, `mcq` **0x1da0000** len 0x7000 (= std + 0x1C000) | `sm8750.dtsi:5698-5703`; `ufs-qcom.h:78` | verified |
| IRQ | GIC **SPI 265**, level-high (same number ShengUfs uses on sheng) | `sm8750.dtsi`; `ShengUfs/NativeUfs.cpp` | verified |
| SMMU | apps SMMU `0x15000000`, **SID 0x60** mask 0; `msi-parent` gic_its 0x60; node is **`dma-coherent`** | `sm8750.dtsi` ufshc node | verified |
| PHY | `ufs_mem_phy: phy@1d80000`, `qcom,sm8750-qmp-ufs-phy`; clocks ref (RPMH_CXO), ref_aux, qref (TCSR_UFS_CLKREF_EN); GDSC `GCC_UFS_MEM_PHY_GDSC` | `sm8750.dtsi:5675` | verified |
| Clocks / power | 8 clocks (core, bus_aggr, iface, unipro, ref = LN_BB_CLK3, tx0/rx0/rx1 symbol); OPP 100/403 MHz; reset `GCC_UFS_PHY_BCR`; GDSC `GCC_UFS_PHY_GDSC` (required-opp nom); interconnects ufs-ddr, cpu-ufs. GCC offsets: UFS GDSCR 0x77004, PHY GDSCR 0x9e000 | `sm8750.dtsi`; `UniXNU-sm8750-common/kits/Sm8750Platform/GccUfs.h` | verified; left on by UEFI: needs-boot |
| Lanes / gear | 2 lanes per direction; Linux forces HS-G5 Rate A on HW v5 | DT; `ufs-qcom.c:ufs_qcom_power_up_sequence` | verified |
| Piano supplies | vcc `vreg_l17b_2p5` (2.504 V), vccq `vreg_l1d_1p2`, PHY vdda `vreg_l1j_0p91`/`vreg_l3g_1p2`; reset GPIO tlmm 215 active-low; ICE deleted; QREF/REFGEN, reset-pad rail and VCCQ parent "left as firmware set them" | `sm8750-xiaomi-piano.dts:1650-1667` | verified |
| LUNs | 6 LUNs, 4096-byte logical blocks | `xiaomipad-8pro-mainline/docs/INSTALL.en.md:85` | verified |
| LUN 0 layout | ..., 34 `userdata` (Android), 35 `linux_rootfs` (60 GiB), 36 `linux_data` (~201 GiB on 512 GB units, ~61 GiB on 256 GB); LUN 0 = 124,552,192 blocks (512 GB) | `INSTALL.en.md:208-228`, `README.en.md:61` | verified |
| Crypto | `crypto@1d88000` ICE, removed on piano (`qcom,ice` deleted) | piano dts | verified |

## 3. Ubuntu as the specification

Kernel `linux-sm8750-piano` v1.1.0, `drivers/ufs/host/ufs-qcom.c`, `drivers/ufs/core/ufshcd.c`. Read, do not copy.

- **Binding:** `ufs_qcom_of_match` (:3038) has no sm8750 entry; piano binds through generic `qcom,ufshc` without
  drvdata (no `BROKEN_LSDBS_CAP`, no `no_phy_retention`). Config `piano-persistent.config:5-8` builds UFSHCD, UFS_QCOM
  and the QMP UFS PHY in; crypto and BSG off.
- **Cold path we do not repeat:** `ufs_qcom_init` (:1594: resets, PHY, ICC, reset GPIO, lane clocks, caps, ICE) and
  `ufs_qcom_hce_enable_notify` (:620: pre = `ufs_qcom_power_up_sequence` :519 — host+PHY reset, phy init/mode/power-on/
  calibrate, UniPro mode, then lane clocks; post = hibern8 check, HW clock gating via CFG2 0xE0, ICE). Native XNU
  relies on UEFI's UFSDxe having done all of this.
- **Device bring-up order (for the adoption path's sanity checks):** `ufshcd_hba_enable` (:5135) → `ufshcd_link_startup`
  (:5264, DME_LINKSTARTUP) → `ufshcd_verify_dev_init` (:5362, NOP OUT/IN) → `ufshcd_complete_dev_init` (:4967,
  set fDeviceInit, poll clear) → `ufshcd_probe_hba` (:9423, power mode change) → `ufshcd_add_lus` (:9185) and the well-known
  LUs (`ufshcd_scsi_add_wlus` :8445).
- **MCQ (Linux only):** `use_mcq_mode` defaults to true (:113); `ufs_qcom_mcq_config_resource` (:2321) maps `mcq`,
  `ufs_qcom_op_runtime_config` (:2343) places SQD/SQIS/CQD/CQIS at MCQ config + 0x5000/0x5040/0x5080/0x50C0 (stride
  0x100), `ufs_qcom_config_esi` (:2429) uses ITS MSIs. So Linux on piano most likely runs MCQ+ESI (inferred from DT and
  code; confirm from a saved dmesg). We do **not** follow it: XNU uses the legacy doorbell.
- **Vendor registers worth reading only:** HW_VERSION 0xE4, CFG0/1/2 0xD8/0xDC/0xE0, SYS1CLK_1US 0xC0, H8 counters
  0x2700-0x2710 (`ufs-qcom.h:100-157`).
- **Partitions:** found by name only (`root=PARTLABEL=linux_rootfs`, `tools/build-persistent-boot.py`).
  `docs/FLASHING.en.md` rules (never `vbmeta`, `dtbo`, `persist`, `_b`, `--set-active=b`). The RAM maintenance image
  (`initramfs/piano-maint`) mounts nothing and prints LUNs and `sgdisk -p`.

## 4. UniXNU template to build on

**Base: `ShengUfs` b11de87** (runtime class `NativeUfs`; doc `UniXNU/docs/porting/ufs.md`, `docs/drivers/sheng-ufs.md`).
It already carries the macOS 27.3 pieces piano needs (owner Data window, read-only verified root, root publication by
volume UUID, apfs boot shim) on UniXNU-sheng. **SM8750 deltas from `UniXNU-Odin3/drivers/NativeUfs` (6d58c09)**, the
SM8750 fork used on OnePlus 13T/Ace 6/Odin 3 (`NATIVE_UFS_SM8750` ifdefs; Pagani's own copy is an unchecked-out
submodule `IssacL04/UniXNU-Pagani-Drivers`).

What ShengUfs does (keep): `NativeUfs : IOService` starts only with `native-ufs-probe`/`native-ufs-root`
(:2421); `hostBringUp` (:1138) maps the HC, puts stream 0x60 in SMMU pass-through, takes over the request list, sends
START STOP UNIT (active) to well-known LU 0xD0 (:1370); reads the link with DME_GET and leaves it (HS-G5 A x2 FAST);
GCC is read only (`GccUfs.h`). Legacy single doorbell (UTRLDBR 0x58), 32 slots (`RootTransportLayout.h:16`, last slot
kept for the panic path; falls back to 1 slot without contiguous memory), max 1 MiB/command, 64-entry PRDT, 128 KiB
bounce area, completion by SPI + UTRCE with 200 us polling first. Probe mode 3 loops 6 LUNs with TUR/READ CAPACITY
and requires 4096-byte LUN 0 (:628, :663); GPT scan by name (`native_ufs_part_find` :1600). `NativeUfsBlock :
IOBlockStorageDevice` (:1800) exposes named windows, reports 512-byte blocks over 4 KiB device reads; all writes refused
(`doAsyncReadWrite` :2127) except the Data window (`data-persist=2`, :1409-1416: window at the end of the partition,
clear of the root image + 4 MiB guard, at most a quarter of it).

Changes for piano:
1. **MCQ guard** from Odin3 `RootQueue.h:hostStopQueue`: refuse takeover if CAP bit 30 and MCQ enable (0x300 bit 0) are
   set; require HCS ready, doorbells 0x58/0x78 idle, no fatal IS before clearing 0x24/0x60. If UEFI ever leaves MCQ on,
   the options are a clean switch back to SDB (open question) or MCQ support (not planned).
2. **SM8750 link handling** from the same fork: disable AHIT (0x18), hibern8 exit (UIC 0x18) and a DME_GET probe via
   0x90/0x94 before the first command.
3. **Partitions:** piano has no `unixnu` partition; the macOS windows live in partitions carved from the tail of
   `linux_data` at M3 (plan §6): `macos_os`, `macos_systemos`, `macos_data`, or one `macos` partition with
   ShengUfs-style windows. Decision: prefer **one partition with windows** (matches ShengUfs's `[userdata]`
   `first_lba/last_lba/lba_bytes` model and its verified-root guard) unless the APFS images need separate GPT entries.
   Partitioning procedure: ours (RAM maintenance image, `resize2fs` + `sgdisk`), not UniXNU's
   `scripts/dual_sys/partition.py` (F2FS userdata, TWRP).
4. **Coherency:** DT says `dma-coherent`; ShengUfs assumes non-coherent (write-combined list page, cache maintenance).
   Keep the maintenance (harmless) and note it.
5. The display SMMU window code also lives in this component (`dpuEnable`, see `display.md`); piano stream IDs there.

## 5. IOKit family / ABI

`IOBlockStorageDevice` (IOStorageFamily) → IOBlockStorageDriver → IOMedia (GPT scheme) → APFS. No IOSCSI families:
UPIU and SCSI CDBs are built in the driver. The root is matched by volume UUID (`RootPublication.h`,
`payload.adt.root_match_volume_uuid`).

## 6. Boot args

`native-ufs-probe=N` (read-only probe levels; 3 = LUN loop), `native-ufs-root=1` (publish root windows),
`native-ufs-diagnostics=1`, `native-ufs-stats-delay`, `data-persist=1` (prove the window) / `=2` (writes on),
`native-source-storage=1` (source-storage runtime), `apfs-boot-shim=1`, `log=1`. UniXNU-sheng's macOS set:
`native-source-storage=1 native-ufs-root=1 log=1 data-persist=2 exec-log=1 apfs-boot-shim=1`.

`piano-disk-identity=0` (NativeUfs and NativeRamBlock, `package/include/PianoDiskIdentity.h`; default 1 since 2026-11-12): the
old identity. By default each root window and the Data disk publish "Protocol Characteristics" (UFS, Internal) and "Device
Characteristics" (vendor Xiaomi, product "UFS 4.0 OS" / "UFS 4.0 SystemOS" / "UFS 4.0 Data" (RAM Data without a store),
solid state), so diskutil lists them as "internal, physical" with Protocol UFS and Solid State Yes, and their media are named
"Xiaomi UFS 4.0 OS Media" etc. (before: "external, physical", "Native OS Media", "Native Owned RAM block storage Media"). Names
only: every lookup goes by volume UUID. The "Disk Image Driver for MacOS X" seen in ioreg is Apple's IOHDIXController (the disk
image driver every Mac has), not one of these disks.

## 7. Kernel archive / component

`components`: `ShengUfs` (pinned b11de87) + a piano SM8750 patch set in this repo (or the Odin3 `NativeUfs` if it
reaches parity for macOS); `[kernel] archives`: `component:ShengUfs`, a piano `build-piano-source-storage.py` modelled
on `build-sheng-source-storage.py --policy-dir scripts/policies/macos-27.3-26C5035r`, `component:RamBlock` (kept for
the seed path). `[userdata]` block with the window LBAs after M3; no per-unit values committed (they differ between
256 GB and 512 GB units: read them from the GPT at build time).

## 8. Hardware test plan

All steps from a `fastboot boot` RAM image, cable connected, owner present.

1. **M2, `native-ufs-probe=1..2`:** map, read CAP/VER/HCS/IS, MCQ enable bit, doorbells, HW_VERSION, DME_GET of the
   gear. No command issued. Pass: HCS ready, doorbells idle, MCQ off (or a clean refusal), HS-G5 x2.
2. **M2, probe 3:** NOP/TUR/READ CAPACITY on 6 LUNs, block size 4096 on LUN 0, GPT names match `sgdisk -p` from the
   RAM maintenance image.
3. **M3a, read-only reads:** hash a known range of `linux_rootfs` (and a raw range of LUN 0) in XNU and compare with
   the same range hashed on Ubuntu. Read throughput at QD 1/8/32 vs Linux (UniXNU's ufs.md performance section is the
   reference method).
4. **M3b, partition change** (RAM maintenance image, not XNU): shrink `linux_data`, create the macOS partition(s), write
   the APFS containers built by the VM recipes, verify SHA-256; rollback = `RESTORE-20261110.md` scenario C (GPT
   backup reload per LUN, `partx -u`, diff `sgdisk -p` against `gpt.txt`, restore partitions).
5. **M3c, root from UFS:** `native-ufs-root=1`, Data still from the RAM seed. Then `data-persist=1` (window proof),
   then `=2`. Pass: a file written in macOS survives a reboot, Ubuntu's `linux_rootfs`/`linux_data` hashes unchanged.
6. **Soak:** the 13T record has "a UFS read timed out after 297989 reads" (`oneplus13t.toml:176-182`): run a long
   read soak (e.g. 1 M reads) and check timeout handling (abort + retry, not panic).

Fail-safe: everything before M3b is read-only by construction (`reportWriteProtection` true, writes refused); a hang or
panic is a reboot into Ubuntu.

## 9. Fallback

`RamBlock` + Data seed (plan M2 path). If takeover is refused (MCQ, busy doorbells), the driver logs and does not
publish; the RAM root keeps booting.

## 10. Open questions

1. Does piano's UEFI UFSDxe (stock binary in the pinned Mu platform) leave the controller in SDB or MCQ mode, and with
   doorbells idle at ExitBootServices? → M2 probe 1. If MCQ: can the HLOS switch MCQ off and re-enable SDB without a
   host reset (which would need the PHY cold path)?
2. Does Gunyah leave stream 0x60 in bypass for the HLOS, so ShengUfs's SMMU pass-through write works? (sheng: yes;
   SM8750 13T: yes by inference from the host-verified record.) → M2.
3. One partition with windows or three GPT entries? Decide with the image recipes before M3b.
4. The 13T read timeout after ~300 k reads: is it fixed in b11de87 ("8 concurrent commands, Linux-ufshcd-like
   queueing" per the 27.3 note) or SM8750-specific? → read ShengUfs history; soak at M3a.
5. Do we need any write path to the GPT (slot-success attribute for M4, plan §5)? If so it is a separate, explicitly
   gated write path, not the Data window.

## 11. Licence note

`ufs-qcom.c`/`ufshcd.c` (GPL-2.0) are read as the specification only; the UFSHCI register layout is the JEDEC
standard. ShengUfs and the Odin3 fork are reused under their own licences (check `LICENSE` in each repo before
copying). No Linux code is copied.

## 12. Power: system sleep (`native-ufs-suspend=1`) and auto-hibernate (`native-ufs-ahit=MS`)

Status 2026-11-11: **built, host-tested, linked into a KC with the k27 0063 kernel; not run on the tablet.** Both are off by default:
without them NativeUfs is not in the power tree, never holds its queue and AHIT stays 0, as before. The contract this implements:
[`../power.md`](../power.md) §4 and `package/include/PianoPowerContract.h`. Code: `package/NativeUfs/RootPower.h` (the sequence,
shared with the host harness), `NativeUfs.cpp` (the power-tree join, `setPowerState`, the exports), `RootQueue.h`
(`hostLinkCommand` also takes DME_HIBERNATE_ENTER), `RootCommands.h` (the hold in `hostSlotTake`), `package/NativeRamBlock/PowerHold.h`
(the Data disk's part). Facts are marked as in `../power.md` (**verified**; **spec**: UFSHCI as JEDEC JESD223 describes it and Linux
`ufshcd.c` / `ufs-qcom.c` read as the specification only, nothing copied; **inferred**; **needs-boot**).

### 12.1 Facts

| Fact | State | Source |
|---|---|---|
| CAP `d5c7031f`: UFSHCI 4.0 (VER `400`), bit 23 AUTOH8 set (the controller has auto-hibernate), 32 transfer slots, MCQ capable (bit 30), legacy doorbell available (bit 29 clear) | verified | `NativeUfs: HC cap=` on every boot of 2026-11-10/11 |
| UEFI hands over with AHIT 0 and the link in Hibern8 (TX lane 0 FSM 1); RootQueue.h's DME_HIBERNATE_EXIT brings it to 5 on every boot. UEFI's driver entered Hibern8 itself: the enter and the exit both work on this link and device | verified (exit), inferred (enter) | `LINK tx=1->5 ... ahitBefore=0`; [`../bringup-debugging.md`](../bringup-debugging.md) |
| GCC as UEFI leaves it: UFS_PHY GDSC `fa22f800` (on), AXI `08000001`, AHB `88000003` (hardware-gated), aggre AXI `08000001` | verified | `NativeUfs: GCC gdsc=` |
| AHIT (0x18): bits 9:0 the idle timer, 12:10 its scale (0 1 µs, 1 10 µs, 2 100 µs, 3 1 ms, 4 10 ms, 5 100 ms); 0 turns auto-hibernate off | spec | UFSHCI; `ufshcd.c` (`UFSHCI_AHIBERN8_*`) |
| With AHIT set the controller enters Hibern8 by itself when the timer runs out with no transfer, task or UIC command outstanding, and leaves it for the next doorbell. With AHIT 0 a link in Hibern8 stays there until DME_HIBERNATE_EXIT: a doorbell then never completes | spec | UFSHCI |
| Linux's default with AUTOH8: 150 ms (`ufshcd_init`), so Ubuntu on this tablet most likely runs with auto-hibernate on (with MCQ, and with ufshcd's error handler behind it: host reset and link start-up) | spec; inferred for Ubuntu | `ufshcd.c` |
| DME_HIBERNATE_ENTER (0x17) / EXIT (0x18): UCCS (IS bit 10) with UCMDARG2[7:0] = 0, then UHES (IS bit 6) / UHXS (bit 5), and HCS.UPMCRS (bits 10:8) = 1 PWR_LOCAL; Linux requires exactly PWR_LOCAL of both and waits 500 ms (`ufshcd_uic_pwr_ctrl`, `uic_cmd_timeout`) | spec | `ufshcd.c` |
| Linux enters Hibern8 only with its queue quiesced (system suspend after the SCSI layer's SYNCHRONIZE CACHE; clock gating when idle) | spec | `ufshcd.c` `__ufshcd_wl_suspend`, `ufshcd_link_state_transition` |
| MPHY TX_FSM_STATE (attribute 0x41, TX lane 0) = 1: the lane is in HIBERN8; ufs-qcom checks exactly this of a hibernated link | spec | `ufs-qcom.c` `ufs_qcom_check_hibern8` |
| Before any driver's off, IOPMrootDomain syncs the file systems (`disk_sync_callout` → `sync_internal`) and suspends the user tasks (`tasks_system_suspend`, then `vm_pageout_wait` up to 10 s): little I/O is left to meet the hold | verified | k27 `IOPMrootDomain.cpp` |
| Children in the power tree go to off before their parent and come back after it (the parent's will-change notifies the children and waits for them; the did-change of a power rise notifies them after the parent's `setPowerState`); siblings run in parallel | verified | k27 `IOServicePM.cpp` (`notifyRootDomain`, `notifyChildren`) |
| `setPowerState` returning an error is treated as an acknowledgement (`(result == IOPMAckImplied) \|\| (result < 0)`): a driver cannot cancel a system sleep that way, and k27 0062 has no driver veto (its only abort is a CPU that does not park); k27 0064 adds one, opt-in (`piano-sleep-cancel=1`, `pianopower::cancelSystemSleep` from kOff or PreSleep, `power.md` §3.7); NativeUfs calls it with `native-ufs-suspend-cancel=1` (2026-11-12, §12.3) | verified | k27 `IOServicePM.cpp` `driverSetPowerState`; `patches/k27/0062-*`, `0064-*` |

### 12.2 What NativeUfs holds, and what stays on (the votes are UEFI's)

NativeUfs holds **no** clock, GDSC, regulator, RPMh or interconnect vote: it never writes GCC, TCSR, the QMP PHY or the PMIC
(`GccUfs.h`: read-only probes; it has no RPMh client). Everything below is as UEFI's UFS driver left it and stays so through a
sleep, with or without `native-ufs-suspend`:

| Resource | What | State natively |
|---|---|---|
| GCC branches | `GCC_UFS_PHY_AXI` 0x77018, `_AHB` 0x77028, `_TX_SYMBOL_0` 0x7702c, `_RX_SYMBOL_0` 0x77030, `_UNIPRO_CORE` 0x7706c, `_ICE_CORE` 0x7707c, `_PHY_AUX` 0x770bc, `_RX_SYMBOL_1` 0x770d8, `GCC_AGGRE_UFS_PHY_AXI` 0x770f0 | enabled (the line at the join and at each suspend prints them) |
| GDSCs | `GCC_UFS_PHY_GDSC` 0x77004, `GCC_UFS_MEM_PHY_GDSC` 0x9e000 | on |
| Reference clocks | the device's `ref_clk` (RPMh `LN_BB_CLK3`), the PHY's ref (RPMh CXO), qref (`TCSR_UFS_CLKREF_EN`) | whatever UEFI requested (RPMh votes of its own session, or none) |
| Supplies | vcc `vreg_l17b_2p5`, vccq `vreg_l1d_1p2`, PHY `vreg_l1j_0p91` / `vreg_l3g_1p2` | as UEFI set them |
| Interconnect | `ufs-ddr`, `cpu-ufs` BCM votes | none from NativeUfs; UEFI's, if it made any |

Consequence (**inferred**): Ubuntu found UFS clocks that never reached a zero reference "ultimately blocking CXO shutdown"
(`../ubuntu-history/kernel.md` §2.1); natively every one of them stays enabled, so CXO shutdown (aosd), and possibly CX collapse,
stay out of reach whatever NativeUfs does with the link. Hibern8 saves the link's own power (both M-PHY ends idle, the device's
link layer down) and is the precondition of any gating. Not done here, each a later, separately gated step with its facts
qualified first: the GCC branches and the GDSC gated with the link in Hibern8 (Linux: `ufshcd_setup_clocks` off, ufs-qcom's lane
and device ref clock control), the PHY powered down (only with the link off), the device in UFS-Sleep (START STOP UNIT power
condition 2 to the device well-known LU) with vcc off. Those would be the first writes NativeUfs ever makes to GCC: a gated branch
touched again before it is ungated stalls the bus (the DWC3 lesson, `../power.md` §4).

### 12.3 The system sleep

```
IOPMrootDomain: file systems synced, user tasks suspended, kIOMessageSystemWillSleep
NativeRamBlock off (NativeUfs's power child; only with the Data store open read-write)
  under its gate (no request half done): SYNCHRONIZE CACHE through the store (native_ufs_store_sync)
    ok: new requests wait (held)          failed: native_ufs_power_veto, nothing held (the sleep goes on with UFS up)
NativeUfs off (RootPower.h hostSuspend), every step bounded:
  1 preconditions: no veto, the transport up and not quarantined, no panic          else: abort, nothing touched
  2 hold: no command takes a slot from now on (hostSlotTake waits)
  3 drain: every command admitted before has given its slot back (<= 1000 ms); no doorbell (0x58, 0x78); no fatal IS
  4 SYNCHRONIZE CACHE (slot 0) when a window takes writes (the store, the development build's root windows)
  5 auto-hibernate off: AHIT saved, 0 written and read back
  6 DME_GET TX lane 0: 1 already (the timer's Hibern8): done; else DME_HIBERNATE_ENTER, UHES, PWR_LOCAL, DME_GET = 1
  steps 2-5 fail: AHIT back, the queue released, the link untouched
  step 6 fails: the link back first (as a wake does), then AHIT and the queue
... k27 0062 suspend-to-idle ...
NativeUfs on (hostResume): DME_GET; DME_HIBERNATE_EXIT when 1; DME_GET != 1; NOP OUT through slot 0; AHIT as saved; queue released
  a failed attempt: logged with IS/HCS/TX, retried after 10, 50, 200, 1000 ms (5 attempts, <= ~8 s in all); a quarantined
  transport (a command timed out: the controller may still own its buffers) ends the attempts at once; after the last: panic
  (the root disk cannot come back; every write acknowledged before the sleep is on the medium)
NativeRamBlock on: its held requests released
```

- **The abort is NativeUfs's part only, unless asked.** An aborted suspend puts everything back as it was (queue released, AHIT, the
  link active and proven by a NOP OUT) and the system sleeps with UFS up, which is exactly the behaviour before; the line says so.
  **Since 2026-11-12, `native-ufs-suspend-cancel=1`** (default 0; host-tested, not run) turns the aborts a sleep must not happen in
  into a cancel of the whole sleep (k27 0064's `pianopower::cancelSystemSleep` from the kOff, honoured only with
  `piano-sleep-cancel=1`, `../power.md` §3.7): `RootPower.h` `UfsAbort` records why the suspend was aborted and `ufsCancelWanted`
  takes a power child's veto (the Data store did not sync: data not yet safe), I/O in flight (commands past the 1000 ms drain, or a
  doorbell set with the queue drained), the cache not synced, and a link that cannot go into Hibern8 (a fatal status, AHIT stuck, the
  UIC refusing, the enter failing: undone first, so the link is up again); not a precondition (the transport not up, quarantined, a
  panic in progress: the disk is no worse asleep). The cancel comes after the undo, so the queue runs again at once; the kernel then
  wakes every driver as after an aborted park (`piano.cancelled`). Refused (no 0064, `piano-sleep-cancel=0`): the sleep goes on with
  UFS up, as before. Without the argument such an abort logs that it would have asked. `tests/RootPower.cpp` checks the kind of
  every abort and which of them cancel.
- **The Data disk.** Its store's writes are FUA (`PersistOverlay.h`): every acknowledged write is on the medium before it
  completes; the sync is belt and braces. Holding the disk at its own gate (not only in NativeUfs) keeps a multi-block request (the
  pages, then the bitmap block) from straddling the sleep, so the store at the cut-off is exactly the acknowledged one.
- **Requests in the sleep window** (after the holds and before the freeze, after the thaw and before the wake's on) wait; they run
  after the link is back and never reach a hibernated link (host-tested). The panic path does not wait: a panic in that window
  cannot write through a hibernated link (its commands time out), no loss on this board (no panic log on UFS).
- `native_ufs_dme_get` refuses while the queue is held.
- The order needs NativeRamBlock to be NativeUfs's power child (`native_ufs_power_parent`, `addPowerChild`); with Data volatile it
  does not join and only the root windows are synced (the development build writes them in place).
- Worst cases (failure paths only; the normal case takes milliseconds): off <= ~1 s drain + the sync's 10 s timeout + ~1 s of UIC
  waits; on <= ~8 s before the panic. Both synchronous (`kIOPMAckImplied`), which IOKit allows (it only records a slow call);
  IOPMrootDomain's sleep/wake watchdog is far above.

### 12.4 Auto-hibernate at run time: the evaluation

`native-ufs-ahit=MS` (10 .. 100000; AHIT rounded up to the 1, 10 or 100 ms step; refused without AUTOH8, outside the range, or when
the value does not read back) sets AHIT once the bring-up is done (after the first TEST UNIT READY). A suspend sets it to 0 for the
sleep and the wake restores it.

- **What it saves (inferred until measured):** with the screen on the disk idles nearly all the time between bursts; the link in
  Hibern8 instead of HS-G5 x2 idle saves both M-PHY ends' and the device link layer's power, plausibly tens of mW (1-2 % of the
  ~3 W screen-on budget, `../power.md` §1). It is also the precondition of any later clock gating at run time.
- **What it costs:** the first command after an idle period pays the Hibern8 exit (hundreds of µs to a few ms); the commands'
  timeouts (200 ms and more) cover it many times over. A 1 s timer keeps the exits rare under interactive use; 150 ms is Linux's.
- **Risks:** (1) natively there is **no error recovery**: Linux answers an auto-hibernate enter or exit error (UHES/UHXS with a bad
  UPMCRS, a UIC error) with ufshcd's error handler (host reset, link start-up, the device initialised again); NativeUfs has none
  (that cold path is UEFI's), so such an error makes the next command time out and the transport is quarantined: the root disk is
  gone until a reboot. (2) A software UIC command racing the timer: NativeUfs's only run-time UIC user is `native_ufs_dme_get`
  (local attributes, legal in Hibern8); the suspend writes AHIT 0 before its own. (3) Nothing on this board has run it: UEFI hands
  over with AHIT 0, and Ubuntu's (presumed) use is with MCQ and the error handler. In favour: AUTOH8 is in CAP, and a Hibern8
  enter and exit on this link happen on every boot (§12.1).
- **2026-11-29 (ufs-ahit):** risk (1) is answered by §12.10 (detection and recovery, host-tested, not run on the tablet), and the
  timer is now also a live switch (`machdep.native_ufs_ahit`), so the A/B needs no image of its own.
- **Recommendation:** test `native-ufs-ahit=1000` (image `ufsahit`: idle desktop, A/B against `base`), then 150; keep it out of the
  daily profile until a long soak (hours of mixed use, a build, a large copy) shows no timeout and the gain is measured.

### 12.5 Boot arguments and lines

| Argument | Default | Meaning |
|---|---|---|
| `native-ufs-suspend=1` | 0 | NativeUfs (and the Data disk, with its store open read-write) in the power tree: §12.3. Exactly `1`; any other value is off |
| `native-ufs-ahit=MS` | none (AHIT 0) | the controller's auto-hibernate after MS ms idle: §12.4 |
| `native-ufs-suspend-abort-test=N` | 0 | a test's switch: suspend N is aborted as "I/O in flight" before anything is held or touched (no hold, drain, sync or UIC command), so the cancel path is proven with the link never in Hibern8 (`../power.md` §6 test C2) |
| `native-ufs-suspend-cancel=1` | 0 | (with `native-ufs-suspend=1`) a suspend aborted for a state the system must not sleep in (Data store not synced, I/O in flight, cache not synced, the link not into Hibern8) asks the kernel to cancel the whole sleep (k27 0064, `piano-sleep-cancel=1`): §12.3 |
| `native-ufs-recover=N` | 2 | (2026-11-29) the link recovery of §12.10: 0 none (a fault quarantines the transport as before), 1 link tier only, 2 link tier and host reset, 3 as 2 also when auto-hibernate never went on. Modes 1-2 are armed only once auto-hibernate went on (boot argument or sysctl) |

```
NativeUfs: power: native-ufs-suspend=1: in the power tree; a system sleep holds and drains the queue, syncs the cache, turns auto-hibernate off and puts the link into Hibern8; any failure first undoes it and the sleep goes on with UFS up
   (with native-ufs-suspend-cancel=1: "... and the kernel is asked to cancel the sleep (native-ufs-suspend-cancel=1)")
NativeUfs: power: suspend 2 aborted (I/O in flight (drain: commands still running after 1000 ms)): asked the kernel to cancel this sleep (native-ufs-suspend-cancel=1): cancelled, nothing is suspended (1 cancelled, 0 refused)
NativeUfs: power: suspend 2 aborted (I/O in flight): a sleep that should not happen; native-ufs-suspend-cancel=1 would ask the kernel to cancel it   (without the argument)
NativeUfs: power: UFS clocks and GDSCs as UEFI left them (NativeUfs holds no vote to drop): GDSC fa22f800, PHY GDSC ..., AXI 08000001, AHB 88000003, UniPro ..., ICE ..., TX symbol 0 ..., RX symbol 0/1 .../..., PHY aux ..., aggre AXI 08000001
NativeRamBlock: power: native-ufs-suspend=1: the Data disk is NativeUfs's power child (...)          (the store open read-write only)
NativeUfs: auto-hibernate: on (native-ufs-ahit=1000): AHIT 00000fe8, the controller takes the link into Hibern8 after 1000 ms without a command and back at the next one
-- per sleep --
NativeRamBlock: suspend 1: store synced in N us (state 2, generation G, P pages present); new requests held
NativeUfs: suspend 1: queue held and drained in 0 ms, cache synced, auto-hibernate was off, link into Hibern8 (TX lane 0 5 -> 1) in N us; N us in all
NativeUfs: suspended: UFS clocks and GDSCs as UEFI left them (...)
IOCPUSleepKernel enter (piano: suspend-to-idle) ... IOCPUSleepKernel exit (piano: timer)
NativeUfs: resume 1: link out of Hibern8 (TX lane 0 1 -> 5), NOP OUT answered, auto-hibernate off, queue released (N commands had waited) in N us
NativeRamBlock: resume 1: requests released (N waits across the sleep)
-- failures --
NativeUfs: suspend N ABORTED at <step>: <why> (IS ... HCS ... doorbells .../...): queue released, link untouched; this sleep goes on with UFS up
NativeUfs: suspend N: Hibern8 enter FAILED: ...: bringing the link back     then     ... ABORTED at Hibern8 enter: ... link up again (TX lane 0 1 -> 5, NOP OUT answered) ...
NativeUfs: resume N: attempt K of 5 FAILED at <step>: <why> (IS ... HCS ..., TX lane 0 ... -> ...); retrying
panic: NativeUfs: the UFS link did not come back (resume N): <step>: <why>; IS ... HCS ... doorbell ...; M commands waited for it. Every write acknowledged before the sleep is on the medium.
NativeRamBlock: suspend: the store's cache sync FAILED (N us): the Data disk keeps running and NativeUfs leaves the link up for this sleep
```

### 12.6 Host tests

`package/NativeUfs/tests/run-tests.sh` (plain and ASan/UBSan) builds the production `RootCommands.h`, `RootQueue.h` and
`RootPower.h` against the register model `tests/UfsModel.h` (ShengUfs's and UniXNU-Odin3's fault fixture, extended with Hibern8
enter, auto-hibernate, the doorbell rule in Hibern8 and the order of events). `RootCommands.cpp`: their command, slot, quarantine,
MCQ-guard and link tests, unchanged in what they assert, with the new code compiled in (no Hibern8 enter, no hold, no AHIT on
today's path). `RootPower.cpp`: the AHIT encoding and refusals; suspend and wake with and without a writable window, with AHIT on
and with the timer's Hibern8; a command issued during the sleep (it waits, runs after the link is back, never into Hibern8); every
abort before the link; every failure at the enter (the link back before the release); an undo or a wake that cannot (five logged
attempts, the backoff, the panic with the queue still held); the panic path. `package/NativeRamBlock/Test/run-tests.sh` `power`:
`PowerHold.h` on a store with a volatile write cache and power cuts.

### 12.7 Build

```sh
package/NativeUfs/tests/run-tests.sh && package/NativeRamBlock/Test/run-tests.sh
K27_KERNEL=$PIANO_K27_TREE/out/k27/kernel-k27-0063-native.macho PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh
tooling/k27/build-pm-test-images.sh ufssleep0 ufssleep1 ufsahit ufsahitsleep ufsmeasure     # out/ram-pm-<name>, out/ram-pm-dump
```
Built offline 2026-11-11 in a worktree (inputs cloned from the main checkout; the Turnip stage's seed `8f333110`, so Data volatile by
the store guard; main at `9867677`): KC with the 21 native kexts `ec08b6ec615c3a58…` (kernel `ee596f39be1ded3c…`, vtable checks
clean, the native kext rule passed); images `ram-pm-ufssleep0` `c9911d1c…`, `ufssleep1` `21ce6e8b…`, `ufsahit` `fbff2d53…`,
`ufsahitsleep` `0cb35956…`, `ufsmeasure` `66dc3682…`. Rebuild in the main checkout before a run.

### 12.8 The tablet tests (batched; in the order of risk, after `../power.md` §6 S1 and S2 passed)

Every image is a RAM boot with `piano-reset-after` and every reset into ABL; the store follows `build-ram-images.py`'s guard
(another seed: Data volatile, only the root windows take part). The root windows are the installed system's own `linux_rootfs`
windows, written in place by the development build: a UFS failure here touches the real root disk, which is why the abort undoes
everything and why U1 isolates the UFS part with the CPUs in WFI.

| # | Image | Risk | Pass (lines) | On failure |
|---|---|---|---|---|
| U1 | `ram-pm-ufssleep0` (600 s; S1 + `native-ufs-suspend=1`) | medium: the first Hibern8 enter by our code; a wake that fails panics | at boot the two `NativeUfs: power:` lines; per cycle (3) `NativeUfs: suspend N: … link into Hibern8 (TX lane 0 5 -> 1)`, 0062's `woke after 30.0 s by timer`, `NativeUfs: resume N: link out of Hibern8 (TX lane 0 1 -> 5), NOP OUT answered`, the desktop and the USB console back; no `ABORTED`, no `FAILED` | an `ABORTED at <step>` line: the step and the registers say which fact was wrong (the sleep went on with UFS up: compare with S1); a panic or a stall after the wake: the mailbox's last `resume` line; keep `native-ufs-suspend` off |
| U2 | `ram-pm-ufssleep1` (600 s; S2 + it) | as U1, CPUs in ret | as U1; `machdep.piano_sleep` as in S2 | as U1 |
| U3 | `ram-pm-ufsahit` (900 s; `native-ufs-ahit=1000`, no sleep) | medium: run-time Hibern8 with no error recovery | `NativeUfs: auto-hibernate: on (native-ufs-ahit=1000): AHIT 00000fe8`; desktop as `base`, no `UFS ROOT FAILURE`, no I/O timeout; 10 min idle at the login window, then a burst (open apps, a large copy); PianoPower's lines for the A/B with `base` (minutes 2-9, cable out) | a timeout panic or a hung desktop: auto-hibernate stays off; record the last lines |
| U4 | `ram-pm-ufsahitsleep` (600 s) | U1 + U3 | U1's lines with `auto-hibernate off for the sleep` and `auto-hibernate on again`; possibly `already in Hibern8 (auto-hibernate)` (then no enter; the wake still exits) | as U1 / U3 |
| U5 | the installed seed (`PIANO_INSTALLED_SEED`: `build-ram-images.py` then gives `data-persist=2` by itself) with `ufssleep1`'s arguments | **the owner's Data store**: only after U1-U2 passed | U1's lines plus `NativeRamBlock: power: … power child`, per cycle `NativeRamBlock: suspend N: store synced …; new requests held` before NativeUfs's line and `resume N: requests released` after it; `Data store state 2` at the next boot, the files written before the sleep present | a `store's cache sync FAILED`: the sleep went on with UFS up (the veto); stop, keep `native-ufs-suspend` off |
| U6 | `ram-pm-ufsmeasure` (2400 s; `measure` + it), cable out | low once U2 passed | as `measure` (`../power.md` §6.4): the mean current asleep, A/B with `ram-pm-measure`, and the RPMh line at the wake (cxsd/ddr/aosd unchanged or counting) | — |

### 12.9 Risks and limits

- A wake that cannot bring the link back panics after five attempts (~8 s): the root disk is gone either way, and every write
  acknowledged before the sleep is on the medium (FUA store writes, the sync). A link that comes back but misbehaves later shows as
  the usual command timeout (transport quarantined).
- The undo of a failed Hibern8 enter runs the same exit; if that fails too, the same panic.
- No system-level veto exists (§12.3): an aborted UFS suspend still sleeps, with UFS up.
- The GCC/RPMh/ICC votes stay UEFI's (§12.2): Hibern8 alone will not show in aosd; U6 says what it is worth.
- Auto-hibernate: no error recovery natively (§12.4); opt-in, not daily. 2026-11-29: §12.10 adds detection and recovery (host-tested
  only); still opt-in until its tablet steps pass.
- I/O that arrives in the sleep window waits; a kernel thread the sleep itself depends on that did root-disk I/O in that window
  would deadlock the sleep (none known: user tasks are suspended and the file systems synced before the drivers' off; the panic
  path does not wait).

### 12.10 Run-time auto-hibernate with error detection and link recovery (2026-11-29, `claude/ufs-ahit`)

Status: **host-tested, in a KC; not run on the tablet.** Code: `package/NativeUfs/RootRecover.h` (shared with the host harness), hooks in
`RootCommands.h` (the doorbell gate, the requeue inside `hostAwait`, `hostReissue`), `TransferPoll.h` (two synthetic IS bits),
`RootPower.h` (a suspend during a recovery aborts; a wake whose exits fail gets one host reset before the panic), `CpuQos.h` (the
linger cap), `NativeUfs.cpp` (port, sysctls, boot arguments). Behaviour from UFSHCI and Linux `ufshcd.c` / `ufs-qcom.c` read as the
specification (the auto-hibernate error rule, the UIC error classes, the error handler's order); nothing is taken from their code.

**Live switches** (root; all default off or as before):

| sysctl | Meaning |
|---|---|
| `machdep.native_ufs_ahit` | 0 off (default), else the idle time in ms (1..100000; the boot argument keeps 10..100000). On: the link snapshot for a host reset is taken first (link active, AHIT 0), recovery armed, the idle rule and the linger cap set. Off: the doorbells are held while AHIT goes to 0, and a link the timer hibernated is brought out with DME_HIBERNATE_EXIT before any doorbell (with AHIT 0 it would never leave Hibern8 by itself) |
| `machdep.native_ufs_recover` | 0..3 as `native-ufs-recover` |
| `machdep.native_ufs_recover_test` | write 1: the link tier now; 2: a host reset now. The doorbells are held until nothing is in flight (up to 1 s, else EBUSY); not counted by the stop rule |
| `machdep.native_ufs_ah8_clk` | 1: `UFS_AH8_CFG` (0xfc) bits 2-5 (ufs-qcom's hardware clock control: system, ICE, UniPro and aux clock requests gated in Hibern8); 0: as the boot firmware left it. Kept across a host reset |
| `machdep.native_ufs_ahit_stats` | one line: `ahit_ms ahit ah8_cfg ah8_clk tx` (TX lane 0 FSM read now, 1 = HIBERN8) `h8_enter h8_exit ah8_errors uic_errors uic_broken ah8_count_only recover armed snapshot recoveries healed link_ok reset_ok failed requeued repolled auto_off tests last last_why last_us last_is last_hcs last_db last_tx last_uec cold cold_mean_us cold_max_us warm warm_mean_us` |

**Detection** (at every poll of a command, only while armed): IS.UHES / UHXS (the controller's own Hibern8 enter / exit) are counted
and cleared; with HCS.UPMCRS not PWR_LOCAL they are an auto-hibernate error. IS.UE: the five UIC error code registers are read (read
clears them); a data link PA_INIT error or a network, transport or DME error breaks the link (Linux resets for these), PHY adapter and
other data link errors are counted only. A broken link, a fatal IS bit or a command timeout ends the wait (synthetic IS bit 31 / the
fatal bits / the deadline) and enters the recovery. Not scanned while the gate is closed (a recovery's own UIC commands wait for UHXS).

**Recovery** (one at a time; the other waiters sleep until it ends, then ring their commands again):
1. The doorbell gate closes (no new doorbell; the rings in progress finish: a ring is microseconds, bounded at 100 ms). Evidence: IS,
   HCS, the doorbells, the UIC error codes, TX lane 0's FSM.
2. A *suspect* auto-hibernate event (no timeout, no fatal bit, the link not in HIBERN8) first gets 50 ms for the commands in flight to
   finish by themselves; if they do, nothing is touched (`healed`; the waiter polls its command again). Eight heals in a row mean the
   rule misreads this controller's UPMCRS after its own transitions: from then on such events are counted only (`ah8_count_only=1`);
   timeouts and fatal bits still recover.
3. Otherwise every command in flight loses its doorbell (a new epoch; their waiters see synthetic IS bit 30 and requeue later), the
   interrupt is masked, and:
   - **tier 1, link** (mode >= 1; only when the commands cannot have reached the device: TX lane 0 in HIBERN8, or the exit failed, and
     no fatal bit): AHIT 0, the doorbells cleared (UTRLCLR, write 0 to clear), UHXS/UHES/UE cleared, DME_HIBERNATE_EXIT (three tries,
     0/1/10 ms), TX lane 0 out of HIBERN8, a NOP OUT on the recovery's own slot (the panic slot; with one slot, slot 0 with the waiting
     command saved and restored).
   - **tier 2, host reset** (mode >= 2; twice, 100 ms apart): IE, AHIT, run-stop 0; HCE 0 then 1 (UIC ready); the eight vendor registers
     (0xc0 0xc4 0xd0 0xd8 0xdc 0xe0 0xf8 0xfc) and the five pre-start-up attributes (DME_VS_CORE_CLK_CTRL 0xd002, PA_VS_CORE_CLK_40NS_CYCLES
     0x9007, PA_Local_TX_LCC_Enable 0x155e, DL_VS_CLK_CFG 0xa00b, PA_VS_CLK_CFG_REG 0x9004) from the snapshot; DME_LINKSTARTUP (three
     tries, then HCS.DP); AH8_CFG; PA_TACTIVATE / PA_HIBERN8TIME local and the device's (DME_PEER_SET); the power mode attributes as the
     boot firmware set them (gears, lanes, terminations, series, PA_PWRMODEUSERDATA0-5, DME_Local FC0/TC0/AFC0 timeouts), PA_TXHSADAPTTYPE
     initial (HS-G4+) and PA_PWRMODE (UPMS, PWR_LOCAL; the gears read back); the request list again (`hostStartQueue`); NOP OUT (5 tries);
     SET FLAG fDeviceInit and READ FLAG until clear (1.5 s); bCurrentPowerMode (START STOP UNIT if not active); TEST UNIT READY to every
     logical unit that ever answered (their unit attention); the WriteBooster flags that read 1 after the bring-up.
4. AHIT as it was (unless the stop rule), the interrupt back (a fatal state its handler recorded is forgiven), the transport usable, the
   gate open. Each command in flight is rung again by its waiter (`hostReissue`: the same request list entry, command UPIU and PRDT; only
   the OCS and the response are reset) with a fresh timeout, at most `kUfsRequeueMax` = 3 times; then it fails as before.
5. Unrecovered: the transport is quarantined exactly as before (every step bounded; no hang, no panic).

**Stop rule** (in the driver): 3 recoveries within 10 min with auto-hibernate on turn it off (the disk keeps running; logged; the sysctl
turns it on again).

**Durability.** A requeued write is the same WRITE(10) of the same data to the same blocks (idempotent; nothing that depends on it was
acknowledged). FUA writes (the Data store) are on the medium when acknowledged. A host reset re-initialises the device: a non-FUA write
acknowledged since the last SYNCHRONIZE CACHE could be lost if the device dropped its cache; the recovery line says so when there were
any. Task management (ABORT TASK) is not used: a command the device may hold (a timeout with the link up) never gets the link tier.

**Latency and the CPU latency hold.** A command rung after the link idled past the timer (no command in flight, the last ended at least
the AHIT idle time ago) is *cold*: it pays the controller's Hibern8 exit (UFS 4.0: hundreds of us to ~1-2 ms, *inferred*; measured live
as `cold_mean_us` against `warm_mean_us` for data commands up to 16 KiB). A cold command is not spun for (auto spin gets size 0: it sleeps
on the interrupt at once) and its wait is no service-time sample (the EWMA that sizes auto's spin stays the warm one). The hold
(`native-ufs-cpu-qos`, 10 ms linger) is taken at the cold command's first wait as before; its linger is capped at the AHIT idle time
(with 5 ms the CPUs leave WFI after 5 ms instead of 10: past it the next command pays the exit whatever the CPUs do). Back-to-back
benchmark rows never idle and are unchanged; every burst after a pause pays one exit (with 1000 ms rarely, with 5 ms on most bursts).
Per command while not armed: one atomic increment and decrement (the gate) and three relaxed loads; nothing else changes.

**Boot.** `native-ufs-recover=N` (default 2); with `native-ufs-ahit=MS` the snapshot is taken before the timer is set; mode 3 takes it at
every boot. No boot argument: AHIT 0, not armed, every path as before (host test `defaults`).

**Host tests** (`tests/RootRecover.cpp`, plain and ASan/UBSan, in `run-tests.sh`): the live switch (on, change, off with the link
hibernated, refusals, 5 ms), the controller's transitions counted, UE during the Hibern8 exit (link tier; with the exits failing too,
host reset), a link lost, a timeout with the link up, two commands in flight, a fatal status before a command, one slot, bounded
failures (a device that never answers, no device at the link start-up, a command failing after every recovery, mode 1 with a fatal
status), the stop rule, the heal and its fallback, a suspend during a recovery, a wake whose exits fail, the test entry, AH8_CFG
across a reset, the state line. The model (`tests/UfsModel.h`) gained HCE, the link start-up with its preconditions (vendor registers
and attributes restored, checked), DME SET / PEER GET / PEER SET, the power mode change (every attribute as the boot firmware left it,
checked), UTRLCLR, fDeviceInit and unit attentions (no data command may meet one), and the faults.

**Unknown until the tablet** (*needs-boot*): whether this controller sets UHES/UHXS with UPMCRS = PWR_LOCAL after its own transitions
(if not, the heal fallback switches the rule to counting after 8 events), the Hibern8 exit cost, whether HCE alone (no GCC reset, no
PHY re-init: NativeUfs has no PHY tables) brings the link back (the vendor `REG_UFS_DEBUG_SPARE_CFG` at 0x284c, ufs-qcom's link
start-up mode, is outside the registers restored), and the saving. Plan and stop rules: the maintainer's local notes (not in this repository).

## 13. Read path speed (the boot-time lane, 2026-11-14)

**Why.** bt1 (installed v4 line as a RAM boot, `native-ufs-iolog=120`) read about 2.4 GB from the root windows between launchd's
exec (iolog second 1) and `dyld cache mapped system-wide` (between seconds 39 and 40) at a steady 60-80 MiB/s, about 600 handed-up
pieces of up to 128 KiB a second: about 1.6 ms per 128 KiB, the 40 s stretch I/O-bound. From the code (as of 4b468d6), each window
read runs in the caller's thread (`doAsyncReadWrite` completes before it returns, so read-ahead issued "async" blocks its issuer),
through one of four 128 KiB bounces (`ufsReadWindow` reads at most one bounce per command), one UFS command at a time per caller,
its completion a 2 us `IODelay` spin (section 15: `native-ufs-irq=1` replaces it by a sleep). Per 128 KiB the CPU cleans and invalidates the bounce (2 x 2048 cache
lines by VA), copies it into the client with `IOMemoryDescriptor::writeBytes`, whose `copypv` (flags 0x75, `cppvFsnk`) cleans and
invalidates the sink again (this kernel is not built with coherent I/O). No upper-layer limit is published (`IOMaximum*` absent), so
the layers above may send any size. Which of device time, link gear, cache maintenance or the serial issue dominates is not
readable from the code: `native-ufs-perf=1` measures it.

**Switches** (all off by default: the read path above, byte for byte; writes, the store, the log and the sync never change):

| Argument | Effect |
|---|---|
| `native-ufs-perf=1` | Two lines per iolog second (starts the iolog for 120 s when absent): `perf N s: req …` (window reads: count, KiB, average/max time to completion, read-worker queue wait, copy us/MiB, time-weighted depth and busy share, size histogram <=4K/8K/16K/32K/64K/128K/256K/512K/1M/more, reads not on whole 4 KiB blocks, bounce waits, direct reads) and `perf N s: cmd …` (READ(10)s: zero-copy/slot/direct, average time, device time avg/max, MB/s while the device is busy, clean/invalidate/slot-copy/flush us/MiB, slot wait, depth and busy share). Once after the bring-up: `perf link:` the PA gears, lanes, power mode, HS series and terminations (DME_GET), AHIT, slots, list mode, zero copy, DMA limit. Observation only. |
| `native-ufs-async=N` | N (1-16) read worker threads: a window read is queued (pool of 256; full: served by the caller as before) and served by a worker with the unchanged read code, its completion called from the worker. Each window gets N bounces. |
| `native-ufs-bounce=KiB` | 128-1024: the windows' bounces that big, physically contiguous and DMA-reachable (else 128 KiB from `IOMalloc` as before), so one zero-copy command fills one: up to 1 MiB per READ(10) instead of 128 KiB. |
| `native-ufs-maxio=KiB` | 64-16384: `IOMaximumByteCountRead` and `IOMaximumBlockCountRead` on each window (what IOBlockStorageDriver and the BSD client's `DKIOCGETMAXBYTECOUNTREAD` give the file systems). The write keys stay absent. |
| `native-ufs-nap=US` | 1-1000, with async: a read worker whose command has run longer than `native-ufs-nap-spin=US` (default 30) sleeps US microseconds between doorbell polls (a timed wait without leeway) instead of spinning. Every other caller spins as before. |
| `native-ufs-direct=1` | Reads of whole device blocks into whole, page-aligned, reachable pages are DMA'd straight into the client's pages (`hostPrdsFromSegments`, `hostReadPrd`; one command per MiB, at most 64 entries), the pages cleaned and invalidated by physical address before and after (`dcache_incoherent_io_flush64`, `remaining` 0: never a set/way flush). No bounce, no copy. The whole request is checked before the first command; anything else goes through a bounce. Development (unverified) builds only. |
| `native-ufs-direct-read=1` | Development (unverified) builds only, default 0. Uses the same DMA and cache synchronization as `native-ufs-direct`. Walks the prepared descriptor once per command and takes precedence over the older switch. Mapping or pre-doorbell refusals send the unread suffix through the bounce. A failed issued command reports the completed prefix and its error. If DMA may still be live, the request stays held and its pages stay wired. |
| `native-ufs-fast=1` | async 8, bounce 1024, maxio 1024, nap 25 (explicit arguments win; not direct). |

Host tests: `tests/RootWindowRead.cpp` (bounces of 4 KiB to 1 MiB hand up the same bytes and verified blocks as 128 KiB, one device
read per bounce, partial progress on a failed read), `tests/RootDirect.cpp` (the direct PRDT's rules; the command's descriptor, no
data maintenance in the command path, refusals before the controller, busy retries, quarantine), and `tests/RootDirectRead.cpp`
(one-pass mapping, suffix fallback and DMA ownership). Run `UFS_READ_COPY_BENCH=1 package/NativeUfs/tests/run-tests.sh` for the
modeled 1 GiB client-copy cost. The benchmark times the extra host memcpy and excludes device time and cache maintenance.

**Tablet, 2026-11-14 (RAM boots of the installed line, the private evidence notes).** ufs1 (perf, async 8, bounce 1024,
maxio 1024, nap 25) and ufs2 (the same plus direct) reached SecurityAgent with no NativeUfs error. `perf link: tx gear 5 lanes 2 of
2, rx gear 5 lanes 2 of 2, pwrmode 11, hs series 2`: HS-G5B x2 fast. The device delivers 1.5-1.9 GB/s while busy (1 MiB zero-copy
commands, dev ~550-650 us each), slot waits 0, bounce waits 0; ufs2 served 26,687 reads straight into client pages. But the windows
are busy only 4-6 % of each second of the dyld stretch (`qd 0.1`) and 5-30 % after launchd: the stretch is the requester's
(`../boot-time.md` §9, the native 4K code-signing pre-hash of the compressed shared cache). Gain over bt1: ~3 s (dyld mapped at
iolog 36 instead of 39, `Early boot complete` T 38.7 instead of 41.8 s), nothing after launchd. Also from the code: with
`cpu_idle_latency` 0 (`osfmk/arm64/cpu.c:853`) `ml_delay_should_spin` is always false (`osfmk/arm64/machine_routines.c:3561`), so
every `IODelay(2)` of the old completion poll is a timed sleep (`osfmk/kern/clock.c:1593-1610`): the 2026-11-12 profile counted
211,821 such waits from launchd's reads in 30 s.

**Review fixes, 2026-11-14 (`native-ufs-direct`, `review-ufs-xhci` N1-N3).** N1: a direct read whose piece fails now ends with that
error and the bytes of the pieces before it (`ufsReadWindow`'s shape); before, a quarantine by another command could end it with
`kIOReturnSuccess` and a short count. N2: when the piece's own command quarantined the transport (it failed and the host was not
quarantined before it: a timeout or a fatal status, the controller may still write the pages), the buffer stays prepared, an extra
retain keeps the descriptor, and the request is never completed (`direct read ... held`), so the client cannot recycle those pages
under the DMA; the bounce path never had this (its targets are the driver's). N3: `readDirect` checks the window geometry and the
request's bounds as `ufsReadWindow` does before anything else (a refusal goes to the bounce path, which answers
`kIOReturnBadArgument`). Informational, unchanged: N4 with `native-ufs-async` the completion runs on a `NativeUfs.read` worker thread,
not the caller's (as a controller's interrupt path would; a client that touched its work-loop state unlocked in the completion
would race). N5 `hostFlushPhys` relies on `dcache_incoherent_io_flush64` cleaning and invalidating by physical address (read from
its disassembly: physical aperture or a CPU window per page, `FlushPoC_DcacheRegion`; `remaining` 0 never takes the set/way path).
N6 perf accounting: a second's `max` depth starts from the depth in flight at the drain; direct reads count one iolog "read" per
1 MiB piece, the bounce path one per copy.

## 14. Device state and WriteBooster (`native-ufs-wb=1`, 2026-11-25)

Every boot now logs, once after the bring-up and before any window is published (single-threaded, query requests on slot 0
as the power-mode query of the bring-up; `RootDevice.h`):

```
NativeUfs: ufs-state: power 11 icc <bActiveICCLevel> wb <fWriteBoosterEn> wb-flush <0x0F> wb-flush-h8 <0x10> wb-avail <0x1D> wb-size <0x1F> wb-life <0x1E> wb-flush-status <0x1C> bkops <0x05> (ffffffff: not read; failed reads <mask>); native-ufs-wb absent: WriteBooster flags left as the boot firmware set them
NativeUfs: ufs-clocks: axi cmd .. cfg .. (~N MHz) ice ... unipro ...     (GCC CMD/CFG_RCGR, read only; Linux's OPPs are 100 and 403 MHz)
NativeUfs: perf link: tx gear 5 lanes 2 of 2, rx gear 5 lanes 2 of 2, pwrmode 11 ...                    (before: native-ufs-perf=1 only)
```

| Argument | Default | Meaning |
|---|---|---|
| `native-ufs-wb=1` | absent | SET FLAG fWriteBoosterEn (0x0E), fWBBufferFlushDuringHibernate (0x10), fWriteBoosterBufferFlushEn (0x0F), index 0 (shared buffer), each only when it reads 0, then read back; the line ends `native-ufs-wb=1: wb 0->1 wb-flush-h8 0->1 wb-flush 0->1, 3 sets, 0 failed` |

Reference (behaviour): Linux `ufshcd_configure_wb()` from `ufshcd_probe_hba()` on every probe and reset (ufs-qcom sets
`UFSHCD_CAP_WB_EN`), same order. Android on this unit runs with all three flags on and a 100 % buffer
(the private evidence notes root capture). A refused query (nonzero response code) is recorded and the boot goes
on; a malformed answer quarantines the transport as any command does, after which nothing more is asked. Host tests:
`package/NativeUfs/tests/RootDevice.cpp`. Analysis and measurement plan: the private evidence notes.
`machdep.piano_data_io` also reports the Data store's device commands since boot: `store_rd=OPS/USus store_wr=... store_sync=...
store_max=USus` (NativeUfs's per-call time, without NativeRamBlock's gate and stage wait above it).

## 15. Completion by interrupt (`native-ufs-irq=1`, 2026-11-29)

Built, host-tested, linked into the KC; **not run on the tablet**. Default on since 2026-12-01 (k11-ufs-irq, args governance):
absent `native-ufs-irq` is the installed 1 (completion by interrupt); an explicit `native-ufs-irq=0` is the one-argument A/B
fallback that keeps the 2 us poll of section 13, as does every fallback below.

| Fact | State |
|---|---|
| The host's one wired line is GIC SPI 265, level high (DT `ufs@1d84000`); asserted while `IS & IE` is not zero | DT |
| The kernel's ArmCpu exports `armcpu_spi_attach` (no mask, no detach; `../power-irq.md` section 2.1); `NATIVE_UFS_POLL_ONLY` was a stale build flag and is gone | verified (kernel symbols; the KC links) |
| MCQ's per-queue interrupts are MSIs through the GIC ITS, which ArmCpu does not drive; MCQ also needs a controller re-initialisation the takeover does not do. Not used | analysis |
| Delivery of SPI 265 to XNU under Gunyah | needs-boot (the start's proof says) |

`native-ufs-irq=1` (or the argument absent): when the LUN answers, NativeUfs attaches INTID 297 (`package/common/PianoIrq.h` `SpiLine`), sets IE to UTRCS | UCCS
and the fatal status bits, and proves the line with one TEST UNIT READY whose completion the handler must acknowledge within
20 ms. Refused or unproven: IE 0 again, the line disabled at the distributor, completion polled as without the switch.
From then on every request list entry carries the I bit. The handler (`CompletionIrq.h`, primary interrupt context) clears UTRCS
and wakes the waiters of the commands that are outstanding with their doorbell bit clear; a fatal status masks the source and
wakes everybody. The same line carries the UIC commands (k11-ufs-irq): the handler acknowledges IS.UCCS and announces the
command — DME_GET and the link commands, one at a time under the host lock — and their waiter sleeps on that announce to the
same bounded deadline (100 ms, 500 ms for a link transition's own bit) instead of the yield-spin that burned a core.
A waiter polls for its spin budget (`native-ufs-irq-spin=US`, default 0 since section 16, `auto` adaptive) and then sleeps until its entry is
announced or a timeout (half the time already waited, 1 to 8 ms); it always rechecks its own doorbell bit, status and deadline,
so a lost interrupt costs time and never a command. Eight lost interrupts in a row, a storm (2000 entries with nothing to
deassert in 100 ms) or a fatal status switch back to polling. A system sleep masks the source before the Hibern8 enter and
unmasks it when the queue is released. The bring-up before the proof, the panic path and a caller that cannot block poll.

Live (root): `sysctl machdep.native_ufs_irq=0|1`, `machdep.native_ufs_irq_spin=US`, and `machdep.native_ufs_irq_stats`:
`state on spin_us entries acks strays fatal completions per_irq_x1000 hist0 hist1 hist2 hist3_4 hist5_8 hist9 polls sleeps
slept_us woke_irq woke_timeout misses fallbacks wake_us wake_mean_us wake_max_us line_count line_strays ... uic` (`slept_us`: the time
waiters slept, which the polling path spends spinning a core; `wake_*`: from the handler's announce to the waiter running; `uic`:
handler entries that acknowledged a UIC command's completion).

Console lines: `NativeUfs: irq: native-ufs-irq=1: completion by interrupt: SPI 265 (INTID 297, level) attached (...), IE 00071c81,
proven by a TEST UNIT READY ...`; or `... attach refused ...` / `... attached ... but NOT delivered ...: line disabled, completion
stays polled`; later, at most once per cause, `NativeUfs: irq: completion interrupt OFF (lost|storm|fatal) ...`.

The Data store is unchanged: a request served in its caller's thread sleeps there instead of spinning; with `data-store-queue=1`
(`../data-store.md`) the store's workers sleep and its completion worker calls the IOStorage completion.

Host tests (`package/NativeUfs/tests/run-tests.sh`): `CompletionIrq.cpp` runs the production command and power code against the
model with deferred completions (ordering, duplicate and spurious interrupts, a storm, lost and late interrupts, the timeout
fallback, a command that never completes, a fatal status, the proof, the UIC command on the same line — a UTP command 2 ms
late and a UIC command 5 ms late woken by their announce with zero poll reads, `=0` polled fallback, the UIC deadline — a
system sleep); `CompletionIrqRace.cpp` runs the handler
and the wait policy with threads (plain, ASan/UBSan, TSan) and a negative control.

## 16. Thirty-one data slots without spinning (`claude/ufs-slots`, 2026-11-29)

Built, host-tested, linked into the KC; **not run on the tablet**. Analysis: the maintainer's notes for the ufs-slots change (not in this repository).
Every switch is off or at today's value by default except the interrupt's spin budget, which only exists with `native-ufs-irq=1`.

The pool already had 31 data slots (32 with the request list on its own page, the last kept for the panic path); what held the
commands in flight to 15 was the Data store above (8 stages plus 7 split lanes) and its synchronous completion. NativeUfs adds:

| Switch | Default | What |
|---|---|---|
| `native-ufs-qd=1` | absent: no read | READ DESCRIPTOR of the device descriptor (`bQueueDepth`, offset 0x21) and LUN 0's unit descriptor (`bLUQueueDepth`, 0x06) at the bring-up; the data slots are capped at that depth less one when smaller than the pool. Line: `NativeUfs: queue: CAP.NUTRS 32, device bQueueDepth 64 (shared), ...; pool 31 -> data slots 31`. A refused or wrong answer leaves the pool as it is; a malformed frame quarantines as every query does |
| `native-ufs-slots=N`, live `machdep.native_ufs_slots_limit` | the pool (31) | at most N data slots held at once; lowering retires the held slots above N when they come back, raising hands the slots let in to the oldest waiters. A write also restarts the peak |
| `native-ufs-slot-reserve=N`, live `machdep.native_ufs_slot_reserve` | 4 | an extra command of a request that already has one in flight (a split lane) starts only while more than N slots are free; ordinary takes ignore it |
| `native-ufs-irq-spin=US` / `auto`, live `machdep.native_ufs_irq_spin` (-1 = auto) | 0 (was 200) | the spin budget once the interrupt is proven. `auto`: only commands of at most 16 KiB, only while the measured hand-off (announce to the waiter running) is longer than their measured device time, for up to twice that time and 100 us, at most 2 spinners at once, one small wait in 16 sleeps anyway to keep measuring |
| `native-ufs-async=N` | 0 | read workers of the root windows, now up to 31 (was 16) |

No taker spins: a taker without a free slot sleeps on the pool lock until a giver hands it one, in arrival order. The busy
retries (BUSY, TASK SET FULL) pause with `IODelay`, which XNU turns into a timed block in a thread: `ml_delay_should_spin` is false
for every interval when the CPU registered no idle latency, and ArmCpu registers none. The same holds for the polled completion's
2 us `IODelay`: it is a 2 us timed block per poll, a core's worth of scheduler round trips rather than a pure spin.

`machdep.native_ufs_slots_stats`: `slots pool limit reserve nutrs dev_qd lu_qd busy held peak takes waits wait_us spare_refused
inflight=1/2/3-4/5-8/9-12/13-16/17-20/21-24/25-28/29-31 cmd_waits spin_us sleep_us retries retry_us irq t_us` (the slots held after
each take; the completion waits' polled and slept time; `t_us` for per-second rates). `machdep.native_ufs_irq_stats` adds `auto
spun_us wake_ewma_us small_ewma_us auto_spin_polls auto_sleeps auto_capped`. NativeRamBlock reads `native_ufs_irq_active()` to open
its deeper store depth only while completions sleep (`../data-store.md`).

Host tests: `tests/SlotPool.cpp` (threads, plain/ASan/TSan: every data slot in use, sleeping takers, arrival order, the live limit,
the reserve and its negative control, no starvation), `RootDevice.cpp` (the descriptors), `CompletionIrq.cpp` (wait accounting,
`auto`, polling with the mode off).

## 17. The CPU latency hold, auto spin by service time, zero-copy store commands (`claude/ufs-qos`, 2026-11-29)

Built, host-tested, linked into the KC; **not run on the tablet**. From the tablet's 11-29 bench (spin 0 at depth 31): most of a
sleeping wait's cost was the CPU idle exit (`piano-cpuidle=1`'s `ret` exits in 129 us); `machdep.piano_cpuidle_level` 1 -> 0 took 4 KiB
QD1 reads from 7765 to 11644 IOPS.

| Switch | Default | What |
|---|---|---|
| `native-ufs-cpu-qos=US`, live `machdep.native_ufs_cpu_qos` | 44 | from the first wait until `native-ufs-cpu-qos-linger=MS` (10, live `_linger`) after the last, no CPU idle state slower than US to leave (`piano_cpuidle_latency_hold`, k27 0061; any value below 129 leaves WFI only). Only while the completion waits can sleep (the interrupt on); released at a system sleep and by 0. Compiled in when the kernel the KC links exports the hold (`tooling/k27/build-native-ufs.sh`) |
| `native-ufs-irq-spin=auto` | the default with `native-ufs-irq=1` (ufs-defaults) | now: a command of at most `native-ufs-irq-auto-bytes` (16384) spins up to 3/2 of its measured service time plus 16 us (5/4 + 8 before ufs-defaults); one of at most `native-ufs-irq-auto-alone` (131072, live `machdep.native_ufs_irq_auto_alone`, 0 off) that is the only command waited for (a page-in) spins to 3/2 of its own service time + 16 us, cap 300 us; pipelined commands are not counted as waited for (cap 150 us, 80 before the first sample), only while at most `native-ufs-irq-auto-inflight` (2) commands are in flight and fewer than 2 waits spin; everything else sleeps. `native-ufs-irq-auto-lead=US` (0): nap on a precise timer until US before the expected completion, then spin. Live: `machdep.native_ufs_irq_auto_bytes`, `_auto_inflight`, `_auto_lead` |
| `native_ufs_store_begin_pages` | - | a store command straight in or out of a client's pages (NativeRamBlock's `data-store-zero-copy`): PRDT from the descriptor's physical segments, cleaned and invalidated by physical address before (and after a read), the descriptor prepared and retained until the end, and for good when the command may still own the pages |

Counters: `machdep.native_ufs_slots_stats` adds `qos qos_us qos_linger_ms qos_held qos_holds qos_releases qos_held_ms`;
`machdep.native_ufs_irq_stats` adds `auto_bytes auto_inflight auto_lead_us auto_naps auto_deep`. Host tests: `CompletionIrq.cpp`
(auto, the CPU hold), `LargeStore.cpp` (the zero-copy command halves).

## 18. Interrupt aggregation on the legacy doorbell (`native-ufs-iacr=1`, 2026-12-02)

Built, host-tested, linked into the KC; **not run on the tablet** (a perf audit's Quick Win Q4: the completion interrupt
costs a 2-5 us handler entry per command, about 50k entries a second at idle, and Linux coalesces exactly that with
UTRIACR's counter and timer). Strictly opt-in: absent `native-ufs-iacr`
(or `=0`) the takeover keeps disabling UTRIACR, byte-identical to section 15's qualified behaviour; `=1` arms it with Linux
ufshcd's SDB defaults (`ufshcd.c:91-92` `INT_AGGR_DEF_TO 0x02`, "unit: 40us"; `ufshcd_make_hba_operational`
`ufshcd_config_intr_aggr(hba, hba->nutrs - 1, INT_AGGR_DEF_TO)`).

| Fact | State |
|---|---|
| UTRIACR 0x4c: IAEN bit 31, IAPWEN bit 24 (WRITE-ONLY: the parameters take on this write, the bit itself never reads back — real silicon reads 0), CTRST bit 16 (counter and timer reset), IACTH bits 12:8, IATOVAL bits 7:0 | Linux ufshci.h (`INT_AGGR_ENABLE 0x80000000`, `INT_AGGR_PARAM_WRITE 0x1000000`, `INT_AGGR_COUNTER_AND_TIMER_RESET 0x10000`, `INT_AGGR_COUNTER_THLD_VAL (c) << 8`, `INT_AGGR_TIMEOUT_VAL (t)`); `kUfsIacrWord = 0x81001f02` and the read-back `kUfsIacrReadback = 0x80001f02` static-asserted |
| The word the takeover writes: IAEN + IAPWEN + IACTH 31 (of CAP.NUTRS's 32 entries) + IATOVAL 2 = 80 us; the read-back verifies IAEN, IACTH and IATOVAL only (never IAPWEN; `PATH ... iacr=%x->%x` diagnostic shows before/after). A genuine mismatch is not a fault: aggregation is disabled again (IAEN 0 verified) and the boot continues in the normal unaggregated IRQ mode — a boot-log notice, never a refused takeover, never a quarantine; while the parameters are verified (`gUfsIacrActive`) and only then, a SCSI entry carries no I bit (an I bit would fire UTRCS at once and bypass the coalescing — Linux marks only the dev commands as interrupt commands) and the handler's per-batch reset is written | ours |
| The handler resets the counter and timer before reading the doorbell, once per handled UTRCS batch: Linux's word `IAEN + CTRST` (0x80010000, parameters untouched — IAPWEN clear), placed before the doorbell read as `ufshcd_transfer_req_compl`'s comment prescribes; written only while the aggregation is active (after a fallback it would re-enable IAEN) | ours |
| Re-armed after a host reset (a tier-2 recovery goes through `hostStartQueue`) and on the wake (`RootPower.h`, a host reset on that path clears the register; Hibern8 leaves it alone), each re-arm verified the same way, a word that no longer sticks falling back for good; polling (`native-ufs-irq=0`) is unaffected (nothing raises UTRCS, the flags sit unused) | ours |
| Effect: at QD32 the controller raises one UTRCS for up to 31 completions or after 80 us, whichever first — the 2-5 us handler entries at ~50k/s drop toward ~1.6k/s (Linux `ufshcd.c:91`'s default); a single command stays bounded by the 80 us timer | analysis, needs-boot A/B (`per_irq_x1000` and the hist* columns of `machdep.native_ufs_irq_stats` decide) |

Host tests (`tests/run-tests.sh`): `RootCommands.cpp` (the exact words 0x81001f02 / 0x80010000 / 0x80001f02, the enable
with IAPWEN reading back 0, the mismatch's clean disable and fallback, the stubborn register that leaves IAEN set, the
default's disable unchanged), `CompletionIrq.cpp` (one reset per handled UTRCS batch, none for a stray or a UCCS-only
entry, nothing written at the default or after a fallback; SCSI entries without the I bit while active, admin commands
and a fallback keeping it, completion bookkeeping intact), `RootPower.cpp` (the wake re-arms the word while active, the
fallback wakes silently, a re-arm that no longer sticks falls back logged).


## 19. Restart and power-off

All writable windows use LU 0. Its SYNCHRONIZE CACHE(10) has IMMED clear, zero LBA and zero transfer length. Device-wide power control uses a separate command on the device well-known LU. The driver permits no new block I/O after admission closes. It lets an already admitted write finish before the flush. A failed drain or flush ends the sequence. An unanswered command retains its DMA slot until reset.

| Step | Specification or reference implementation | NativeUfs comparison |
| --- | --- | --- |
| Enter after orderly unmount | Pad2 XNU 0095, `bsd/kern/kern_shutdown.c:276,296,311,365` and `iokit/Kernel/IOPMrootDomain.cpp:6239,11001`. The shutdown workers visit power-plane children first. | **Same.** `NativeUfs.cpp:4190,4238,4266` joins the PM tree on both suspend configurations. The write-back store precedes the transport. The reversible sleep hold remains conditional on the suspend setting. |
| Close admission and drain | Linux SM8750 `51d28211803b`, `drivers/ufs/core/ufshcd.c:10953–10974` quiesces the W-LU and offlines data LUs. | **Same ordering, different deadline.** `RootShutdown.h:6` allows 750 ms for outstanding slots and recovery. New requests receive refusal, including opportunistic takes. The shutdown fence stays closed on every exit. |
| Synchronize the recording LU | UFS command set, SYNCHRONIZE CACHE(10), opcode 35h. Linux `drivers/scsi/sd.c:1882,1903,4239` flushes the SCSI disk. Apple IOStorageFamily `a4f5240a`, `IOBlockStorageDriver.cpp:250–258`, calls the writable provider's synchronize method for restart and power-off. | **Same.** `RootCommands.h:1216` and `RootShutdown.h:45` send the suspend path's whole-LU command to LU 0 once. Shutdown allows 1 s, checks UPIU status and OCS, and suppresses retries and recovery. |
| Power down the device | UFS power conditions, device W-LU and SSU, JEDEC JESD220 and the device specification §3.5.7–3.5.10. Linux `include/ufs/ufs.h:69,566`, `ufshcd.c:10134,10174,10197,10393`. | **Same.** `RootShutdown.h:52–58` sends SSU(6), PC=3, IMMED=0, to W-LU 0xD0 only after a successful sync. Completion budget 500 ms. [Device command and power-mode tables](https://mm.digikey.com/Volume0/opasdata/d220001/medias/docus/7049/UFSnnn-CY14-02N01%20-%20v1.0.pdf#page=18) |
| Set the link state | Linux `ufshcd.c:10238–10257,10476,10496` enters Hibern8 before stopping the HBA on the link-off path. Qualcomm `drivers/ufs/host/ufs-qcom.c:802–831,1503` also handles reset, ICE and PHY resources. | **Different.** `RootShutdown.h:60–74` disables an active AHIT, checks for an already hibernated link in that case, and otherwise requests Hibern8. PSCI and firmware own the final hardware transition. No HCE reset, rail or clock programming. |
| Acknowledge success or failure | Apple `IOBlockStorageDriver.cpp:279–308` bounds its wait and calls its superclass. XNU `IOServicePM.cpp:7879–7884` acknowledges the service to the root domain. | **Same.** `NativeUfs.cpp:4266–4272` always calls the superclass. Per-stage budgets total about 3.2 s in the worst case. One failure line identifies the stage. |
| Deliberate hard resets | `PianoDwc3.cpp:974` calls PEHaltRestart. The 0095 kernel's `osfmk/arm64/machine_routines.c:1073–1081` goes directly from the timer to PSCI. | **Same PM fence** on USB console reset. **Missing in 0095** for the raw timer. Companion patch 0096 calls the published NativeUfs platform function from a sleepable timer tick before PSCI. The synchronous early-boot tick, panic and interrupt contexts skip it. |

The Pad2 A/B ESP preserves the 0095 kernel. Its device acceptance criterion is a completed flush and power-down after the last orderly unmount, followed by a boot with no APFS unclean-unmount replay for the Data container. Spotlight's boot-time dirty processing is a separate observation because its own service can exit with a dirty store.
