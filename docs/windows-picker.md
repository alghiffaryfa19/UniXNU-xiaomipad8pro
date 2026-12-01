# Windows tile in the UniXNU picker

A fifth tile boots Windows through the firmware's own chainload path. It appears
only when a Windows Boot Manager is actually present: without one the picker is
byte-for-byte today's four-tile selector, with the same cover-on/off boot time.

## Boot flow (UEFI, the stock Windows-on-ARM path)

Selecting the tile boots the entry as `UniXNUEntryEfi`: Boot.c resolves the
volume's device path, `gBS->LoadImage` of
`\EFI\Microsoft\Boot\bootmgfw.efi`, `gBS->StartImage`. This is exactly how a
Snapdragon tablet's stock UEFI boots Windows, and how GRUB's os-prober and
systemd-boot's auto-entries discover it (scan ESPs for the loader in the
standard Microsoft tree). Windows runs its own boot manager afterwards: its BCD,
its TPM/measurements, its BitLocker state stay on its side; UniXNU only hands
control over. On `LoadImage`/`StartImage` failure the payload returns and Main.c
shows `'<entry>' returned: %r` and re-enters the menu, like every other entry —
no hang.

## Detection

- Scan: every FAT volume the firmware exposes (all SimpleFileSystem handles,
  UFS LUNs and partitions alike; Windows may own a dedicated ESP or share ours)
  is probed for `\EFI\Microsoft\Boot\bootmgfw.efi` — a nonempty regular file.
  The config volume is probed first. No loader, no tile.
- Explicit entry (wins over the scan):

  ```toml
  [[entry]]
  type    = "windows"                # id defaults to "windows", title "Windows"
  partguid = "1234abcd-12ab-cd34-56ef-1234567890ab"  # optional
  label    = "WINESP"                # optional, FAT volume label, case-insensitive
  # path   = "\\EFI\\Microsoft\\Boot\\bootmgfw.efi"  # optional, this is the default
  ```

  `partguid` (the GPT unique-partition GUID, canonical text form) and `label`
  resolve against every exposed volume; both given must match. The entry wins
  over the scan whenever its loader verifies; an unresolvable explicit entry
  logs and the scan still runs. `type = "windows"` without `path` needs no
  `path` key (other EFI entries do).

- Default: the tile is never the auto-boot default unless the config points the
  default at the Windows entry.

## Guard and Pogo

- The pre-XNU bootloop guard never arms for Windows: it exists to break
  persistent-XNU bootloops and overnight battery drain, its SDAM state machine
  is keyed to the XNU boot flow, and a failed Windows boot has its own recovery
  (WinRE) — the guard would corrupt its semantics for no benefit.
- The Pogo teardown is unchanged: the picker's sm8750 stop runs when the picker
  exits and `UniXNUToolsStopPogo` gates the launch, exactly as for the
  Android/Ubuntu entries.

## Boot flag (decision, 2026-12-01 selector merge)

The tile is the only Windows road: the boot-flag protocol v2's Windows codes
(requests 9 `once-windows` / 10 `default-windows`, DEFAULT field 3) stay
reserved and REFUSED — no flag writer emits them ([boot-flag.md](boot-flag.md)).
The picker tile needs no flag: its detection already knows Windows is present,
and a once-windows byte would dead-end a fastboot-booted FD whose selector
cannot chainload bootmgfw. The tools' Default Boot OS cycler offers
macOS/Android/Ubuntu only.

## Host tests

`make -C firmware/bootmenu test` covers the scan with 0/1/2 Windows volumes and
directory/empty loaders (no tile), explicit-volume matching (partguid byte
order, label case, conjunctive), the 4/5-tile layouts, Windows selection from
keys and volume keys, and the four-tile behavior staying intact without
detection. The neutral preview set gains `uefi-v5-windows*.png` and the
`NEUTRAL_V5` reference digest is re-pinned.

## Zero-write RAM test plan (no tablet writes; `fastboot boot` only)

Reference: `boot-piano-selector-apple-v11-s3-windows.img` (unsigned, host-only
build). Nothing here flashes or signs anything; every run boots a RAM image
whose payload is the FAT volume UniXNU reads.

1. **No Windows installed → today's picker.** Boot the selector on the current
   layout (no Windows volume). Check: four tiles (macOS / HyperOS / Ubuntu /
   Options), countdown and cover behavior identical to the installed quiet
   selector, picker log shows the same detected OS mask as before. The tile
   must not appear, and boot time on/ off the cover must match today's.
2. **Harmless stand-in → tile appears and chain-loads.** Rebuild the selector
   image with one extra file in its FAT payload:
   `\EFI\Microsoft\Boot\bootmgfw.efi` — the UEFI Shell from the Mu build
   (`Build/pianoPkg/DEBUG_CLANGPDB/AARCH64/Shell.efi`) renamed. The payload is
   a FAT volume the firmware exposes (the RAM disk), so the scan finds it and
   it is also the preferred (config) volume — the "Windows shares our ESP"
   case, which is pad2's plan. (`fastboot boot` the image.) Check: the fifth
   tile labeled "Windows" with the four-pane glyph appears between Ubuntu and
   Options; selecting it runs the Shell (its banner on the GOP console); the
   picker's pogo stop runs on exit; exiting the Shell returns with the
   `'<entry>' returned` notice and no hang. Nothing is written: `fastboot
   boot` loads RAM only, the payload is a RAM disk, and the tablet's real ESP,
   boot partitions and data stay untouched. The "Windows owns a separate ESP"
   case needs no tablet either: the host tests cover a non-preferred volume,
   and it rides the pad2 install when Windows lands there.
3. **Failure path.** Same image with the stand-in an empty file or a
   directory, or removed: no tile again (re-run of step 1's checks).
