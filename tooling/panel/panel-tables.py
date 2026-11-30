#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""piano's panel tables (data/panel/*.tbl): check and emit the C header PianoDpu builds from.

The source revision, input files and format are in data/panel/README.md. The tables are committed
hardware data; this tool only parses, checks and emits them. It is not a C parser.

Usage:
    panel-tables.py header DIR OUT.h       the C header (the on-command records, the DSC configuration
                                           constants, the packed PPS)
    panel-tables.py check DIR              the tables against their MANIFEST
    panel-tables.py manifest DIR           rewrite the MANIFEST (counts and SHA-256)
    panel-tables.py --self-test            the parser and the checks against synthetic tables
"""
import argparse
import hashlib
import re
import sys
from pathlib import Path

ON_COMMAND = 'nt36532-on-command.tbl'
DSC = 'nt36532-dsc.tbl'


class Bad(Exception):
    pass


def parse_on_command(text):
    """The on-command table: ('w', bytes...) and ('d', ms) records plus the header facts."""
    panel, source, rates = None, None, None
    records = []
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        if line.startswith('panel '):
            panel = line.split(None, 1)[1]
            continue
        if line.startswith('source '):
            parts = line.split()
            if len(parts) != 3:
                raise Bad(f'{ON_COMMAND}: bad source line')
            source = (parts[1], parts[2])
            continue
        if line.startswith('rates '):
            rates = line[len('rates '):].strip()
            continue
        parts = line.split()
        if parts[0] == 'W':
            bytes_ = [int(p, 16) for p in parts[1:]]
            if not bytes_ or any(b < 0 or b > 0xff for b in bytes_):
                raise Bad(f'{ON_COMMAND}: bad W line: {line}')
            records.append(('w', bytes_))
        elif parts[0] == 'D':
            if len(parts) != 2:
                raise Bad(f'{ON_COMMAND}: bad D line: {line}')
            ms = int(parts[1])
            if not 0 < ms <= 1000:
                raise Bad(f'{ON_COMMAND}: delay out of range: {line}')
            records.append(('d', ms))
        else:
            raise Bad(f'{ON_COMMAND}: unknown line: {line}')
    if not panel or not source or not rates:
        raise Bad(f'{ON_COMMAND}: missing panel/source/rates')
    sleeps = [i for i, r in enumerate(records) if r[0] == 'w' and r[1][0] == 0x11 and len(r[1]) == 1]
    if len(sleeps) != 1:
        raise Bad(f'{ON_COMMAND}: expected exactly one bare W 11 (sleep-out), found {len(sleeps)}')
    if records[-1] != ('w', [0x29]):
        raise Bad(f'{ON_COMMAND}: the last record must be the bare W 29 (display-on)')
    if sleeps[0] < 2 or records[sleeps[0] + 1] != ('d', 120):
        raise Bad(f'{ON_COMMAND}: W 11 must precede D 120')
    return {'panel': panel, 'source': source, 'rates': rates, 'records': records,
            'replay_end': sleeps[0]}


def DSC_KEYS():
    return ['version_major', 'version_minor', 'slice_height', 'slice_width', 'slice_count',
            'picture_width', 'picture_height', 'bits_per_component', 'bits_per_pixel',
            'block_pred_enable', 'convert_rgb', 'vbr_enable', 'simple_422', 'native_422',
            'native_420', 'line_buf_depth', 'rc_model_size', 'mux_word_size', 'initial_xmit_delay',
            'initial_offset', 'first_line_bpg_offset', 'range0_max_qp', 'flatness_min_qp',
            'flatness_max_qp', 'rc_quant_incr_limit0', 'rc_quant_incr_limit1', 'rc_edge_factor',
            'rc_tgt_offset_low', 'rc_tgt_offset_high']


def parse_dsc(text):
    """The DSC table: the scalar keys, the three 15/14-wide lists and the packed 128 bytes."""
    keys, source = {}, None
    buf_thresh, min_qp, max_qp, bpg, packed = [], [], [], [], []
    section = None
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        if line.startswith('source '):
            parts = line.split()
            if len(parts) != 3:
                raise Bad(f'{DSC}: bad source line')
            source = (parts[1], parts[2])
            continue
        parts = line.split()
        if parts[0] == 'dsc':
            section = 'dsc'
            continue
        if section != 'dsc':
            raise Bad(f'{DSC}: a line outside any section: {line}')
        if parts[0] == 'buf_thresh':
            buf_thresh = [int(v) for v in parts[1:]]
            continue
        if parts[0] == 'range_min_qp':
            min_qp = [int(v) for v in parts[1:]]
            continue
        if parts[0] == 'range_max_qp':
            max_qp = [int(v) for v in parts[1:]]
            continue
        if parts[0] == 'range_bpg_offset':
            bpg = [int(v) for v in parts[1:]]
            continue
        if parts[0] == 'packed128':
            packed = [int(v, 16) for v in parts[1:]]
            continue
        if parts[0] in DSC_KEYS():
            if len(parts) != 2:
                raise Bad(f'{DSC}: bad {parts[0]} line')
            keys[parts[0]] = int(parts[1])
            continue
        raise Bad(f'{DSC}: unknown line: {line}')
    missing = [k for k in DSC_KEYS() if k not in keys]
    if missing:
        raise Bad(f'{DSC}: missing keys: {missing}')
    if len(buf_thresh) != 14 or len(min_qp) != 15 or len(max_qp) != 15 or len(bpg) != 15:
        raise Bad(f'{DSC}: the buf_thresh/range lists must hold 14/15/15/15 entries')
    if len(packed) not in (0, 128) or any(v < 0 or v > 0xff for v in packed):
        raise Bad(f'{DSC}: packed128 must hold 128 bytes')
    if any(v < -32 or v > 31 for v in bpg):
        raise Bad(f'{DSC}: range_bpg_offset must fit 6 bits signed')
    return {'source': source, 'keys': keys, 'buf_thresh': buf_thresh, 'min_qp': min_qp,
            'max_qp': max_qp, 'bpg': bpg, 'packed': packed}


def check_consistency(on, dsc):
    """Facts the two tables agree on."""
    k = dsc['keys']
    if k['version_major'] != 1 or k['version_minor'] != 1:
        raise Bad(f'{DSC}: the pinned driver packs DSC 1.1 only')
    if k['bits_per_pixel'] != 8 or k['bits_per_component'] != 10:
        raise Bad(f'{DSC}: the pinned panel runs 10 bpc / 8 bpp')
    if k['slice_width'] != 800 or k['slice_height'] != 24 or k['slice_count'] != 2:
        raise Bad(f'{DSC}: the pinned panel runs two 800x24 slices')
    if k['first_line_bpg_offset'] != 13 or k['range0_max_qp'] != 8:
        raise Bad(f'{DSC}: the panel decoder needs BPG offset 13 and range-0 max QP 8')
    if dsc['max_qp'][0] != k['range0_max_qp']:
        raise Bad(f'{DSC}: range_max_qp[0] disagrees with range0_max_qp')


def spec_bytes(dsc):
    """The PPS bytes the spec's encoding gives for the scalar configuration (bytes 0-13),
    independent of the packed128 row: this only guards the table against transcription slips
    in the encoded bytes; the C packer's byte-exact check lives in the host tests."""
    k = dsc['keys']
    bpp16 = k['bits_per_pixel'] << 4
    out = bytearray(128)
    out[0] = k['version_major'] << 4 | k['version_minor']
    out[3] = k['line_buf_depth'] | k['bits_per_component'] << 4
    out[4] = (bpp16 >> 8 & 0x3) | k['vbr_enable'] << 2 | k['simple_422'] << 3 \
        | k['convert_rgb'] << 4 | k['block_pred_enable'] << 5
    out[5] = bpp16 & 0xff
    for off, name in ((6, 'picture_height'), (8, 'picture_width'), (10, 'slice_height'),
                      (12, 'slice_width')):
        v = k[name]
        out[off], out[off + 1] = v >> 8, v & 0xff
    return bytes(out)


def emit_header(on, dsc):
    records = on['records']
    packed_bytes = bytearray()
    for kind, val in records:
        if kind == 'w':
            packed_bytes.append(len(val))
            packed_bytes.extend(val)
        else:
            packed_bytes.append(0)
            packed_bytes.append(val >> 8)
            packed_bytes.append(val & 0xff)
    replay_end = on['replay_end']
    replay_bytes = 0
    for kind, val in records[:replay_end]:
        replay_bytes += 1 + (len(val) if kind == 'w' else 2)
    writes = sum(1 for r in records if r[0] == 'w')
    delays = len(records) - writes
    replay_writes = sum(1 for r in records[:replay_end] if r[0] == 'w')
    k = dsc['keys']
    hexlify = lambda seq, per=20: '\n'.join(
        '    ' + ', '.join(f'0x{v:02x}' for v in seq[i:i + per]) + ','
        for i in range(0, len(seq), per))
    thresh6 = [v >> 6 for v in dsc['buf_thresh']]
    lines = [
        '// Generated by tooling/panel/panel-tables.py header from data/panel (provenance: data/panel/README.md). Do not edit.',
        '// The NT36532 on-command records and the DSC PPS configuration of the BOE 35-02-0b panel: committed',
        '// hardware data (GPL sources, values only). DpuPanel.h replays the records at a wake;',
        '// DpuDsc.h packs the PPS from these constants and must produce kPps exactly.',
        '#pragma once',
        '#include <stdint.h>',
        'namespace pianodpu {',
        'namespace paneltables {',
        '',
        '// One on-command record: len 1..255 followed by that many DCS bytes (the first byte is the DCS command),',
        '// or len 0 followed by a delay in milliseconds, high byte first.',
        f'constexpr uint8_t kOnCommand[{len(packed_bytes)}] = {{',
        hexlify(packed_bytes),
        '};',
        f'constexpr unsigned kOnCommandRecords = {len(records)};',
        f'constexpr unsigned kOnCommandWrites = {writes};',
        f'constexpr unsigned kOnCommandDelays = {delays};',
        f'constexpr unsigned kOnCommandReplayBytes = {replay_bytes};',
        f'constexpr unsigned kOnCommandReplayWrites = {replay_writes};',
        '',
        '// The DSC configuration (data/panel/nt36532-dsc.tbl) the PPS is packed from.',
        f'constexpr uint8_t kDscVersionMajor = {k["version_major"]}, kDscVersionMinor = {k["version_minor"]};',
        f'constexpr uint16_t kDscSliceHeight = {k["slice_height"]}, kDscSliceWidth = {k["slice_width"]};',
        f'constexpr uint16_t kDscSliceCount = {k["slice_count"]}, kDscPictureWidth = {k["picture_width"]};',
        f'constexpr uint16_t kDscPictureHeight = {k["picture_height"]};',
        f'constexpr uint8_t kDscBpc = {k["bits_per_component"]};',
        f'constexpr uint16_t kDscBpp16 = {k["bits_per_pixel"] << 4};   // 8 bpp, 4 fractional bits',
        f'constexpr uint8_t kDscBlockPred = {k["block_pred_enable"]}, kDscConvertRgb = {k["convert_rgb"]};',
        f'constexpr uint8_t kDscVbr = {k["vbr_enable"]}, kDscSimple422 = {k["simple_422"]};',
        f'constexpr uint8_t kDscNative422 = {k["native_422"]}, kDscNative420 = {k["native_420"]};',
        f'constexpr uint8_t kDscLineBufDepth = {k["line_buf_depth"]};',
        f'constexpr uint16_t kDscRcModelSize = {k["rc_model_size"]}, kDscMuxWordSize = {k["mux_word_size"]};',
        f'constexpr uint16_t kDscInitialXmitDelay = {k["initial_xmit_delay"]}, kDscInitialOffset = {k["initial_offset"]};',
        f'constexpr uint8_t kDscFirstLineBpgOffset = {k["first_line_bpg_offset"]};',
        f'constexpr uint8_t kDscRange0MaxQp = {k["range0_max_qp"]};',
        f'constexpr uint8_t kDscFlatnessMinQp = {k["flatness_min_qp"]}, kDscFlatnessMaxQp = {k["flatness_max_qp"]};',
        f'constexpr uint8_t kDscQuantIncr0 = {k["rc_quant_incr_limit0"]}, kDscQuantIncr1 = {k["rc_quant_incr_limit1"]};',
        f'constexpr uint8_t kDscEdgeFactor = {k["rc_edge_factor"]};',
        f'constexpr uint8_t kDscTgtOffsetLow = {k["rc_tgt_offset_low"]}, kDscTgtOffsetHigh = {k["rc_tgt_offset_high"]};',
        '// The RC buffer thresholds as the PPS carries them (the spec values >> 6).',
        f'constexpr uint8_t kDscBufThresh[14] = {{{", ".join(str(v) for v in thresh6)}}};',
        f'constexpr uint8_t kDscRangeMinQp[15] = {{{", ".join(str(v) for v in dsc["min_qp"])}}};',
        f'constexpr uint8_t kDscRangeMaxQp[15] = {{{", ".join(str(v) for v in dsc["max_qp"])}}};',
        f'constexpr int8_t kDscRangeBpgOffset[15] = {{{", ".join(str(v) for v in dsc["bpg"])}}};',
        '',
        '// The packed PPS payload (the packed128 row): what the reference sends after display-on.',
        f'constexpr uint8_t kPps[128] = {{',
        hexlify(dsc['packed']),
        '};',
        '',
        f'constexpr char kPanelName[] = "{on["panel"]}";',
        f'constexpr char kPanelSource[] = "{on["source"][0]}";',
        f'constexpr char kPanelRates[] = "{on["rates"]}";',
        '',
        '}  // namespace paneltables',
        '}  // namespace pianodpu',
    ]
    return '\n'.join(lines) + '\n'


def counts_for_manifest(d, on, dsc):
    writes = sum(1 for r in on['records'] if r[0] == 'w')
    delays = len(on['records']) - writes
    replay_writes = sum(1 for r in on['records'][:on['replay_end']] if r[0] == 'w')
    dsc_scalars = len(dsc['keys'])
    return {
        ON_COMMAND: f'writes:{writes} delays:{delays} replay_writes:{replay_writes}',
        DSC: f'dsc:{dsc_scalars} buf_thresh:{len(dsc["buf_thresh"])} ranges:{len(dsc["min_qp"])} packed128:{len(dsc["packed"])}',
    }


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def cmd_check(d):
    manifest = d / 'MANIFEST'
    if not manifest.is_file():
        raise Bad(f'{manifest}: missing')
    man = parse_manifest(d)
    for name in (ON_COMMAND, DSC):
        path = d / name
        if not path.is_file():
            raise Bad(f'{name}: missing')
        digest = sha256(path)
        row = man.get(name)
        if row is None:
            raise Bad(f'{manifest}: no row for {name}')
        if row.split()[0] != digest:
            raise Bad(f'{name}: does not match its MANIFEST hash {digest}')
    on = parse_on_command((d / ON_COMMAND).read_text())
    dsc = parse_dsc((d / DSC).read_text())
    check_consistency(on, dsc)
    if dsc['packed'] and spec_bytes(dsc)[:14] != bytes(dsc['packed'][:14]):
        raise Bad(f'{DSC}: the packed bytes disagree with the scalar configuration')
    print(f'{d}: panel tables check out ({man.get(ON_COMMAND, "")} / {man.get(DSC, "")})')


def parse_manifest(d):
    man = {}
    for line in (d / 'MANIFEST').read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        parts = line.split()
        if len(parts) < 2:
            raise Bad(f'{d / "MANIFEST"}: bad line: {line}')
        man[parts[0]] = ' '.join(parts[1:])
    return man


def cmd_manifest(d):
    on = parse_on_command((d / ON_COMMAND).read_text())
    dsc = parse_dsc((d / DSC).read_text())
    counts = counts_for_manifest(d, on, dsc)
    lines = ['# The panel tables, their SHA-256 and every section\'s record count.',
             '# Regenerate with tooling/panel/panel-tables.py manifest data/panel after a deliberate extraction.']
    for name in (ON_COMMAND, DSC):
        lines.append(f'{name} {sha256(d / name)} {counts[name]}')
    print('\n'.join(lines))
    (d / 'MANIFEST').write_text('\n'.join(lines) + '\n')


def cmd_header(d, out):
    on = parse_on_command((d / ON_COMMAND).read_text())
    dsc = parse_dsc((d / DSC).read_text())
    check_consistency(on, dsc)
    if not dsc['packed']:
        raise Bad(f'{DSC}: no packed128 row')
    Path(out).write_text(emit_header(on, dsc))


def cmd_self_test():
    on_text = """
panel TEST-PANEL
source somewhere/test.c 00
rates 120 b2=11 b3=22 (B2 first)
W ff 27
W 3b 03 6a 44 04 04 00
W b2 11
W b3 22
W 11
D 120
W 29
"""
    dsc_text = """
dsc
version_major 1
version_minor 1
slice_height 24
slice_width 800
slice_count 2
picture_width 3200
picture_height 2136
bits_per_component 10
bits_per_pixel 8
block_pred_enable 1
convert_rgb 1
vbr_enable 0
simple_422 0
native_422 0
native_420 0
line_buf_depth 11
rc_model_size 8192
mux_word_size 48
initial_xmit_delay 512
initial_offset 6144
first_line_bpg_offset 13
range0_max_qp 8
flatness_min_qp 7
flatness_max_qp 16
rc_quant_incr_limit0 15
rc_quant_incr_limit1 15
rc_edge_factor 6
rc_tgt_offset_low 3
rc_tgt_offset_high 3
buf_thresh 896 1792 2688 3584 4480 5376 6272 6720 7168 7616 7744 7872 8000 8064
range_min_qp 0 4 5 5 7 7 7 7 7 7 9 9 9 11 17
range_max_qp 8 8 9 10 11 11 11 12 13 14 15 16 17 17 19
range_bpg_offset 2 0 0 -2 -4 -6 -8 -8 -8 -10 -10 -12 -12 -12 -12
"""
    dsc = parse_dsc(dsc_text)
    spec = spec_bytes(dsc)
    assert spec[:2] == b'\x11\x00' and spec[3] == 0xab and spec[4] == 0x30 and spec[5] == 0x80
    full = parse_dsc(dsc_text + 'packed128 ' + ' '.join(f'{b:02x}' for b in spec))
    on = parse_on_command(on_text)
    check_consistency(on, full)
    assert [r for r in on['records'][:on['replay_end']] if r[0] == 'w'][-1][1][0] == 0xb3
    header = emit_header(on, full)
    replay = sum((1 + len(v)) if k == 'w' else 3 for k, v in on['records'][:on['replay_end']])
    assert f'kOnCommandReplayBytes = {replay}' in header
    assert 'kDscFirstLineBpgOffset = 13' in header and 'kPps[128]' in header
    for bad, why in (("W 22\nW 11\nD 60\nW 29\n", "delay"),
                     ("W ff 01\nW 11\nW 29\n", "no delay after 0x11"),
                     ("W ff 01\nD 120\nW 29\n", "no 0x11")):
        text = on_text.replace('W ff 27\nW 3b 03 6a 44 04 04 00\nW b2 11\nW b3 22\nW 11\nD 120\nW 29', bad)
        try:
            parse_on_command(text)
        except Bad:
            pass
        else:
            raise Bad(f'self-test: accepted a broken table ({why})')
    print('panel-tables self-test: ok')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--self-test', action='store_true')
    ap.add_argument('command', nargs='?', choices=('header', 'check', 'manifest'))
    ap.add_argument('dir', nargs='?')
    ap.add_argument('out', nargs='?')
    args = ap.parse_args()
    if args.self_test:
        cmd_self_test()
        return
    if not args.command or not args.dir:
        ap.error('need a command and the data directory')
    d = Path(args.dir)
    if args.command == 'header':
        if not args.out:
            ap.error('header needs an output path')
        cmd_header(d, args.out)
    elif args.command == 'check':
        cmd_check(d)
    else:
        cmd_manifest(d)


if __name__ == '__main__':
    main()
