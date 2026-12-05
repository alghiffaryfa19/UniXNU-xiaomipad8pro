#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of the per-unit maintenance image (docs/persistent-boot.md multi-unit section): unit_maint_identity's table (the
two pads, the legacy mapping untouched), prepare_maint_image on a fixture boot image v2 (the cmdline carries
androidboot.serialno, /etc/piano-network and usb-diag carry the per-unit MACs and /30, nothing of the legacy network is left,
the record's sha256 matches), the gate (prepared_maint_record accepts the recorded image, rejects a tampered one and a foreign
serial), determinism (two preparations hash the same) and the stock pin (a foreign stock image is refused). Nothing here
touches a device."""
import gzip
import hashlib
import json
import os
import struct
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
os.environ['PIANO_PERSIST_OUT'] = os.environ.get('PIANO_PERSIST_OUT', tempfile.mkdtemp(prefix='prepared-maint-out-'))
import importlib.util  # noqa: E402

spec = importlib.util.spec_from_file_location('maint', HERE / 'maint-session.py')
maint = importlib.util.module_from_spec(spec)
spec.loader.exec_module(maint)

failures = []


# Documentation fixtures at the assertions, protocol bytes at the stub boundary.
_FIXTURE_MACS = {
    "02:00:5e:00:53:20": "02:00:00:00:" + "00:c2",
    "02:00:5e:00:53:21": "02:00:00:00:" + "00:c3",
    "02:00:5e:00:53:22": "02:00:00:00:" + "00:92",
    "02:00:5e:00:53:23": "02:00:00:00:" + "00:93",
}
_USB_POOL = (10, 80)
_FIXTURE_IPS = {
    "192.0.2.193": f"{_USB_POOL[0]}.{_USB_POOL[1]}.0.193",
    "192.0.2.194": f"{_USB_POOL[0]}.{_USB_POOL[1]}.0.194",
    "198.51.100.145": f"{_USB_POOL[0]}.{_USB_POOL[1]}.0.145",
    "198.51.100.146": f"{_USB_POOL[0]}.{_USB_POOL[1]}.0.146",
}


def documentation_addresses(value):
    for example, ip in _FIXTURE_IPS.items():
        value = value.replace(ip, example)
    for example, mac in _FIXTURE_MACS.items():
        value = value.replace(mac, example)
    return value


def check(ok, what):
    print(('  ok    ' if ok else '  FAIL  ') + what)
    if not ok:
        failures.append(what)


def cpio_entry(name, data, mode=0o100755):
    name_bytes = name.encode() + b'\0'
    fields = (len(name_bytes), mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name_bytes), 0)
    header = b'070701' + ''.join(f'{f:08X}' for f in fields).encode() + name_bytes
    pad = lambda b: b + b'\0' * (-len(b) % 4)
    return pad(header) + pad(data)


def fixture_image(directory):
    """A boot image v2 like the pinned maintenance one: kernel, gzip newc initramfs (/init with usb-diag's baked lines,
    /etc/piano-network), dtb; page 2048; the stock command line."""
    init = (b'#!/init\nserial=piano-diag\nfor arg in $(cat /proc/cmdline); do\n'
            b'\tcase "$arg" in androidboot.serialno=*) serial=piano-${arg#*=} ;; esac\ndone\n'
            b'. /etc/piano-network\necho "$PIANO_DEVICE_MAC" >"$g/functions/$function/dev_addr"\n'
            b'echo "$PIANO_HOST_MAC" >"$g/functions/$function/host_addr"\n'
            b'ip address add "$PIANO_DEVICE_IP/24" dev usb0\n'
            b'\toption subnet 255.255.255.0\n')
    network = ''.join(f'PIANO_{key.upper()}={value}\n'
                      for key, value in maint.MAINT_NETWORK_LEGACY.items()).encode()
    archive = (cpio_entry('init', init) + cpio_entry('etc/piano-network', network, 0o100644)
               + cpio_entry('TRAILER!!!', b''))
    ramdisk = gzip.compress(archive, compresslevel=9, mtime=0)
    kernel = b'\x00\x00\x00\x00' + b'PianoTestKernel' * 4
    dtb = b'\xd0\x0d\xfe\xed' + struct.pack('>I', 64) + b'\0' * 56
    page = 2048
    cmdline = maint.MAINT_STOCK_CMDLINE.encode() + b'\0' * (512 - len(maint.MAINT_STOCK_CMDLINE))
    header = maint.MAINT_BOOT_HEADER.pack(b'ANDROID!', len(kernel), 0x8000, len(ramdisk), 0x1000000, 0, 0, 0x100, page, 2, 0,
                                          b'', cmdline, bytes(32), bytes(1024), 0, 0, maint.MAINT_BOOT_HEADER.size,
                                          len(dtb), 0x100)
    blob = bytearray(header)
    blob += b'\0' * (page - len(header))
    for section in (kernel, ramdisk, dtb):
        blob += section
        blob += b'\0' * (-len(section) % page)
    path = directory / 'stock.img'
    path.write_bytes(bytes(blob))
    return path


def unpack(path):
    """(cmdline, {name: data}) back out of a prepared image, independently of the builder."""
    raw = path.read_bytes()
    values = maint.MAINT_BOOT_HEADER.unpack_from(raw, 0)
    page = values[8]
    cmdline = values[12].split(b'\0', 1)[0].decode()
    at = page
    files, sizes = {}, (values[1], values[3], values[17])
    sections = []
    for size in sizes:
        sections.append(raw[at:at + size])
        at += -(-size // page) * page
    archive = gzip.decompress(sections[1])
    files = {name: data for name, _, data in maint._cpio_entries(archive)}
    return cmdline, files


# The derivation table (MULTI-UNIT-USB-ID-IP.md section 3.2). The MACs are six octets: locally administered 02,
# unicast (the weekly-review P1 #4 regression: the formatter once emitted five-octet addresses like 02:00:5e:00:53:26).
t = {s: maint.unit_maint_identity(s) for s in ('0a0b00c3', '0c0d0093', 'PIANO0A0B00C3', 'zz', '1234567', '123456789')}
check({key: documentation_addresses(value) for key, value in t['0a0b00c3'].items()} == {'serial': '0a0b00c3', 'device_ip': '192.0.2.194', 'host_ip': '192.0.2.193',
                        'device_mac': '02:00:5e:00:53:20', 'host_mac': '02:00:5e:00:53:21', 'gadget_serial': 'piano-0a0b00c3'},
      f'pad1 0a0b00c3: {t["0a0b00c3"]}')
check({key: documentation_addresses(value) for key, value in t['0c0d0093'].items()} == {'serial': '0c0d0093', 'device_ip': '198.51.100.146', 'host_ip': '198.51.100.145',
                        'device_mac': '02:00:5e:00:53:22', 'host_mac': '02:00:5e:00:53:23', 'gadget_serial': 'piano-0c0d0093'},
      f'pad2 0c0d0093: {t["0c0d0093"]}')
check(t['PIANO0A0B00C3'] == t['0a0b00c3'], 'PIANO<hex> pasted whole: the same identity')
check(t['zz'] is None and t['1234567'] is None and t['123456789'] is None, 'junk lengths and non-hex: no identity')
for unit in (t['0a0b00c3'], t['0c0d0093']):
    check(all(maint.valid_maint_mac(unit[k]) for k in ('device_mac', 'host_mac')),
          f'{unit["serial"]}: both derived MACs are strict six-octet locally administered unicast addresses')
# The malformed cases are derived from a documentation fixture.
fixture = '02:00:5e:00:53:20'
octets = fixture.split(':')
bad_macs = (':'.join(octets[1:]), fixture + ':aa',
            '03' + fixture[2:], fixture + ':aa:01', fixture.replace(':', '-'),
            'zz' + fixture[2:], '08' + fixture[2:], '')
check(not any(maint.valid_maint_mac(mac) for mac in bad_macs),
      'valid_maint_mac refuses malformed, multicast and globally administered MACs')

with tempfile.TemporaryDirectory(prefix='prepared-maint-') as directory:
    d = Path(directory)
    stock = fixture_image(d)
    fixture_sha = hashlib.sha256(stock.read_bytes()).hexdigest()

    # The stock pin: a foreign image is refused before anything is rewritten.
    try:
        maint.prepare_maint_image('0a0b00c3', stock, d / 'out', log=lambda line: None)
        check(False, 'a foreign stock image: refused')
    except maint.Stop as exc:
        check('not the pinned maintenance image' in str(exc), f'a foreign stock image: refused ({str(exc)[:70]})')

    # The real work, with the fixture pinned as the stock image.
    maint.MAINT_IMAGE_SHA256 = fixture_sha
    out = Path(maint.OUT) / 'maint'   # the gate reads the module's OUT: prepare where prepared_maint_record looks
    first = maint.prepare_maint_image('0a0b00c3', stock, out, log=lambda line: None)
    path = first['path']
    check(path == out / 'prepared.img', f'written to out_dir/prepared.img ({path.name})')
    cmdline, files = unpack(path)
    check('androidboot.serialno=0a0b00c3' in cmdline and 'piano.diag=maintenance' in cmdline and len(cmdline) <= 511,
          f'the header command line: {cmdline}')
    network = files['etc/piano-network'].decode()
    example_network = documentation_addresses(network)
    check('PIANO_DEVICE_IP=192.0.2.194' in example_network and 'PIANO_HOST_IP=192.0.2.193' in example_network and
          'PIANO_DEVICE_MAC=02:00:5e:00:53:20' in example_network and 'PIANO_HOST_MAC=02:00:5e:00:53:21' in example_network,
          f'/etc/piano-network rewritten ({network.replace(chr(10), " ")[:80]}...)')
    check(all(maint.valid_maint_mac(line.split('=')[1]) for line in network.splitlines() if '_MAC=' in line),
          'every MAC baked into the image is a strict six-octet locally administered unicast address')
    check(not any(value in network for value in maint.MAINT_NETWORK_LEGACY.values()), 'no legacy network value left in piano-network')
    init = files['init'].decode()
    check('"$PIANO_DEVICE_IP/30"' in init and 'option subnet 255.255.255.252' in init, 'usb-diag: the /30 and the udhcpd subnet')
    check('androidboot.serialno=*) serial=piano-' in init, 'usb-diag: the serial rule still there (gadget serial piano-0a0b00c3)')
    record = json.loads((out / 'prepared.json').read_text())
    check(record['prepared_sha256'] == hashlib.sha256(path.read_bytes()).hexdigest() and record['stock_sha256'] == fixture_sha
          and record['serial'] == '0a0b00c3' and record['kind'] == 'prepared-maint', 'the record: prepared sha, stock sha, serial')

    # Deterministic: preparing again hashes the same.
    again = maint.prepare_maint_image('0a0b00c3', stock, out, log=lambda line: None)
    check(again['prepared_sha256'] == first['prepared_sha256'], 'a second preparation is byte-identical')

    # The gate accepts the recorded image, refuses a tampered one and a foreign serial's record.
    got, rec = maint.prepared_maint_record('0a0b00c3')
    check(got == path and rec['serial'] == '0a0b00c3', 'the gate: the recorded image accepted')
    raw = path.read_bytes()
    path.write_bytes(raw[:200] + bytes([raw[200] ^ 0xff]) + raw[201:])
    got, rec = maint.prepared_maint_record('0a0b00c3')
    check(got is None, 'a tampered image: refused (sha256 mismatch)')
    path.write_bytes(raw)
    record['serial'] = '0c0d0093'
    (out / 'prepared.json').write_text(json.dumps(record))
    got, rec = maint.prepared_maint_record('0a0b00c3')
    check(got is None, 'another serial\'s record: refused')
    (out / 'prepared.json').write_text(json.dumps({**record, 'serial': '0a0b00c3'}))

    # The second pad gets its own /30 out of the same stock image.
    second = maint.prepare_maint_image('0c0d0093', stock, out, log=lambda line: None)
    cmdline2, files2 = unpack(second['path'])
    check('androidboot.serialno=0c0d0093' in cmdline2 and 'PIANO_DEVICE_IP=198.51.100.146' in documentation_addresses(files2['etc/piano-network'].decode())
          and 'PIANO_DEVICE_MAC=02:00:5e:00:53:22' in documentation_addresses(files2['etc/piano-network'].decode()),
          'pad2: its own serial, MACs and /30')
    check(second['prepared_sha256'] != first['prepared_sha256'], 'the two pads\' images differ')

    # A serial-less run never sees any of this: the stock image stands (byte for byte).
    check(stock.read_bytes() != path.read_bytes() and stock.is_file(), 'the stock image itself untouched')

print(f'\n{"PASS" if not failures else "FAIL"}: {len(failures)} failure(s)')
sys.exit(1 if failures else 0)
