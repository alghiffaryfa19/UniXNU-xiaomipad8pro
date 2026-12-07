#!/usr/bin/env python3
"""The Mac's end of PianoDwc3 (docs/drivers/usb-device-debug.md): the piano's USB serial ports, interactive or captured.

  usb-console.py                 wait for the tablet, open port 0 (kernel console + monitor), type commands; Ctrl-] quits
  usb-console.py --port 1        the user pipe (/dev/pianousb on the tablet: pianousb-shell, log stream)
  usb-console.py --capture 300   no keyboard: save what arrives for 300 s (reconnects across reboots), then exit
  usb-console.py --list          what is attached (also the Mac's network interface(s) of piano-usb-net=1)
  usb-console.py --send 'usb'    send one monitor command after opening (repeatable), e.g. with --capture
  usb-console.py --serial HEX    which tablet, when two are plugged in at once (their gadget serial is "PIANO<HEX>",
                                 PianoDwc3's per-unit identity); one tablet attached: not needed. "PIANODBG" is the legacy
                                 serial of a kernel without the per-unit identity (the VM, an older ADT).

Every byte received is also written to logs/usb-console/<time>-port<N>.txt (gitignored), and every complete line once more to
<time>-port<N>.times.txt behind the Mac's clock when it arrived (UTC seconds, 3 decimals, a tab): the reference for the PMIC
RTC's offset (tooling/native/rtc-offset.py, docs/drivers/rtc.md). Only the Python standard library;
no root needed (the cu.* nodes are world-accessible). The device is found by its USB product string ("piano macOS debug",
via ioreg) and the interface names "piano kernel console" / "piano user pipe"; --device overrides. Two gadgets with the same
product string need --serial: the choice is by the gadget's USB serial string (case-insensitive); more than one attached
without --serial is refused with their list instead of silently taking one.
"""
import argparse
import datetime
import fcntl
import os
import plistlib
import select
import struct
import subprocess
import sys
import termios
import time
import tty
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
PRODUCT = 'piano macOS debug'
INTERFACES = {0: 'piano kernel console', 1: 'piano user pipe', 2: 'piano input'}   # 2: piano-usb-hid=1 (tooling/native/piano-input.py)
# piano-usb-net=1: the MAC of the Mac's end of the CDC-NCM link (the function's iMACAddress, package/PianoDwc3/UsbDescriptors.h).
# Legacy: the shared 02:50:49:41:4e:03, the tablet's end 02:50:49:41:4e:02. Per unit: 02:50:49:41:<b2>:<b3|1> derived from the
# unit's hardware serial, with this link's own /30 from the USB debug address pool (the Mac .1, the tablet .2) — docs/drivers/usb-device-debug.md.
HOST_MAC = '02:50:49:41:4e:03'
NET_MAC_PREFIX = '02:50:49:41:'
TIOCMBIS = getattr(termios, 'TIOCMBIS', 0x8004746c)
TIOCM_DTR = getattr(termios, 'TIOCM_DTR', 0x2)
TIOCM_RTS = getattr(termios, 'TIOCM_RTS', 0x4)


def walk(node, parents=()):
    yield node, parents
    for child in node.get('IORegistryEntryChildren', []):
        yield from walk(child, parents + (node,))


def gadget_serial(node):
    """The gadget's USB serial string ("PIANODBG" or "PIANO<8 hex>"), or ''."""
    return node.get('kUSBSerialNumberString', node.get('USB Serial Number', '')) or ''


def serial_matches(node, serial):
    """The --serial choice: a per-unit gadget answers to its "PIANO<HEX>", the legacy one to "PIANODBG" (case-insensitive)."""
    want = serial.upper()
    got = gadget_serial(node).upper()
    if want == 'PIANODBG' or want == 'DBG':
        return got == 'PIANODBG'
    if want.startswith('PIANO'):
        return got == want
    return got == 'PIANO' + want


def select_gadget(gadgets, serial):
    """The gadget to talk to (argparse-style (gadget, message, exit_code): a message means the choice cannot be made)."""
    if serial:
        hits = [g for g in gadgets if serial_matches(g, serial)]
        if not hits:
            return None, f'no gadget with serial {serial} (attached: ' + (', '.join(gadget_serial(g) or '<none>' for g in gadgets) or 'none') + ')', 1
        if len(hits) > 1:
            return None, f'{len(hits)} gadgets match serial {serial}: attach one or use --device', 2
        return hits[0], None, 0
    if not gadgets:
        return None, None, 0   # nothing attached: the caller waits (as always)
    if len(gadgets) == 1:
        return gadgets[0], None, 0
    return None, 'pianos attached: ' + (', '.join(gadget_serial(g) or '<none>' for g in gadgets) or 'none') + \
        '; name one with --serial <hex>', 2


def ports_of(gadget):
    """{port: /dev/cu.*} of one gadget, from its IOService subtree."""
    found, nodes = {}, []
    for node, parents in walk(gadget):
        callout = node.get('IOCalloutDevice')
        if not callout:
            continue
        nodes.append(callout)
        names = [p.get('kUSBString', p.get('IORegistryEntryName', '')) for p in parents + (node,)]
        for port, name in INTERFACES.items():
            if name in names:
                found[port] = callout
    if not found and nodes:   # interface names not visible: the order of the nodes
        found = dict(enumerate(sorted(nodes)))
    return found


def find_gadgets():
    """Every attached IOUSBHostDevice with the piano product string (the gadget may sit behind hubs)."""
    try:
        out = subprocess.run(['ioreg', '-a', '-l', '-r', '-c', 'IOUSBHostDevice'], capture_output=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return []
    if not out.strip():
        return []
    return [node for root in plistlib.loads(out) for node, _ in walk(root)
            if node.get('IOObjectClass') == 'IOUSBHostDevice' and node.get('kUSBProductString', node.get('USB Product Name')) == PRODUCT]


def find_ports(serial=None):
    """{port: /dev/cu.*} of the attached piano gadget, from the IOService plane (ioreg -a); None when the choice needs --serial."""
    gadgets = find_gadgets()
    gadget, message, code = select_gadget(gadgets, serial)
    if message:
        print(f'[usb-console] {message}', file=sys.stderr)
        sys.exit(code)
    return ports_of(gadget) if gadget else {}


def describe_gadgets():
    """What macOS made of the gadget: one line per IOUSBHostDevice "piano macOS debug" (serial, configuration, drivers, interfaces)."""
    try:
        out = subprocess.run(['ioreg', '-a', '-l', '-r', '-c', 'IOUSBHostDevice'], capture_output=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return []
    lines = []
    for root in (plistlib.loads(out) if out.strip() else []):
        for node, _ in walk(root):
            if node.get('IOObjectClass') != 'IOUSBHostDevice' or node.get('kUSBProductString', node.get('USB Product Name')) != PRODUCT:
                continue
            kids = node.get('IORegistryEntryChildren', [])
            drivers = sorted({k.get('IOObjectClass', '?') for k in kids if k.get('IOObjectClass') != 'IOUSBHostInterface'})
            interfaces = [k.get('kUSBString', '-') + '/' + ','.join(sorted({c.get('IOObjectClass', '?') for c in k.get('IORegistryEntryChildren', [])}) or 'no driver')
                          for k in kids if k.get('IOObjectClass') == 'IOUSBHostInterface']
            lines.append(f'gadget {node.get("idVendor", 0):04x}:{node.get("idProduct", 0):04x} at {node.get("locationID", 0):#x}, serial '
                         f'{gadget_serial(node) or "none"}, speed '
                         f'{node.get("USBSpeed", node.get("Device Speed", "?"))}, configuration '
                         f'{node.get("kUSBCurrentConfiguration", "none")}; drivers {drivers or "none"}; interfaces {interfaces or "none"}')
    return lines


def parse_ifconfig(text, mac=HOST_MAC):
    """(name, status, [inet ...]) of the interface with this MAC in `ifconfig -a` output, or None."""
    blocks, name = {}, None
    for line in text.splitlines():
        if line and not line[0].isspace():
            name = line.split(':', 1)[0]
            blocks[name] = []
        elif name:
            blocks[name].append(line.strip())
    for name, lines in blocks.items():
        if f'ether {mac}' in lines:
            status = next((entry.split(':', 1)[1].strip() for entry in lines if entry.startswith('status:')), '?')
            return name, status, [entry.split()[1] for entry in lines if entry.startswith('inet ')]
    return None


def find_network():
    """The Mac's network interface of the gadget (piano-usb-net=1), from ifconfig (no root needed)."""
    try:
        return parse_ifconfig(subprocess.run(['ifconfig', '-a'], capture_output=True, text=True, check=True).stdout)
    except (OSError, subprocess.CalledProcessError):
        return None


def find_networks(text=None):
    """Every Mac interface of the 02:50:49:41: family (legacy 02:50:49:41:4e:03, per-unit 02:50:49:41:<b2>:<b3|1>): (name, mac,
    status, [inet ...]). One, with the legacy MAC: exactly what find_network returns."""
    if text is None:
        try:
            text = subprocess.run(['ifconfig', '-a'], capture_output=True, text=True, check=True).stdout
        except (OSError, subprocess.CalledProcessError):
            return []
    blocks, name = {}, None
    for line in text.splitlines():
        if line and not line[0].isspace():
            name = line.split(':', 1)[0]
            blocks[name] = []
        elif name:
            blocks[name].append(line.strip())
    found = []
    for name, lines in blocks.items():
        mac = next((entry.split()[1] for entry in lines if entry.startswith('ether ') and entry.startswith(f'ether {NET_MAC_PREFIX}')), None)
        if not mac:
            continue
        status = next((entry.split(':', 1)[1].strip() for entry in lines if entry.startswith('status:')), '?')
        found.append((name, mac, status, [entry.split()[1] for entry in lines if entry.startswith('inet ')]))
    return found


def open_port(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    tty.setraw(fd, termios.TCSANOW)   # the TCSAFLUSH default would discard the burst the tablet starts when open() raises DTR
    attrs = termios.tcgetattr(fd)
    attrs[2] |= termios.CLOCAL | termios.CREAD
    attrs[2] &= ~getattr(termios, 'CRTSCTS', 0)
    attrs[4] = attrs[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    try:
        fcntl.ioctl(fd, TIOCMBIS, struct.pack('I', TIOCM_DTR | TIOCM_RTS))   # DTR: PianoDwc3 starts streaming
    except OSError:
        pass   # a tty without modem lines (a pty in tests); macOS raises DTR on open anyway
    return fd


class Stamper:
    """Complete lines, each behind the Mac's time (time.time(), UTC seconds) at which the chunk that ended it arrived."""

    def __init__(self, out):
        self.out, self.partial = out, b''

    def feed(self, data, now):
        lines = (self.partial + data).split(b'\n')
        self.partial = lines.pop()
        for line in lines:
            text = line.rstrip(b'\r').decode('utf-8', 'replace')
            self.out.write(f'{now:.3f}\t{text}\n')


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('--port', type=int, default=0, choices=(0, 1, 2))
    a.add_argument('--serial', help='which tablet, when two are attached at once (the gadget serial "PIANO<HEX>", or "PIANODBG" '
                                    'for a legacy kernel); one tablet: not needed')
    a.add_argument('--device', help='a /dev/cu.* node instead of the ioreg lookup')
    a.add_argument('--capture', type=float, metavar='SECONDS', help='save for this long, no keyboard')
    a.add_argument('--send', action='append', default=[], help='a line to send once the port is open')
    a.add_argument('--list', action='store_true')
    a.add_argument('--log-dir', type=Path, default=REPO / 'logs/usb-console')
    args = a.parse_args()
    if args.list:
        ports = find_ports(args.serial)
        print('\n'.join(describe_gadgets()) or 'no piano gadget in the USB tree')
        print('\n'.join(f'port {p}: {d}' for p, d in sorted(ports.items())) or 'no serial ports of the gadget')
        others = sorted(str(p) for p in Path('/dev').glob('cu.usbmodem*'))
        if others:
            print('all /dev/cu.usbmodem*:', ' '.join(others))
        nets = find_networks()
        if len(nets) == 1 and nets[0][1] == HOST_MAC:
            print(f'network: {nets[0][0]} (MAC {HOST_MAC}), status {nets[0][2]}, inet {" ".join(nets[0][3]) or "none"}')
        elif nets:
            for name, mac, status, inets in nets:
                print(f'network: {name} (MAC {mac}), status {status}, inet {" ".join(inets) or "none"}')
        else:
            print(f'network: no interface with MAC {NET_MAC_PREFIX}... (piano-usb-net=1 on the tablet, and the Mac allowed the accessory?)')
        return 0
    args.log_dir.mkdir(parents=True, exist_ok=True)
    stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    log_path = args.log_dir / f'{stamp}-port{args.port}.txt'
    log = open(log_path, 'ab', buffering=0)
    times = Stamper(open(log_path.with_suffix('.times.txt'), 'a', buffering=1))
    interactive = args.capture is None and sys.stdin.isatty()
    deadline = time.monotonic() + args.capture if args.capture is not None else None
    print(f'[usb-console] port {args.port}, log {log_path}' + ('; Ctrl-] quits' if interactive else ''), file=sys.stderr)
    saved = termios.tcgetattr(sys.stdin) if interactive else None
    try:
        if interactive:
            tty.setcbreak(sys.stdin.fileno())
            attrs = termios.tcgetattr(sys.stdin)
            attrs[3] &= ~(termios.ISIG | termios.ECHO)
            termios.tcsetattr(sys.stdin, termios.TCSANOW, attrs)
        waiting = False
        while deadline is None or time.monotonic() < deadline:
            path = args.device or find_ports(args.serial).get(args.port)
            if not path or not os.path.exists(path):
                if not waiting:
                    print('[usb-console] waiting for the tablet ...', file=sys.stderr)
                    waiting = True
                time.sleep(0.5)
                continue
            waiting = False
            try:
                fd = open_port(path)
            except OSError as e:
                print(f'[usb-console] {path}: {e}', file=sys.stderr)
                time.sleep(1)
                continue
            print(f'[usb-console] connected: {path}', file=sys.stderr)
            for line in args.send:
                os.write(fd, line.encode() + b'\r')
            try:
                while deadline is None or time.monotonic() < deadline:
                    fds = [fd] + ([sys.stdin] if interactive else [])
                    ready, _, _ = select.select(fds, [], [], 0.5)
                    if fd in ready:
                        data = os.read(fd, 65536)
                        if not data:
                            raise OSError('end of file')
                        log.write(data)
                        times.feed(data, time.time())
                        sys.stdout.buffer.write(data)
                        sys.stdout.buffer.flush()
                    if interactive and sys.stdin in ready:
                        key = os.read(sys.stdin.fileno(), 1024)
                        if b'\x1d' in key:
                            return 0
                        os.write(fd, key.replace(b'\n', b'\r'))
            except OSError as e:
                print(f'\n[usb-console] disconnected ({e}); waiting again', file=sys.stderr)
            finally:
                os.close(fd)
        return 0
    finally:
        if saved is not None:
            termios.tcsetattr(sys.stdin, termios.TCSADRAIN, saved)
        log.close()
        times.out.close()


if __name__ == '__main__':
    sys.exit(main())
