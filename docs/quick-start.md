# Quick start (for humans)

Status: 2026-12-06, v0.2.0-dp2 (reference build `w49-r5u6`). The step-by-step guide with what is and is not possible yet
is [INSTALL.en.md](INSTALL.en.md) ([中文](INSTALL.md)); this page is the short version. The command-level reference remains the agent guide
[skills/install-piano-macos/SKILL.md](../skills/install-piano-macos/SKILL.md); this page summarizes and links.

The shape of the path, in order:

**Ubuntu first → build on a Mac → qualify on a RAM boot (nothing written) → install (owner-assisted for now).**

> [!WARNING]
> **Read this before touching the tablet.**
> - **Back up everything you care about first.** The prerequisite Ubuntu install repartitions the tablet; that
>   installer makes full partition and GPT backups — keep those backups on an external drive, ideally two. They
>   are your factory path back.
> - **Never write the firmware partitions** (`xbl`, `abl`, `tz`, `hyp`, `vbmeta`, `dtbo`, `persist`, modem/EFS),
>   **never write any `_b` (slot B) partition**, never `flash_all_lock`, and never flash boot partitions by hand.
>   This rule has no exceptions (see [persistent-boot.md](persistent-boot.md) §Partition safety).
> - Android's own data is designed to survive (its `userdata`/`super`/`metadata` partitions are never written),
>   but Android's **first boot after the repartition reformats its shrunk `userdata` — by design**. Expect a
>   fresh Android there; keep an intact Android side anyway, it is your charging fallback when powered off.
> - **Never copy another unit's data onto yours** (see the never-copy list below). A kernel collection from a
>   different unit has the wrong touch map and mistuned speaker protection; another unit's identity pins can
>   corrupt your storage layout.
> - Keep the tablet above ~50 % battery, and know the escape hatch: hold **power + volume-down 15–20 s** to force
>   fastboot from anywhere, including a hang.

## 0. Check you have the right tablet

- Xiaomi Pad 8 Pro with the **Snapdragon 8 Elite (SM8750)** — not the SM8950 model.
- Stock HyperOS **OS3.0.303.0 (slot A)** is the version this was developed against. On a newer build you must
  downgrade first; the downgrade and the bootloader-unlock process (a Xiaomi account, and a **7-day waiting
  period** after unlocking is requested) are documented in the companion Ubuntu-port project,
  [yzddmr6/xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline), `docs/INSTALL.en.md`.

## 1. Ubuntu first

Install Ubuntu on the tablet via the companion project above, before anything in this repository. That installer:

- makes the full partition + GPT backups (keep them);
- creates the partition layout this project expects;
- extracts your unit's own calibration data (touch, speaker protection) and identity records;
- generates **your unit's own AVB signing key** (`boot-signing.pem`) — **keep this file forever**; you cannot
  install your own builds without it, and it must never leave your machine.

## 2. Build on a Mac

- **An Apple-silicon Mac (M1 or later; Intel is not supported)**, macOS 27.2 with **Xcode 27.2** (full Xcode, not
  just the Command Line Tools), Homebrew, `fastboot`, Python 3.11+, about **90 GiB** free disk.
- Preflight: `bash tooling/repro/check-host.sh` — continue only with `0 FAIL`.
- Fetch the pinned sources: `python3 scripts/fetch-pins.py`.
- Fetch Apple's files (never distributed by us): `python3 tooling/repro/fetch-ipsw.py` downloads the pinned
  macOS 27.3 IPSW members from Apple's CDN (an Apple Account is needed for the KDK headers — see
  [ci.md](ci.md) §Phase-3 for the trusted-input story and the known gaps).
- One-shot build (dry-run first): `bash tooling/repro/fetch-and-build.sh --dry-run`, then without `--dry-run`.
  This produces the firmware (FD), the kernel, the kexts and the RAM images.
- Two inputs are still owner-held at this time (the base trust bundle and the Data seed — gaps G2/G3 in the
  skill's "Known gaps"); the skill lists each with its options.

## 3. Qualify on a RAM boot (nothing written)

This is the step this release actually verifies end-to-end for a new unit: **`fastboot boot` of a RAM image
writes nothing to the disk.**

```sh
fastboot boot out/ram/boot-piano-macos-ram-A-bundled.img
```

What must work on a desktop RAM image: the login window appears, touch and the keyboard cover respond, SSH over
the USB cable connects, Wi-Fi joins, and battery readings look sane (skill §4 has the full checklist). If it
boots and misbehaves, reboot — a RAM boot never touched your disk. Getting here means your unit's build chain
works; it is the release's verified stranger deliverable.

**A unit with 8 GB or 12 GB of RAM needs an image of its own SKU.** The default image describes 16 GB of DRAM: do not
RAM-boot it on a smaller unit (on 8 GB DarwinBoot draws no window at all; on 12 GB the window shrinks but the panic
region points past the DDR). Read the SKU from the unit's own device tree on Android, no root needed, then build for it:

```sh
adb shell cat /sys/firmware/devicetree/base/memory/reg > memory-reg.bin
python3 tooling/adt/ram_profiles.py --dt-reg memory-reg.bin     # prints 8g, 12g or 16g; refuses any other size
PIANO_RAM_PROFILE=12g tooling/k27/build-native-image.sh          # the example for a 12 GB unit
```

8 GB and 12 GB are **not verified on a real unit**; see the "RAM SKUs" table in [INSTALL.md](INSTALL.md).

## 4. Install — owner-assisted for now

**This is the honest part: installing on a unit other than the reference one is not supported yet.** The write
tooling is pinned to the reference unit's storage geometry and identity records, and refuses any other tablet on
purpose rather than guess. When you reach this step, bring it up with the maintainers — install happens today as
an assisted session with per-write backups, read-back verification and a rollback ladder
([persistent-boot.md](persistent-boot.md)). Nothing about the earlier steps is wasted: the build, the RAM
qualification and your unit's Ubuntu-side backup pack are exactly what such a session consumes.

### Never copy between units

Each unit's set is its own. **Never copy any of these from another unit onto yours (or between any two units):**

| Never copy | Why |
| --- | --- |
| The kernel collection (KC) | contains the unit's touch calibration and speaker-protection tuning — wrong unit = wrong touch map, mistuned speakers |
| The GPT pins / stock partition hashes | they are your unit's fingerprints; another unit's will not match and guard rails will (rightly) refuse |
| The Data seed / store identity | the user-data overlay is bound to it; a foreign seed can strand or destroy your data |
| The ADT (identity record) | carries the unit's serial, Bluetooth address, RAM window and pool UUID pins |
| The `android-set` / boot-record set | derived from your unit's own stock boot images |
| The ESP image or any ESP record from another unit | carries all of the above |

Per-unit artefacts are proven to differ measurably between two units; the KC differs by tens of kilobytes and the
touch controller vendor itself can differ. When in doubt: build fresh from your unit's own collected inputs.

## 5. After install

Daily driving, updates and recovery: [USING.md](USING.md). What works and what does not:
[STATUS.md](STATUS.md) and [known-issues.md](known-issues.md). Common problems: [FAQ.md](FAQ.md) and
[troubleshooting.md](troubleshooting.md).
