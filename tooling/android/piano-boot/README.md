# piano-boot (Android)

Switches the next or the persistent boot OS on the tablet: macOS, HyperOS (Android) or Ubuntu.
The cell is PMIC SID 0 SDAM `0x7100` (`PPID 0x071`) byte `0x49`; the codec is boot-flag protocol v2,
byte for byte identical to `firmware/selector/bootflag.h`. Full reference: [docs/boot-flag.md](../../../docs/boot-flag.md).

Values: `0x00` baseline (default macOS, nothing pending) · `0xE0` family is what writers store
(bits 1:0 one-shot: 0 none, 1 Android, 2 macOS, 3 Ubuntu; bits 3:2 default: 0 macOS, 1 Android, 2 Ubuntu, 3 Windows reserved) ·
the frozen legacy `0xA1/0xA2/0xA4/0xA5/0xA6` is read-compatible, never written · anything else is foreign and never written.
Requests 9/10 (`once-windows`/`default-windows`) are reserved for the coming Windows picker and refused today (exit 3).

## CLI

    piano-boot macos | android | ubuntu            # one-shot next boot
    piano-boot default-macos | default-android | default-ubuntu
    piano-boot clear | reset | show | status       # drop a one-shot / everything to 0x00 / read the flag
    piano-boot --dry-run [--mock-byte N] REQ       # preview, no backend access

Friendly names map to the `bootflag.sh` subcommands (`macos` → `once-macos` …); anything else passes through.
Non-root re-execs through `su -c`; with no su it errors and tells you to use root. After a successful request
the tablet must be restarted yourself: `su -c reboot`.

`bootflag.sh` here is a byte-identical staged copy for packaging — `tooling/switch/bootflag.sh` is the source of
truth and the repo's Makefile/tests keep testing the original (`test-piano-boot.sh` checks the copy with `cmp`).

## Termux

    su -c piano-boot ubuntu
    su -c reboot

## Install as a Magisk module

Zip `module.prop` plus `system/bin/piano-boot` and `system/bin/bootflag.sh` (mode 755); Magisk bind-mounts
`system/bin`, so the wrapper finds `bootflag.sh` next to itself. `module.prop`:

    id=piano-boot
    name=Piano boot flag
    version=v2
    versionCode=2
    description=piano-boot: switch the next/default boot OS (macOS, HyperOS, Ubuntu) via the SDAM flag
    author=piano

## Quick Settings tile

No APK ships here (the host has no guaranteed Android SDK). Any tile app that shells out works: a Tasker or
MacroDroid tile running `su -c piano-boot <os>` then `su -c reboot`, or a launcher/widget app with a root shell.

## Failure modes

- **No `sdam@7100` nvmem node** → the script errors "no sdam@7100 nvmem device". The kernel needs
  `CONFIG_NVMEM_QCOM_SDAM` (HyperOS 3 ships it). The fallback is a kernel with qcom-sdam, **not** raw `/dev/spmi`:
  the kernel's SPMI framework owns the PMIC arbiter and raw writes would race it ([docs/spmi-lock.md](../../../docs/spmi-lock.md)).
- **Byte not ours** (a foreign writer owns `0x49`) → exit 3, the byte is never written; clear it from that writer.
- **Request succeeded but nothing changed yet** → the flag only takes effect on the next boot; `su -c reboot`.
