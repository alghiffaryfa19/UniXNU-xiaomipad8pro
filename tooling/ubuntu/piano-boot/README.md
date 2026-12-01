# piano-boot (Ubuntu)

Switches the next or the persistent boot OS: macOS, HyperOS (Android) or Ubuntu. The cell is PMIC SID 0 SDAM
`0x7100` (`PPID 0x071`) byte `0x49`; the codec is boot-flag protocol v2, byte for byte identical to
`firmware/selector/bootflag.h`. Full reference: [docs/boot-flag.md](../../../docs/boot-flag.md).

## Install

    install -m755 piano-boot bootflag.sh /usr/local/bin/
    for f in piano-restart-*.desktop; do desktop-file-validate "$f"; done
    install -m644 piano-restart-*.desktop /usr/local/share/applications/

`bootflag.sh` here is a byte-identical staged copy — `tooling/switch/bootflag.sh` is the source of truth and the
repo's Makefile/tests keep testing the original (`test-piano-boot.sh` checks the copy with `cmp`).

## CLI

    piano-boot macos | android | ubuntu            # one-shot next boot
    piano-boot default-macos | default-android | default-ubuntu
    piano-boot clear | reset | show | status       # drop a one-shot / everything to 0x00 / read the flag
    piano-boot --dry-run [--mock-byte N] REQ       # preview, no backend access
    sudo piano-boot ubuntu    (or pkexec piano-boot ubuntu)

The SDAM nvmem node is root-owned: non-root only prints an advisory and lets the write fail in `bootflag.sh`;
use `sudo` or `pkexec` (polkit prompts for admin). After a successful request restart the tablet normally.

## Menu entries

Three per-OS `.desktop` entries ("Restart into macOS / HyperOS / Ubuntu"), each `Exec=pkexec
/usr/local/bin/piano-boot once-<os>`. The entry performs the request only — it does not reboot; restart normally
afterwards. Per-OS entries were chosen over one entry with freedesktop Actions because Actions only surface in
some launchers' right-click menus.

## Requirements and failure modes

- **Ubuntu kernel with qcom-sdam**: the script needs `/sys/bus/nvmem/devices/*` whose `of_node` is `sdam@7100`
  (`CONFIG_NVMEM_QCOM_SDAM`; override with `PIANO_BOOTFLAG_NVMEM=FILE`). No raw `/dev/spmi` fallback: the kernel's
  SPMI framework owns the PMIC arbiter and raw writes would race it ([docs/spmi-lock.md](../../../docs/spmi-lock.md)).
- **Byte not ours** (foreign writer) → exit 3, never written.
- Requests 9/10 (`once-windows`/`default-windows`) are reserved for the coming Windows picker and refused (exit 3).
