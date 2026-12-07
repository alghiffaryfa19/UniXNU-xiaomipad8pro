# The 27.3 line: macOS 27.3 (26C5035r) as Mac17,11 on piano

## Current line (2026-11-27)

The reference tablet's installed daily build is **v13.1y12q**, verified from disk on 2026-11-26. It boots macOS 27.3
(26C5035r) from the UniXNU `macos-27.3-26C5035r` profile as Mac17,11 / K114c / K114cAP at EL1. Gunyah remains at EL2.
The 27.3-only `macos-27.3` ESP entry uses the mac17j kernel collection base and `configs/k273-adt.toml`. The root is on
`linux_rootfs`, and the 200 GiB direct Data store is on `linux_data`. The installed v5 FD and ADT pair provides a 13 GiB
XNU window (13310 MiB measured on v13.1y12l). [Installed profile](USING.md#2-the-installed-profile) · [November 26 results](results-2026-11-26.md)

- **Kernel.** The k273 build uses the pinned k27 tree (xnu-12377 with its baseline patch series), the native patch series
  0053–0076, and `patches/k273`. `prepare-k27-tree.sh` relinks the native kernel at the 27.3 collection's segment addresses.
  Patch 0074 provides the read-only App cryptex view used by the GPU plug-in. Patch 0075 provides the 47-bit user address
  space used by Chrome WebGPU. Patch 0066 appends the ADT boot-argument tail, and 0076 exports the full merged line as
  `kern.piano_bootargs` for the USB shell and other updated helpers. [Native kernel patches](../patches/k27/README.md) · [November 25 results](results-2026-11-25.md) · [November 26 results](results-2026-11-26.md)
- **Daily profile.** Data switches to M4 concurrent mode after mount. M5 write-back and queue modes remain off. USB debug
  network TX flow control is on by default and passed 66/66 exact transfers in qualification. Display stays at 60 Hz with
  Night Shift routing, native panel sleep and refresh switching off. Fixed 120 Hz and 144 Hz have RAM scanout results.
  [Support status](STATUS.md) · [Hardware backlog](BACKLOG-hardware.md)
- **Build and install references.** [`scripts/fetch-pins.py`](../scripts/fetch-pins.py) fetches the pinned source checkouts. The k27 tree
  comes from the macOS-DroidVM pin and `patches/k27-tree`. GitHub-hosted checks cover privacy, pins and host self-tests, including
  the Adreno830 suite. The second-unit guide covers host prep, RAM qualification, guarded installation and the remaining
  gaps in reproducing the daily profile.
  [CI and releases](ci.md) · [Second-unit install guide](../skills/install-piano-macos/SKILL.md)

## Historical migration (2026-11-12 to 2026-11-14)

On 2026-11-12 the owner chose the UniversalMac 27.3 profile and its Mac17,11 identity. The first 27.3 build ran beside the
then-installed 27.0.1 (26A434) VirtualMac2,1 line. On 2026-11-14 the 27.3-only ESP replaced the dual ESP and the 27.0.1 volume
and store were cleared. [Install design](persistent-boot.md) §13.8 · [November 14 results](results-2026-11-14.md)

Approach (owner, 2026-11-12): migrate everything at once (every native kext of configs/k27-native-kexts.txt, the k27 kernel with
0053-0065, the ADT and board pieces, the image tooling, the Turnip plugin), build the first RAM image fast, then fix by booting.

## 1. Historical comparison with the 27.0.1 line (2026-11-12 to 2026-11-14)

| Piece | 27.0.1 line | Early 27.3 line | Where |
|---|---|---|---|
| Kernel | k27 tree: xnu-12377 + 0001-0052 + patches/k27 0053-0065, `K27_VARIANT=native` | the same source + `patches/k273` (0001: UniXNU's Darwin 26 system calls), relinked at the 27.3 collection's segment addresses | `tooling/k273/prepare-k27-tree.sh`, `patches/k273/`, `tooling/kc/` |
| Apple kexts | vma2 kernelcache 26A434 (`$PIANO_K27_TREE/out/kc/kc27.bin`) | `kernelcache.release.mac17j` 26C5035r (sha256 d1003b51..., the profile's pin) | `tooling/k273/decompress-kernelcache.py` |
| Kept kexts | `configs/kc-keep.txt` + the natives' libraries: 48 kexts | the same 48 (all present in mac17j; 0 kernel symbols they reference are missing from our kernel) | `tooling/k27/check-native-kexts.py` unchanged |
| Native kexts | `configs/k27-native-kexts.txt` | the same list and objects; NativeGopDisplay with `NATIVE_GOP_IOMFB_ABI=2` (below) | `tooling/k27/build-native-gop-display.sh` |
| ADT identity | `configs/k27-adt.toml` (VirtualMac2,1, chip 0x8011) | `configs/k273-adt.toml` (Mac17,11, K114c, K114cAP, chip 0x6050, board 4; product name "Xiaomi Pad 8 Pro"; vmm-present 0) | `make-piano-adt.py --identity` |
| Root | linux_rootfs: SHNGROOT + OS (27.0.1) + SystemOS (retired and cleared 2026-11-14) | **linux_rootfs since 2026-11-14**: SHNGROOT + OS (27.3 System volume) + SystemOS; `linux_data` held the root before §13.8 and now holds the 200 GiB Data store | `tooling/k273/make-systemos.sh`, `make-root-image.sh`; NativeUfs `native-ufs-root-part=linux_rootfs` |
| Trust | 27.0.1 bundle | the same own module + 27.3's static, System and App trust caches | `tooling/k273/make-trust.py` |
| Data seed | out/inputs/scratch-data.img | first images: the same seed (the daily Data as before an update), volatile (`data-persist=0`) | `make-root-image.sh` (`K273_SEED` for another) |
| GPU userland | Turnip on ABI v2 + NativeAdrenoMetal.bundle | the same bundle, staged into the 27.3 seed copy | `tooling/metal/build-turnip-a830.sh` |

### Historical kernel collection findings (2026-11-12)

- mac17j is an SPTM collection: top-level `__DATA_SPTM` and `__TEXT_BOOT_EXEC` hold only Apple's kernel and dropped kexts; the
  KC builder leaves them out after checking that nothing kept or linked lies in them (`patches/k273-kc/0001`). Its header takes
  two pages (0x8000); our collection's one-page header leaves the second to the kernel's `__TEXT` at 0x4000, as with kc27.
- The relinked kernel fits: `__TEXT` 0x4000, `__DATA_CONST` 0xdc0000, `__TEXT_EXEC` 0x49d0000 (ends before Apple's `__KLD`
  0x549c000), `__KLDDATA`/`__DATA`/`__BOOTDATA` 0x58a8000-0x5b04000, `__LINKINFO` 0x5d3c000 (`tooling/kc/kc_layout.py`).
- AMFI's PAGE_SHIFT_CONST slot (the k27 rebind to `_k27_amfi_page_shift`) is 0xfffffe00081d4630 in mac17j, now found by its
  target instead of a fixed address.
- Family ABIs our kexts derive from (`tooling/k273/check-family-abi.py` 27.0.1 vma2 vs 27.3 mac17j): IOHIDDevice,
  IOHIDEventService, IOEthernetController, IONetworkController, IOBlockStorageDevice, IOAccelerator, IOSurface,
  IOMobileFramebufferUserClient, IOAVElement, IOMobileFramebuffer: same vtables and instance sizes. **IOMobileFramebufferLegacy
  9120 bytes (7640) and IOMFBSwapIORequest 4056 (3400)**, same vtables: Apple builds IOMobileGraphicsFamily per platform (both
  are version 343.0.0). NativeGopDisplay's offsets for mac17j come from the family's own code, instruction for instruction over
  the 1105 functions of the same length (`tooling/k273/diff-field-offsets.py`): Legacy fields +1472 (6720 -> 8192 ...), the swap
  request's +160 (980 -> 1140 ...), its surfaces 2944 -> 3336, its queue links 3384 -> 4040; rectangles, dirty region, notify
  request and IOAVElement unchanged. 27.0.1's `kSwapInfoHeld` (+7634) is AppleParavirtDisplay's own field in the family's tail
  padding (no family code touches it): not read for 27.3. mac17j has no IOMobileFramebufferLegacy subclass to name the pure
  virtual slots, so the declarations come from the vma2 collection (same vtables) with mac17j's instance size.

## 2. Historical migration plan and effort (2026-11-12)

| # | Step | State | Effort left |
|---|---|---|---|
| 1 | Inputs: the K114c members of the pinned IPSW (13.3 GB of 27.2 GB, resumable ranges), decrypted, pins checked | done | - |
| 2 | Kernel + KC: relink, 27.3 KC with all natives, the IOMFB ABI | done (first image) | by boot logs |
| 3 | ADT identity, root image (OS + SystemOS), trust bundle, seed | done (seed: 27.0.1's) | fresh 27.3 seed: 0.5 day |
| 4 | RAM image + checklist (below) | built | - |
| 5 | Boot-driven fixes: what 27.3's userland asks of a 27.0.1-era kernel (syscalls, KPIs: UniXNU's `darwin26-*` / `macos-*` patches are the reference), Metal selectors new in 27.3, Mac17,11-specific daemons | after the first boot | 1-3 days |
| 6 | A fresh 27.3 Data seed (UniXNU's `make-macos-data-seed.py` or the k27 recipe with the owner's account record) | open | 0.5 day |
| 7 | The 27.3 line's installed profile (ESP with the 27.3 KC/ADT/seed, store at the end of linux_data) | after a stable desktop | 0.5-1 day |

## 3. Historical first root image and disk layout (2026-11-12)

The first 27.3 root went on `linux_data` beside the 27.0.1 system. Section 7 records the move to `linux_rootfs`.

`tooling/k273/make-root-image.sh` -> `out/inputs/k273/root/root.img` and `root.json` (volumes, windows, sha256s, LBAs).
2026-11-12: 20936916992 bytes, sha256 `2f8ef3550f5c94bb831676e1e8a3894416563c08297c0192f8e29971fd5db1b8`; manifest `089b937d...`;
OS window 0x100000 (14493417472 B, sha256 `40d8282e...` = the profile's `os_image_sha256`, volume 84581E99-85BE-4957-AC53-2947E887B3E4);
SystemOS window 0x35ff00000 (6442450944 B, sha256 `a5346509...`, volume 07AD53B3-7565-4004-B574-F45FAC3753FB).

Write: LUN 0 `linux_data` (#36), 4096-byte LBAs 71789568-76901119 (5111552 blocks, the image exactly) from the partition's first
block; the rest of linux_data (to LBA 124552186) is untouched; no GPT change. From the maintenance RAM image:
`dd if=root.img of=/dev/sda36 bs=4M conv=fsync`, then read back 20936916992 bytes and compare the sha256. The old ext4 of
linux_data is overwritten (owner decision).

## 4. RAM images and the historical first boots

For a RAM build on the reference layout, set `K273_ROOT_PART=linux_rootfs` with `tooling/k273/build-k273-image.sh`.
`K273_KERNEL` selects a specific prepared kernel when needed. To test the exact ESP payload, see the
`build-k273-esp.py --root-part linux_rootfs` recipe and its RAM test in §13.8 of the install design.
[RAM build guide](USING.md#4-test-a-change-ram-boot-nothing-written) · [Install design](persistent-boot.md)

### Historical desk-dev images (2026-11-13)

The commands and checks below describe the first 27.3 RAM images, with the root on `linux_data` and volatile Data.

```sh
PIANO_GPU=2 tooling/k273/build-k273-image.sh            # KC, ADT, Turnip stage (27.3 trust) in out/
DESK_EXTRA=native-ufs-root-part=linux_data DESK_RESET_AFTER=1800 PIANO_DATA_PERSIST=0 PIANO_K27_TREE=$PWD/out/k273/k27-tree \
  tooling/k27/build-desktop-images.sh desk-dev            # out/ram-desk-dev, out/ram-desk-dump
```

First image (2026-11-13 00:10): `ram-k273-desk-dev` sha256 `5d998d3d5a70e8f0ba6f0524b6e82150a97a7c63bafda91d65b999a53d693d67`
(KC `7bf32dc8...`: 48 Apple kexts of mac17j, 25 native kexts, every vtable check 0 problems; ADT `5bc3409f...`; trust `5e4d958e...`;
seed: the 27.0.1 seed + Turnip + the desk-dev stage, identity `a53a3c05...`, data-persist=0), returns to fastboot after 1800 s
(`piano-reset-after`, `piano-reset-to=bootloader`) or on `reset fastboot`. The Metal plugin is byte for byte the 27.0.1 line's.
Second image (00:20): `ram-k273-desk-dev-s1` sha256 `344297d9a22986279f29ed0ff92f5624dc5f2bced8cc511078c786990eb338c9`, the same
with `patches/k273/0001` (UniXNU's darwin26-syscalls: the Darwin 26 system calls k27 leaves as nosys) in the kernel, KC `725856ed...`;
the added calls are inert unless called, so it is the one to boot first, the first image its control.

**Size limit (2026-11-13).** `ram-k273-desk-dev-s1` (294952960 bytes) never left ABL after `fastboot boot`'s OKAY (owner's loop
log 20261113-004027): the UEFI map's kernel region is 256 MiB, and the 27.0.1 line's 247767040-byte images boot. What had grown was
the kernel collection (92.8 -> 135.9 MB: mac17j keeps the symbol tables of all its 370 kexts). Now:
`tooling/k273/compact-kc-linkedit.py` (`KC_COMPACT_LINKEDIT=1`, the 27.3 line's default) keeps only the kept entries' symbols
(114.2 MB), and `tooling/k27/compact-seed.py` (`DESK_COMPACT_SEED=1`) zeroes the seed's free blocks, which held the Metal plugin the
Turnip stage replaced (124.7 -> 101.1 MB). `build-ram-images.py` refuses an image above `PIANO_IMAGE_MAX_BYTES` (250000000) and
`verify-ram-images.py` fails one. `ram-k273-desk-dev-s1b`: 245669888 bytes, sha256
`96e5ef285001ea36d92605f965ed54592d96fe5428d9ab2e6ff97ada7891cace` (KC `20b08b86...`, seed `57a354da...`); build it with
`DESK_COMPACT_SEED=1` added to the desk-dev command above.

**First boot (2026-11-13 01:02, `ram-k273-desk-dev-s1b`, owner's run).** Confirmed on the tablet: NativeUfs takes the root from
linux_data (`root-part=linux_data`, 2 windows published), the root waits on 84581E99 and mounts, every firmlink 0, Data volatile;
over the root shell `sw_vers` 27.3 26C5035r and `hw.model` Mac17,11; WindowServer, loginwindow, SecurityAgent and MenuBarAgent are
GPU clients. The panel stayed black but for the cursor: 27.3's WindowServer draws its framebuffers as '&BGA' (Apple's
lossless-compressed BGRA spelling, one plane), which NativeGopDisplay refused (`a frame surface 3200x2136 format 0x26424741 row 3200
... is not read`). Swaps did complete (the family's last-completed went 1 -> 814; the `swap_wait` lines are WindowServer's
non-blocking polls, as on 27.0.1), so the ABI=2 offsets held. Fix: '&BGA' read as BGRA from its plane 0, which the Metal plugin
renders linearly (`ram-k273-desk-dev-s1c`, sha256 `43a25f0c56d40178b6a9a9b96d904765904418f32692b2a564273701b83aa61b`).

Checklist of the first 27.3 boot (each with the console line that answers it):

1. The collection links and starts: `kc-build` log `wrote ...`; on the console the native kexts' start lines (`NativeUfs: start ...
   root-part=linux_data`, `PianoDwc3`, `NativeGopDisplay`).
2. The root image is found: `NativeUfs` manifest status 0, windows OS and SystemOS published; `Waiting on <dict> IOMedia ... UUID
   84581E99...` then the root mounted (`k27: firmlink ...` lines, `owner cache` stage 6).
3. launchd starts (`launchd` exec log), boot tasks run, no panic in the first 120 s (`piano-reset-after` returns to fastboot).
4. The USB console and root shell (desk-dev profile): `pianousb-shell` reachable; `sw_vers` says 27.3 26C5035r; `sysctl hw.model`
   Mac17,11; `ioreg -l | grep product-name` Xiaomi Pad 8 Pro.
5. WindowServer and the login window on the A830 (`piano-gpu=2`): the panel shows the login window (webcam); NativeGopDisplay's
   swap lines carry IDs and dirty regions (the mac17j offsets work: a wrong offset shows as swaps never completing or garbage IDs).
6. Input: keyboard cover keys reach the login field; touch taps (`piano-touch=2`).
7. Login with the debug account; Dock, Finder; Metal clients (`log show` of WindowServer for Metal plugin errors: new MTLDevice
   selectors in 27.3 abort here).

**Historical ADT boot-args test (k27 0066, 2026-11-13; [bringup-debugging.md](bringup-debugging.md) §5.2).** The first installed 27.3
entry's line was 989 bytes. With 0066 in the kernel the `piano-*` driver arguments move into the ADT (`/chosen/piano-boot-args-NAME`,
the line says `piano-boot-args=NAME`) and the kernel appends them to the boot-args before anything reads them. Kernel:
`tooling/k273/prepare-k27-tree.sh` on a k27 tree with 0066 applied (`kernel-k273-0066-s0001-native.macho`, sha256 `8b70f531...`).
First RAM test `ram-k273-bootargs` (sha256 `48bbc4ac...`, 237281280 bytes): the installed entry's line with `data-persist=0` plus
`piano-audio=1 piano-reset-after=900 piano-reset-to=bootloader`, built with
`PIANO_DATA_PERSIST=0 PIANO_EXACT_ARGS="<line>" PIANO_EXTRA_ARGS="piano-audio=1 piano-reset-after=900 piano-reset-to=bootloader"
build-ram-images.py --kc <27.3 KC with the 0066 kernel> --seed/--trust out/inputs/k273/store-seed/... --adt out/adt/piano-k27.adt`:
line 663 bytes (8 CPUs) with `piano-boot-args=ram`, 23 arguments (407 bytes) in `/chosen/piano-boot-args-ram`, boot-args 1071 bytes;
the seed 89860516 and `data-store-lba=117998394` as the entry's. Checklist: (1) console `piano-boot-args: /chosen/piano-boot-args-ram
(408 bytes): 407 bytes appended, boot-args 1071 bytes (line 663)`; (2) `PianoAudio: start: piano-audio=1 ...` and `PianoAudio: survey
done: ...` (the kext's probe declines without `piano-audio`, which only the ADT carries); (3) the drivers whose arguments all moved
come up as on the installed entry: the USB console (`piano-usb=2`), the root shell and USB network, the A830 desktop, touch, Wi-Fi
level 6; (4) on the USB console `args` prints the 1071-byte line; `sysctl kern.bootargs` its first 1017 bytes (cut after the last whole argument under 1024: it ends at `piano-power-delay=0`); (5) the
reset after 900 s (it stayed on the line) or `reset fastboot`.

## 5. Historical open questions from the first 27.3 builds (2026-11-12 to 2026-11-14)

These notes record the migration's initial trust, firmlink, kext and seed questions. The current hardware and release follow-ups
are tracked in the [hardware backlog](BACKLOG-hardware.md) and [CI guide](ci.md#open-items).

- Trust/signing: the System volume of the IPSW is unsealed ("Sealed: No") and the k27 dev build publishes the windows unverified
  (`NATIVE_UFS_UNVERIFIED_ROOT`), as for 27.0.1; the profile's owner-signed root policies are not used by the k27 chain.
- 27.3's `/usr/share/firmlinks` adds `/pkg`, which k27's fixed list of ten firmlinks lacks (`/pkg` is then the read-only system's
  empty directory); a one-line kernel change if something writes there.
- The UniXNU profile's root list keeps more kexts (IOGPUFamily, the USB device/host stacks, IOBluetoothFamily, IO80211Family,
  EndpointSecurity, AppleHIDKeyboard ...); this line keeps the 27.0.1 line's set, whose drivers stand in for the hardware ones.
- The 27.0.1 seed with the 27.3 system skips the Data migration of an update; a fresh 27.3 seed is step 6.

## 6. Historical dual-boot entry on the installed ESP (2026-11-13)

`tooling/k273/build-dual-esp.py` makes the installed ESP (its build record, default `out/persistent/installed.json`'s image) with
one entry more, `macos-27.3`, and nothing else changed: every file and every entry of the base (the default `macos`, its timeout,
`macos-diag`, `fastboot`, the actions) byte for byte, checked against the base's record. The new entry boots
`Payloads/k273/{kernel.macho,.adt,.trustcache}` with `Payloads/k273/scratch-data.img`, and its arguments are the base's `macos` line
plus `native-ufs-root-part=linux_data data-store-lba=N` (the daily profile's drivers and levels: charging 2 with
`piano-power-delay=0`, USB net and shell, keyboard, touch, backlight, Wi-Fi 6, boot guard 180; 989 of DarwinBoot's 1000 bytes).

Its Data store is its own, and the two can never resume each other:

| | 27.0.1 (`macos`) | 27.3 (`macos-27.3`) |
|---|---|---|
| root partition | linux_rootfs | linux_data (`native-ufs-root-part`) |
| store window | end of linux_rootfs, LBA 68119455 | end of linux_data below the 1 GiB reserve: LBA 117998394-124290042 (the root image ends at 76901119) |
| seed | 8f333110 (12 GiB), unbound | 89860516 (24 GiB: `compact-seed.py --grow-gib 24` of the desk-dev seed) |
| binding | none (its collection has no `data-store-lba`) | `data-store-lba=117998394`: NativeUfs refuses any other window place; NativeRamBlock keeps any valid store not bound to that LBA (`PersistOverlay.h` `kBound`, the LBA in the header's extension) and binds its new store to it |

A kernel that never names linux_data (the installed 27.0.1 collection) cannot open the 27.3 window; the 27.3 kernel with its
arguments cannot open any window but its own, and keeps an unbound store (the 27.0.1 one) even of its own seed (host tests:
`package/NativeRamBlock/Test/guard.cpp`, the binding section). The seed identities differ as well, so the seed guard separates them
too. Tools: `common.check_store_size` takes a linux_data store of any size only with its `data-store-lba`; `maint-session.py
k273-store` reads both store headers (the 27.3 one blank or bound to its LBA with its seed; the installed one unbound).

The 27.3 store's seed was its base for the first installed line: every later ESP of that step took the same seed file
(`out/inputs/k273/store-seed/scratch-data.img`, then identity 89860516...). **2026-11-14:** that seed was grown to 200 GiB and
carried over with the owner's store under identity `9bd6f902` at LBA 71859642 on `linux_data`
([persistent-boot.md](persistent-boot.md) §13.8). The retired 27.0.1 line no longer keeps a base store.
Its RAM test: `build-ram-images.py` with `PIANO_EXACT_ARGS` = the entry's line (`out/ram-k273-entry`): the same payload and the same
arguments, `data-persist=2` on the new store (its first boot creates the store; the installed entry then resumes it).

## 7. Historical 27.3-only installation (2026-11-14)

Owner decision 2026-11-14: the 27.0.1 line goes. First the installed dual ESP is replaced by one with the 27.3 entry alone, then,
once that has booted, linux_rootfs (the 27.0.1 system volume and its Data store) is backed up and cleared. The recipe, its checks
and its rollbacks are [persistent-boot.md](persistent-boot.md) §13.

`tooling/k273/build-k273-esp.py` takes `macos-27.3` from the dual ESP (`esp-dual33d-k273d`, `93baea7a…`) byte for byte: the
entry's four files in `Payloads/k273/` (collection `3fd3ed71…`, ADT `7e1ce73d…`, trust cache `72ebcaf8…`, seed `848c8252…`), the
entry's table with its 989-byte line, and the firmware its collection pins. It adds a `fastboot` entry on the same payload (no UFS
root, no store, no `piano-*` driver, reset after 1 s) and the actions; it has no 27.0.1 payload and no entry that uses linux_rootfs.
Result: `esp-k273-only.img`, sha256 `9fe17e65015f8c16743bd1faf3c64e060003784a934c409261a021134a4dff3b`. No `macos-27.3-diag`:
the line with `piano-reset-after/-to` is 1037 bytes, over DarwinBoot's 1000 (k27 0066's ADT arguments, §4, would make room once the
installed kernel has it).

For the first 27.3-only ESP, the store facts came from the inputs: the partition and LBA from the line
(`native-ufs-root-part=linux_data data-store-lba=117998394`), the window's size from the seed (89860516, 24 GiB: 6291649 blocks).
That was the superseded step-1 layout. **The v2/v3 installation moved to `native-ufs-root-part=linux_rootfs`,
`data-store-part=linux_data`, LBA 71859642, 52430401 blocks and seed `9bd6f902` (200 GiB)** ([persistent-boot.md](persistent-boot.md)
§13.8). The record's `seed` and `store` are the installed store's; `maint-session.py` checks that store on the tablet before it writes the ESP
(bound to its LBA, of that seed, at NativeUfs's place in linux_data as mapped), and `rootfs-clear` accepts only such an ESP on the
tablet. The RAM test of this payload and line is `out/ram-k273-entry2` (the same four files, the same line, the v5 FD), and the
dual ESP had booted the entry as its default from 2026-11-13 until the 27.3-only ESP replaced it on 2026-11-14
([results-2026-11-14.md](results-2026-11-14.md)): no new RAM image was needed.

After step 2 the old 27.0.1 contents of linux_rootfs (LBA 56060928-71527423, 59 GiB) were discarded. **Later on 2026-11-14 the
whole-disk layout was installed, not merely designed:** the 20.9 GB 27.3 root image moved onto `linux_rootfs`, and the owner's
Data grew to 200 GiB over `linux_data` ([persistent-boot.md](persistent-boot.md) §13.8,
[results-2026-11-14.md](results-2026-11-14.md)).
