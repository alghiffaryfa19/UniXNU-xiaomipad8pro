[简体中文](INSTALL.md) | English

# Install, upgrade and recover (v0.2.0-dp2 developer preview)

What to do after you get this project, start to finish: what to prepare, how to build, how to try it safely, how to get
back to Android. Every step points at the script or document that does it. Where a step is not possible yet for people
outside the project, this page says **not available yet** instead of guessing.

> [!CAUTION]
> **This is an experimental developer preview, not a product.** The drivers are written from scratch; expect bugs, missing
> features and possible data loss on the tablet.
> - You need an **unlocked bootloader**, which wipes the tablet and may affect warranty.
> - **The escape hatch that always works:** hold **power + volume-down for 15-20 s** to reach ABL fastboot (ABL is never written).
> - **Never copy another unit's files** (kernel collection, ADT, GPT pins, Data seed, ESP, Android boot set) onto yours (the
>   never-copy table in [quick-start.md](quick-start.md)).

**In one sentence:** this release is source only. From the public repository alone you can read and test the code, fetch and
verify Apple's inputs and check your unit's partition layout; a complete image build still needs four inputs that are not
public yet, so the zero-write RAM boot waits for those, and a disk install is supported only on the developers' two
reference units.

## Prepare

### The tablet

| Item | Requirement | Source |
|---|---|---|
| Model | Xiaomi Pad 8 Pro, 25091RP04C, Snapdragon 8 Elite (SM8750); not the SM8950 model | [SKILL §1.3](../skills/install-piano-macos/SKILL.md) |
| Storage | 512 GB (the tooling's default layout); a 1 TB layout exists in the tooling; 256 GB is not covered | SKILL "Known gaps" G10 |
| System | stock HyperOS **OS3.0.303.0** on **slot A**; newer builds must be downgraded first | [quick-start.md](quick-start.md) §0 |
| RAM | 16 GB: verified on both reference units. 8 GB / 12 GB: defined in the RAM profile table, **not verified on a real unit**; any other size is refused by the tooling | "RAM SKUs (8 GB / 12 GB / 16 GB)" below |
| Bootloader | unlocked through Xiaomi's official process (Xiaomi account and waiting period); `fastboot getvar unlocked` says `yes` | SKILL §1.3 |
| Battery and cable | above 50 %; a USB-C data cable straight to the computer, no hub | SKILL §1.3 |

### RAM SKUs (8 GB / 12 GB / 16 GB)

XNU manages one contiguous DRAM range: on every unit the hole-free run starts at `0x8c0000000` and ends at the SKU's DDR top. The
table below is the three SKUs; every number comes from `tooling/adt/ram_profiles.py` (the design of the 2026-12-07 RAM
profile analysis, extended to 8 GB by the same rules):

| SKU | DDR top | DRAM run | XNU window | `/pram` (panic log region) | GPU memory cap | Status |
|---|---|---|---|---|---|---|
| 16g | `0xc00000000` | 13 GiB | 13308 MiB | `0xbffe00000` | 10240 MiB | measured on the reference unit's running device tree; both reference units run it |
| 12g | `0xb00000000` | 9 GiB | 9212 MiB | `0xaffe00000` | 6144 MiB | **not verified on a real unit**: inferred from the SM8750 12 GB memory maps on disk (2+4+6 GiB) |
| 8g | `0xa00000000` | 5 GiB | 5116 MiB | `0x9ffe00000` | 2048 MiB | **not verified on a real unit**: inferred by address arithmetic only (DDR top = `0x800000000` + the nominal size); no 8 GB map was ever read |

- **Window** = run less 4 MiB (`/pram`'s 1 MiB and the kernel collection's offset in its 2 MiB block); **GPU memory cap** = window less
  3068 MiB (the margin the 16 GB release kept outside the cap), rounded to the GiB. The 8 GB row's other kernel budgets need no
  value of their own; the reason per item is in the header of `ram_profiles.py`.
- **The SKU is decided by the tablet's own device tree** (XBL trains the DDR, ABL writes `/memory` from it), never by `hw.memsize`
  (that is our own window) and never by a guess. On Android, no root needed:

  ```sh
  adb shell cat /sys/firmware/devicetree/base/memory/reg > memory-reg.bin
  python3 tooling/adt/ram_profiles.py --dt-reg memory-reg.bin
  ```

  It prints the SKU; a size no row describes is refused (exit 2) with the measured top.
- **Build:** `PIANO_RAM_PROFILE=12g` (or `8g`) with `tooling/k27/build-native-image.sh` makes `out/adt/piano-k27-12g.adt`; then
  `tooling/persist/build-esp.py --profile daily --ram 12g`. An explicit `--ram 8g|12g|16g` is the override: the ADT given must be
  that SKU's, and the entries get the SKU's `piano-gpu-mem-cap-mib`. `check-ram-window.py --unit-run-top` checks an ADT against a
  measured top.
- **Everything built for a 16 GB unit is byte for byte what it was** (the default and the `--ram 16g` ADT are the same bytes; the
  16 GB ESP record gains no field).
- **The installer** writes an ESP only when its SKU fits the unit's DDR run (both tops are printed when it does not); the 8 GB and
  12 GB ESPs were never verified on a real unit, so they also need an explicit `--unverified-ram`.

### Computers and inputs

| Role | Requirement | State |
|---|---|---|
| **Build host** | Apple-silicon Mac (M1 or later), macOS 27.2.1 + **full Xcode 27.2**, Homebrew at `/opt/homebrew`, Python 3.11+, ~90 GiB free; `bash tooling/repro/check-host.sh` must say `0 FAIL` | ready ([SKILL §1.1-1.2](../skills/install-piano-macos/SKILL.md)) |
| Intel Mac / Linux build host | — | **Not available yet.** The Linux pipeline in `tooling/linux-build/` has host unit tests only and no end-to-end run; its kernel and kext stages still call Xcode tools (`tooling/kernel/build-kernel.py` lines 75-84) and it has no firmware, GPU bundle, userland or RAM-image stages |
| **Apple's files** (you download them; this project never distributes them) | the macOS 27.3 (26C5035r) IPSW members and AEA keys: `tooling/repro/fetch-ipsw.py`; the Kernel Debug Kit headers and `ld-classic` (the KDK needs an Apple Developer account) | IPSW ready; the KDK item is under "Not yet in place" |
| **The Ubuntu port's release** (external) | [xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline) v1.1.0: the maintenance RAM image and boot DTB (`tooling/repro/boot-dtb.py`), and `piano-switch.py` for going back to Android | ready (external project) |
| **Install host** (talks to the tablet) | the same Mac: `fastboot`, an attached Terminal session (a background process loses the USB network to Local Network privacy), the settings file `~/.config/piano/env` ([SKILL §1.4](../skills/install-piano-macos/SKILL.md)) | ready; on Linux only `fastboot boot`, `ssh` and a serial terminal work — the bundled console helpers are written for macOS |

### What gets written, what is never written

| Partition / region | Written by | Note |
|---|---|---|
| partition layout, `linux_rootfs`, `linux_data` | the Ubuntu port's installer, first | it backs up every partition and GPT first; Android's `userdata` shrinks and Android reformats it at its next boot (by design) |
| LUN 0 GPT (one new ESP partition cut from the end of `linux_rootfs`), the ESP, `boot_a`, the root image region, the Data store region | this project's `tooling/persist/maint-session.py`, only with `dd` from the maintenance RAM image, backed up before and read back in full after | reference units only — "Install" step 5 |
| `xbl`, `abl`, `tz`, `hyp`, `vbmeta`, `dtbo`, `persist`, modem/EFS/calibration, **any `_b` partition**, `userdata`, `super`, `metadata`, `vendor_boot_a`, `init_boot_a` | **never written** | no `fastboot flash`/`erase`/`set_active`/`oem`, no `flash_all_lock` ([SKILL §5.1](../skills/install-piano-macos/SKILL.md)) |

### The Ubuntu port first

The unlock, the full backup, the partition layout and your unit's own files come from the companion Ubuntu port
[xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline), `docs/INSTALL.en.md`. Complete it first. Keep
forever, off the tablet: the full partition + GPT backup of every LUN; your unit's own AVB key `boot-signing.pem` and
`boot-profile.json`; the slot-A Android boot set (`boot`, `init_boot`, `vendor_boot`).

Then check your layout read-only: `python3 -I tooling/repro/unit-profile.py --lun0 "$LUN0_GPT" --lun4 "$LUN4_GPT"` (SKILL §2.5).

### Your unit's data (only from your own unit)

Touch calibration, sensor pack, speaker-protection values, Bluetooth/Wi-Fi addresses and the stock firmware come from
**your** unit (the Ubuntu port's tools), SKILL §2.4. Keep them in `private/` (ignored by git); never post them. The GPU,
keyboard and touch kext builds read the stock firmware from `PIANO_GPU_FW`, `PIANO_KEYBOARD_FW` and `PIANO_TOUCH_FW_DIR`; point
them at your own copies. **This project ships no vendor firmware in the repository.**

### Not yet in place (for new users)

- **Four build inputs are not public** (SKILL "Known gaps" G1-G4): the KDK headers and `ld-classic`, plus four native
  kext-header sets with no public download or generator yet; the base trust bundle (`K273_BASE_TRUST`); a clean Data seed
  (`K273_SEED`; the developers' seeds hold account data and are never shipped); the GPU driver inputs (Mesa/Turnip, the Metal
  translation layer, the bind helper, the arm64e bridge, [tooling/metal/UPSTREAM](../tooling/metal/UPSTREAM)).
- **Disk install: verified on the two reference units only; four storage classes computed** (G6-G8). The layout tooling no longer pins a
  disk size or one unit's stock GPT: a capacity class is a band over the unit's own LUN 0 block count, and the default table (the bootable
  triple-OS layout) is sized per class from that number alone. The write tools still **refuse** on purpose any tablet whose unit profile is
  missing, whose stock GPT does not hash to its own recorded pins, or whose Android prefix is not the stock one; the daily updater stays
  bound to the reference units' AVB public key and install records.

  | Storage class | Android `userdata` | ESP | macOS pool | Linux | `shared_data` | Reserved tail | Layout |
  |---|---|---|---|---|---|---|---|
  | 128 GB (about 122 GiB) | 16 GiB | 2 GiB | the rest, about 88 GiB (an 80 GiB Data seed) | — | — | 2 GiB | Android + macOS only |
  | 256 GB (about 245 GiB) | 32 GiB | 2 GiB | 128 GiB | 32 GiB | about 34 GiB | 2 GiB | triple-OS |
  | 512 GB (about 475 GiB) | 64 GiB | 2 GiB | 128 GiB | 128 GiB | about 136 GiB | 2 GiB | triple-OS |
  | 1 TB (about 984 GiB) | 128 GiB | 2 GiB | 512 GiB | 128 GiB | about 197 GiB | 2 GiB | triple-OS |

  **Not verified on real 128 / 256 / 512 GB units.** The 512 GB and 1 TB rows are what the rule gives for the block counts the two reference
  units report; no 128 GB or 256 GB unit was ever read, and another UFS part of the same nominal capacity may report another block count (the
  band absorbs that and the sizes shift by the same rule). The installed units keep their own tables: the 1 TB reference unit reserves 199 GiB
  for Windows in its profile, and the 512 GB unit runs its original layout and is not re-tabled. **The 128 GB class gets Android + macOS
  only** (no Linux, no shared volume): macOS needs a Data pool of at least 16 GiB, and a unit that cannot hold Android's 16 GiB `userdata`,
  a 2 GiB ESP, such a pool and the 2 GiB tail is refused by name.
- **No Linux build host** (table above).
- **No public "stock Android → installed" path.** The triple-OS installer in the tooling (`tooling/persist/install-pad2.sh`) runs only
  from a unit profile carrying that unit's own stock-GPT pins and has no user documentation; do not run it.

## Install

### 1. The source and its pinned dependencies

```sh
git clone https://github.com/lenzhang/UniXNU-xiaomipad8pro.git UniXNU-piano && cd UniXNU-piano
git checkout v0.2.0-dp2
export UNIXNU_RESEARCH="$PWD/out/unixnu-research"   # keep it exported in every shell you build from
python3 scripts/fetch-pins.py --dry-run && python3 scripts/fetch-pins.py
bash tooling/repro/check-host.sh                     # continue only with 0 FAIL
```

Some scripts fall back to another default directory when `UNIXNU_RESEARCH` is unset (e.g. `tooling/firmware/build-fd.sh`
line 17), so keep it exported.

### 2. Apple's files

```sh
python3 -I tooling/repro/fetch-ipsw.py --dry-run
python3 -I tooling/repro/fetch-ipsw.py --remove-aea      # only the needed members, each checked against tooling/repro/pins.json
python3 -I tooling/repro/boot-dtb.py "$PIANO_V110/release/boot/boot-ram-maintenance.img"
```

(SKILL §2.2-2.3. KDK headers and `ld-classic`: [ci.md](ci.md) "Phase 3 standalone kernel build".)

### 3. Build (Mac only; nothing touches the tablet)

```sh
bash tooling/repro/fetch-and-build.sh --dry-run                  # every command; nothing fetched, built or written
bash tooling/repro/fetch-and-build.sh host inputs systemos root  # the root image, rebuilt locally from your IPSW
K273_ROOT_PART=linux_data PIANO_GPU=2 PIANO_RESET_AFTER=900 bash tooling/repro/fetch-and-build.sh kernel fd image
```

Then the three image checks (`check-piano-bootargs-kc.py`, `check-ram-window.py`, `verify-ram-images.py`) must exit 0 (SKILL §3,
[building.md](building.md)). Without the four inputs of "Not yet in place" the script refuses at the step that needs them.

### 4. RAM boot: a read-only preview, nothing written

`fastboot boot` loads the image into memory and writes **no partition** (SKILL §4):

1. `python3 tooling/persist/maint-session.py --serial SERIAL abl-check` (read only; SERIAL is what `fastboot devices` lists, or
   `PIANO_SERIAL` in `~/.config/piano/env`; without a serial a real run stops at once);
2. `python3 tooling/native/usb-console.py --capture 960` (the kernel log over USB);
3. `fastboot boot out/ram/boot-piano-macos-ram-A-bundled.img`, and check the console lines of SKILL §4 step 3;
4. optional: `maint-session.py --serial SERIAL --dry-run maint-boot map maint-exit`. On a unit other than the reference units
   `map` **stops on purpose** at the GPT checks.

With no root on the disk yet, the boot ends waiting for its root: that is the expected end of a first RAM boot. A boot that
misbehaves needs only a reboot: nothing was written.

### 5. Write to the disk

> **Not available yet for units other than the reference units.** Never force a refusal of the write tools. If you got to step
> 4, open an issue: your build, the RAM-boot result and your Ubuntu-side backup are what an install needs. A read-only unit
> probe can check a write plan against your own unit ([persistent-boot.md](persistent-boot.md) "Live-unit probe"), but the
> writers do not use it yet.

Every write on a reference unit follows: `--dry-run` first and read every line; backup first (three SHA-256 checks); after the
write, drop the cache and read the whole region back; one session at a time; never interrupt a running write (SKILL §5.1-5.2,
[persistent-boot.md](persistent-boot.md)).

### 6. First-boot checks

On the first boots from the disk: boot guard healthy, RAM window, Data store state, `sw_vers` 27.3 26C5035r, `hw.model`
Mac17,11, login window, touch, keyboard cover, Wi-Fi, sound, battery, one cold power cycle (SKILL §6).

## Upgrade

- **New users:** rebuild from each release tag; there is no downloadable binary upgrade.
- **Reference units:** a daily update replaces only the ESP and the Data-side userland layer and keeps the previous ESP as the
  rollback; when the new layer carries signatures the old ESP does not trust, restore the old layer under an ESP that trusts
  both, then the old ESP ([install-esp-v3.md](install-esp-v3.md)). The maintainer tooling it uses (`tooling/w49-ultimate-installer/`)
  is written for the reference units and is not a user installer. The reference build `w49-r5u9d` was installed on both units this
  way (12-06); its panel check also passes with the tablet in portrait. Unit 2's speaker calibration files are taken from its own
  persist backup and placed on the ESP; they are not in the repository.
- Changes: [CHANGELOG.en.md](../CHANGELOG.en.md); this release: [release-notes/v0.2.0-dp2.en.md](release-notes/v0.2.0-dp2.en.md).

## Recover

Least invasive first (SKILL §5.3, [persistent-boot.md](persistent-boot.md) §7):

- **Where the backups are:** the Ubuntu installer's full partition + GPT backup (on your own external disk); this project's
  per-write region backups in `PIANO_BACKUP_DIR`; session state in `out/persistent/<serial>/`.
- **Won't boot / hang / panic:** the boot guard returns to ABL fastboot within 180 s; or hold power + volume-down for 15-20 s. From
  ABL every RAM image boots as before, and a RAM image's own payload wins over the ESP on the disk.
- **Interrupted install:** do not retry the same write. Enter fastboot, look at the state read-only with
  `maint-session.py --serial SERIAL --dry-run maint-boot map maint-exit`, then undo the step from its verified backup with
  `maint-session.py rollback boot-a | esp | store | gpt` (each rollback is read back). Exit code 3 from `maint-session.py` is a
  protective hold: find out the state before going on.
- **Back to Android:** from ABL, the Ubuntu release's `tools/piano-switch.py` with **your own** `android-set` writes the slot-A
  Android boot set back (the Android row of [persistent-boot.md](persistent-boot.md) §7). This project never touches `userdata`,
  `super` or `metadata`. Android is also the charging path when macOS's off-mode charging is not available.
- **Multi-OS switching:** the boot selector on `boot_a` picks the system at power-on; back to Android with `piano-switch.py`
  as above, back to macOS with the same tool and the macOS boot set, then `maint-session.py ... slot-success-crc` fixes the slot
  flag (persistent-boot.md §7).
- **Factory:** restore your own full backup from the maintenance image. Never `flash_all_lock`.

## Known issues

- Everything under "Not yet in place": four non-public build inputs, disk install on the reference units only, no Linux build
  host, no direct stock-Android install path.
- Only the 512 GB and 1 TB models on HyperOS OS3.0.303.0 (slot A) are covered; other regions/firmware use a different Wi-Fi
  `board.bin` (G11).
- The firmware (FD) build is not bit-reproducible (EDK II timestamps); identify it by its hash (G9).
- Going back to Android and the maintenance image depend on the Ubuntu port's v1.1.0 release.
- USB host does not work yet (USB keyboards, mice and hubs fail to enumerate; in progress) and external displays are not
  supported. Use the keyboard cover or the on-screen keyboard during install and recovery, not a USB keyboard.
- System-level issues (Bluetooth pairing, sleep, charging, on-screen keyboard, IR, …): [release notes](release-notes/v0.2.0-dp2.en.md) and
  [known-issues.md](known-issues.md).

**Reporting a problem:** use the GitHub issue forms (build problem / boot report / device or feature report) with the release
tag, the step of this page, the exact command and the console capture; remove serial numbers, MAC addresses, calibration files,
keys and Wi-Fi network names before posting.
