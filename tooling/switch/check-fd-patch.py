#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the switcher menu patch and, with --fd, its presence in a built piano firmware volume."""
import argparse
import lzma
import sys
import uuid
from pathlib import Path

R = Path(__file__).resolve().parents[2]
ACTIONS = ('android', 'android-default', 'macos-default', 'ubuntu', 'ubuntu-default')
LZMA_GUID = uuid.UUID('ee4e5898-3914-4259-9d6e-dc7bd79403cf').bytes_le


def piano_firmware_volume(fd):
    """Extract the LZMA guided section in piano.fdf's FVMAIN_COMPACT."""
    guid = fd.find(LZMA_GUID)
    start = guid - 4
    if start < 0 or fd[start + 3] != 2 or guid + 20 > len(fd):
        raise ValueError('missing guided LZMA section')
    size = int.from_bytes(fd[start:start + 3], 'little')
    offset = int.from_bytes(fd[guid + 16:guid + 18], 'little')
    if not 24 <= offset < size <= len(fd) - start:
        raise ValueError('invalid guided LZMA section bounds')
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE, memlimit=64 << 20)
    volume = decoder.decompress(fd[start + offset:start + size], max_length=32 << 20)
    if not decoder.eof:
        raise ValueError('truncated or oversized firmware volume')
    return volume


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fd', type=Path)
    parser.add_argument('--require-efi-map', action='store_true', help='require the extra-RAM and EFI-map audit markers')
    picker = parser.add_mutually_exclusive_group()
    picker.add_argument('--require-picker', action='store_true', help='require the picker with neutral sprites')
    picker.add_argument('--private-picker', action='store_true', help='require the picker with local sprites')
    args = parser.parse_args()
    if args.require_efi_map and args.fd is None:
        parser.error('--require-efi-map requires --fd')
    if (args.require_picker or args.private_picker) and args.fd is None:
        parser.error('picker checks require --fd')
    patch = (R / 'firmware/patches/unixnu/0003-UniXNULib-piano-boot-flag-menu-actions.patch').read_text()
    want = (R / 'firmware/selector/bootflag.h').read_text()
    sec = patch.split('b/package/UniXNUPkg/Library/UniXNULib/PianoBootFlag.h', 1)[1].split('\n', 1)[1]
    body = ''.join(line[1:] + '\n' for line in sec.split('\n') if line.startswith('+'))
    checks = [(body == want, 'PianoBootFlag.h in the patch = firmware/selector/bootflag.h'),
              (all(f'"{action}"' in patch for action in ACTIONS), 'the five actions parsed'),
              ('PianoBootFlagAction (PIANO_REQ_ONCE_ANDROID_VALUE)' in patch, 'android = once-Android request'),
              ('PianoBootFlagAction (PIANO_REQ_ONCE_UBUNTU_VALUE)' in patch and
               'PIANO_REQ_ONCE_UBUNTU_VALUE    7' in patch and
               'PIANO_REQ_DEFAULT_UBUNTU_VALUE 8' in patch, 'ubuntu = once/default-Ubuntu requests 7/8'),
              ('PianoBootFlag.c' in patch and 'UniXNULib.inf' in patch, 'sources listed in the inf'),
              ('PianoBootFlagRead (' in patch and 'OUT UINT8  *Val' in patch,
               'the observer boot-flag reader (decision-record freshness) declared')]
    picker_patch = (R / 'firmware/patches/unixnu/0004-UniXNULib-graphical-picker.patch').read_text()
    pogo_patch = (R / 'firmware/patches/unixnu/0005-UniXNULib-include-pogo-keyboard-core.patch').read_text()
    sm8750_patch = (R / 'firmware/patches/unixnu/0006-UniXNULib-include-sm8750-pogo-backend.patch').read_text()
    pogo_wire_patch = (R / 'firmware/patches/unixnu/0007-UniXNULib-wire-sm8750-pogo-platform.patch').read_text()
    tools_patch = (R / 'firmware/patches/unixnu/0010-UniXNULib-piano-tools-suite.patch').read_text()
    splash_patch = (R / 'firmware/patches/mu-silicium/0002-minimal-ring-boot-splash.patch').read_text()
    fb_banner_patch = (R / 'firmware/patches/0003-pianoPkg-silent-fastboot-banner.patch').read_text()
    fb_yield_patch = (R / 'firmware/patches/0005-pianoPkg-fastboot-usb-yield.patch').read_text()
    inf_patches = picker_patch + pogo_patch + sm8750_patch + pogo_wire_patch + tools_patch
    setup = (R / 'tooling/firmware/setup-mu.sh').read_text()
    sources = ('apple_picker.c', 'apple_picker.h', 'picker_font.h', 'picker_sprites.h',
               'uefi_picker_disk_detect.c', 'uefi_picker_disk_detect.h',
               'uefi_picker_glue.c', 'uefi_picker_glue.h', 'pogo_uefi_kb.c', 'pogo_uefi_kb.h',
               'pogo_sm8750_backend.c', 'pogo_sm8750_backend.h',
               'pogo_uefi_platform.c', 'pogo_uefi_platform.h',
               'piano_tools_logic.c', 'piano_tools_logic.h',
               'uefi_picker_record.c', 'uefi_picker_record.h')
    checks.extend([
        (all(f'+  PianoPicker/{src}\n' in inf_patches and src in setup and
             (R / 'firmware/bootmenu' / src).is_file() for src in sources),
         'picker, disk probe, Pogo and Tools sources staged and listed in UniXNULib.inf'),
        ('+    Picker = UniXNUPickerMenuRun' in picker_patch and
         '+  Status = uefi_picker_run (' in picker_patch and
         '+  Status = uefi_picker_run_with_sm8750 (' in pogo_wire_patch,
         'picker and SM8750 Pogo platform wired into the UniXNU entry loop'),
        ('+  Status = PianoToolsRegister ();' in tools_patch and
         'Status = PianoToolsUnregister ();' in tools_patch and
         'PIANO_FASTBOOT_YIELD_PROTOCOL' in fb_yield_patch and 'FbQuiescePogo ()' in fb_yield_patch,
         'built-in UEFI Tools Suite and PianoFastboot USB yield wired'),
        ('+    Preferred = uefi_picker_preferred_from_record (' in tools_patch and
         '+    FlagRead  = (PianoBootFlagRead (&LiveFlag) == EFI_SUCCESS);' in tools_patch and
         '+#include "PianoPicker/uefi_picker_record.h"' in tools_patch,
         'picker preference wired to the selector decision record (uefi_picker_record)'),
        ('+DrawMinimalBootRing (' in splash_patch and
         '-  Status = DisplayBootGraphic (BG_SYSTEM_LOGO);' in splash_patch and
         '+  DEBUG ((DEBUG_INFO, "fastboot: ready as piano-uefi\\n"));' in fb_banner_patch,
         'minimalist ring splash replaces Silicium logo and top-left fastboot text'),
    ])
    if args.fd:
        try:
            volume = piano_firmware_volume(args.fd.read_bytes())
        except (OSError, ValueError, lzma.LZMAError) as exc:
            sys.exit(f'FAIL FD extraction: {exc}')
        checks.extend((f'action: {action}\0'.encode() in volume, f'built FD contains menu dispatch for {action}')
                      for action in ACTIONS)
        checks.extend([(b'config: volume %s' in volume, 'built FD contains RAM payload precedence'),
                       ('taken (largest run)'.encode('utf-16le') in volume, 'built FD contains the extended DarwinBoot window')])
        if args.require_picker or args.private_picker:
            flavor, other = ('private', 'neutral') if args.private_picker else ('neutral', 'private')
            checks.append((f'picker: {flavor} sprites\0'.encode() in volume and
                           f'picker: {other} sprites\0'.encode() not in volume,
                           f'built FD contains the picker with {flavor} sprites'))
            checks.append((b'picker: detected OS mask 0x%x\0' in volume,
                           'built FD contains picker boot target detection'))
            checks.append((b'pogo: %a (%a)\0' in volume and b'fastboot: handoff cancelled, Pogo quiesce failed\n\0' in volume,
                           'built FD contains SM8750 Pogo platform wiring'))
            checks.append((b'tools: registered %u built-in piano tool(s)\0' in volume,
                           'built FD contains built-in UEFI Tools Suite'))
            checks.append((b'fastboot: USB suspend %r\n\0' in volume and b'fastboot: USB resume %r\n\0' in volume,
                           'built FD contains PianoFastboot USB yield protocol'))
        if args.require_efi_map:
            checks.extend([(b'piano-extra-ram\0' in volume, 'built FD contains the extra-RAM handoff'),
                           (b'piano-efi-map-audit\0' in volume, 'built FD contains the EFI-map audit handoff')])
    for ok, message in checks:
        print(('PASS ' if ok else 'FAIL ') + message)
    failures = sum(not ok for ok, _ in checks)
    print(f'{"FAIL" if failures else "PASS"}: FD patch checks, {failures} failures')
    return int(bool(failures))


if __name__ == '__main__':
    sys.exit(main())
