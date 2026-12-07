#!/usr/bin/env python3
"""The piano ADT for the k27 kernel collection, made by UniXNU's own generator (scripts/unixnu/devicetree.py generate):
hardware from dts/piano.dts (+ UniXNU-sm8750-common's sm8750.dtsi), identity from configs/k27-adt.toml instead of the
macos-27.3 profile, the rest of board.toml as it is. The generator cannot express two of the piano nodes, added here
(adt_deltas): the /arm-io children below, and the root /pram, the panic region XNU's check_for_panic_log reads with
configs/k27-adt.toml's /chosen embedded-panic-log-size (0xbffe00000 + 1 MiB, the top of the DRAM run, outside every
RAM window).

  make-piano-adt.py OUTPUT.adt --unique-chip-id HEX [--data] [--trust] [--addon] [--dtb-out FILE] [--psci-method smc|hvc] [--no-gop-display]
                    [--ram 8g|12g|16g] [--bt-address-file FILE | --no-bt-address] [--hw-serial HEX]
                    [--wifi-address-file FILE | --no-wifi-address]

--ram: the RAM SKU of the unit (tooling/adt/ram_profiles.py, the table every number comes from; default 16g, else env PIANO_RAM_PROFILE).
  16g is dts/piano.dts's own geometry (13 GiB run, window 13308 MiB, /pram 0xbffe00000) and the bytes are exactly the ones built
  without the flag. 12g and 8g (never verified on a real unit) rewrite the compiled dtb's /memory reg to the SKU's run
  0x8c0000000..DDR top by fdtput (the DTS file stays the 16 GB unit's: audit-ram16g-owners.py's digest of it stays valid), set
  payload.dram_size to the same run, the window request to the table's (run less 4 MiB) and /pram to the run top less 2 MiB;
  --ram-window still wins for the request. The DDR top is the unit's own: `ram_profiles.py --dt-reg` on Android without root.

--data / --trust: the payload carries a Data seed / trust cache (their /chosen/memory-map slots).
--addon: the payload carries Payloads/kernel.macho.gpuaddon (the /chosen/memory-map GpuAddon slot DarwinBoot fills): a RAM test image
  with the sensor pack (PIANO_SENSOR_PACK, docs/drivers/sensors.md section 5b). DarwinBoot refuses a slot without the file and a file
  without the slot, so an ADT with it is never the installed system's (build-esp.py refuses it).
--psci-method: override /psci method (default: the DTS's, "smc"; "hvc" only for a test inside the VM).
The [arm-io.*] nodes of configs/k27-gop-display.toml go under /arm-io: /arm-io/gop-display, the display nub of NativeGopDisplay on
  the boot framebuffer (docs/drivers/native-gop-display.md). --no-gop-display leaves them out (the ADT without a display).
--wifi-address-file FILE: the unit's own Wi-Fi address (one line, six hex pairs separated by colons), private: by default
  private/wifi-address when that file exists (never committed), --no-wifi-address the identity table's value. It replaces
  /chosen mac-address-wifi0, which en0 takes (PianoUnitMac.h: PianoNullEthernet and the Wi-Fi station). Without it the table's
  retired shared constant stays and the kexts make an address from piano-hw-serial instead; two units must never share one
  (docs/drivers/wifi.md "The station's address is the unit's"). A built ADT is edited by tooling/adt/set-wifi-address.py.
--bt-address-file FILE: the unit's Bluetooth address (one line, six hex pairs separated by colons, most significant first), private:
  by default private/bluetooth-address when that file exists (never committed: .gitignore), --no-bt-address none. It goes into
  /arm-io/piano-bt as the six-byte property bt-address, which PianoBluetooth's level 4 writes to the controller
  (docs/drivers/bluetooth.md section 8.3). No driver matches that node; the value is never printed.
--hw-serial HEX: the unit's 8-hex ABL fastboot serial (androidboot.serialno, per-unit PIANO_SERIAL), as ADT /chosen
  piano-hw-serial (default env PIANO_HW_SERIAL; absent or empty: no property, PianoDwc3 keeps its legacy shared identity). PianoDwc3
  derives the gadget's USB serial "PIANO<serial>", the per-unit NCM MACs and (with the host tools) the /30 IPv4 from it
  (docs/drivers/usb-device-debug.md multi-unit section).
Environment: UNIXNU_RESEARCH (default ~/Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research).
"""
import argparse
import contextlib
import os
import struct
import subprocess
import sys
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib
    # UniXNU's generator imports tomllib from its config module.
    sys.modules['tomllib'] = tomllib

DEVICE = Path(__file__).resolve().parents[2]
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))
sys.path.insert(0, str(RESEARCH / 'UniXNU/scripts'))
from unixnu.config import load_toml  # noqa: E402
from unixnu import devicetree  # noqa: E402
from unixnu.devicetree import generate  # noqa: E402
from unixnu.profiles import merge  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ram_profiles  # noqa: E402  the RAM SKU table (the same directory)

# The panic region (XNU's check_for_panic_log, pexpert/arm/pe_init.c, reads it as /pram reg beside /chosen
# embedded-panic-log-size): the top 1 MiB of the DTS's 13 GiB DRAM run, 0xbffe00000..0xbff100000. reg is exactly
# 2 * sizeof(uintptr_t): physical address, size, two u64s. Nothing else can reach it: XNU's RAM window ends at or
# below 0xbffdfffff at any kernel collection block offset (0x8c0000000 + 0x1fffff + configs/k27-adt.toml's
# owned_memory_size 0x33fc00000), DarwinBoot stages every payload inside that window (DarwinBoot.c Boot: Used must
# fit WindowSize - BLOCK_SIZE), and every DSP, carve-out and region0 pool run lives below 4 GiB (PianoDspMemory.h's
# 32-bit DSP addresses; firmware/patches/darwinboot/region0-allow.json). configs/k27-adt.toml's
# embedded-panic-log-size must stay <= PRAM_SIZE and >= sizeof embedded_panic_header (225 bytes, packed,
# osfmk/kern/debug.h). tooling/adt/test-adt-panic-pram.py audits all of this. With --ram the base is the SKU's
# (its DDR run top less 2 MiB: ram_profiles.Profile.pram_base) and the arithmetic above holds per row.
PRAM_BASE, PRAM_SIZE = 0xbffe00000, 0x100000
# dts/piano.dts memory@8c0000000: the 16 GB unit's hole-free run, reg = <address 2 cells, size 2 cells>.
MEMORY_NODE = '/memory@8c0000000'
DTS_REG = (0x8, 0xc0000000, 0x3, 0x40000000)
DTS_RUN = 0x340000000


def set_dram_run(dtb, profile):
    """Rewrite the compiled dtb's /memory reg to PROFILE's run with fdtput, after checking it is the DTS's 16 GB row (the
    table was derived from it). Same cell count, so the dtb keeps its size; the node's unit address (the run base) is
    the same on every SKU. The DTS file itself is never edited."""
    have = subprocess.run(['fdtget', '-t', 'x', str(dtb), MEMORY_NODE, 'reg'], check=True, capture_output=True, text=True).stdout.split()
    if [int(x, 16) for x in have] != list(DTS_REG):
        raise SystemExit(f'{dtb}: {MEMORY_NODE} reg {have} is not dts/piano.dts\'s 16 GB row {["%#x" % x for x in DTS_REG]}')
    want = [DTS_REG[0], DTS_REG[1], profile.run >> 32, profile.run & 0xffffffff]
    subprocess.run(['fdtput', '-t', 'x', str(dtb), MEMORY_NODE, 'reg', *[f'{x:#x}' for x in want]], check=True)
    got = subprocess.run(['fdtget', '-t', 'x', str(dtb), MEMORY_NODE, 'reg'], check=True, capture_output=True, text=True).stdout.split()
    if [int(x, 16) for x in got] != want:
        raise SystemExit(f'{dtb}: {MEMORY_NODE} reg read back {got}, not {want}')


@contextlib.contextmanager
def adt_deltas(extra, oryon_topology=False, pram_base=PRAM_BASE):
    """generate() with the repository's generator deltas: more /arm-io children (UniXNU's generator makes /arm-io from the
    DTS's unixnu,adt-name entries only) and the root /pram (its root-level toml whitelist is defaults/options/product/buttons),
    through its module-level node(), which this wraps for the duration."""
    original = devicetree.node

    def node(name, properties=(), children=()):
        if name == 'arm-io' and extra:
            return original(name, properties, [*children, *extra])
        if oryon_topology and dict(properties).get('device_type') == b'cpu\0':
            # The legacy per-CPU E/P properties also work with kernels before the opt-in.
            kind = ('piano-oryon-cluster-type', struct.pack('<I', ord('P')))
            return original(name, [*properties, kind], children)
        if name == 'device-tree':
            pram = original('pram', [('reg', struct.pack('<QQ', pram_base, PRAM_SIZE))])
            return original(name, properties, [*children, pram])
        return original(name, properties, children)
    devicetree.node = node
    try:
        yield
    finally:
        devicetree.node = original


def bt_address(path, required):
    """The six bytes of a private address file (most significant first), or None when there is none and none was asked for. The
    value never appears in a message."""
    if not path.exists():
        if required:
            raise SystemExit(f'{path}: no such file')
        return None
    parts = path.read_text().strip().split(':')
    try:
        raw = bytes(int(x, 16) for x in parts) if len(parts) == 6 and all(len(x) == 2 for x in parts) else b''
    except ValueError:
        raw = b''
    if len(raw) != 6 or raw[0] & 1 or raw in (bytes(6), b'\xff' * 6):
        raise SystemExit(f'{path}: not a unicast Bluetooth address written as six hex pairs separated by colons')
    return raw


def wifi_address(path, required):
    """The six bytes of the unit's private Wi-Fi address file, or None when there is none and none was asked for. Refused when it
    is no unit address: a group address, zeros, or one of the retired shared constants 02:50:49:41:4e:01..04 (PianoUnitMac.h).
    The value never appears in a message."""
    if not path.exists():
        if required:
            raise SystemExit(f'{path}: no such file')
        return None
    parts = path.read_text().strip().split(':')
    try:
        raw = bytes(int(x, 16) for x in parts) if len(parts) == 6 and all(len(x) == 2 for x in parts) else b''
    except ValueError:
        raw = b''
    shared = raw[:5] == bytes.fromhex('025049414e') and 1 <= raw[5] <= 4 if len(raw) == 6 else False
    if len(raw) != 6 or raw[0] & 1 or not any(raw) or shared:
        raise SystemExit(f'{path}: not a unit Wi-Fi address (six hex pairs separated by colons, unicast, not a shared constant)')
    return raw


def main():
    p = argparse.ArgumentParser()
    p.add_argument('output', type=Path)
    p.add_argument('--unique-chip-id', required=True)
    p.add_argument('--data', action='store_true')
    p.add_argument('--trust', action='store_true')
    p.add_argument('--addon', action='store_true', help='the GpuAddon slot (a RAM test image carrying the sensor pack)')
    p.add_argument('--dtb-out', type=Path)
    p.add_argument('--psci-method', choices=('smc', 'hvc'))
    p.add_argument('--no-gop-display', dest='gop_display', action='store_false', help='leave out /arm-io/gop-display')
    p.add_argument('--gop-display', dest='gop_display', action='store_true', help=argparse.SUPPRESS)   # the default; kept for old commands
    # A test ADT's /defaults vmm-present (configs/k27-adt.toml has 1; see its note). 0 is the truthful value natively: Core Animation then
    # gives WindowServer 8-bit framebuffers instead of the half-float ones of a virtual machine (docs/drivers/soft-metal.md §9).
    # The unit's own macOS serial (MULTICONFIG.md section 4.1: per-unit PIANO_MACOS_SERIAL) instead of the identity table's made-up
    # shared one (configs/k273-adt.toml: DVMPIANO001): two units must never report the same serial.
    p.add_argument('--vmm-present', type=int, choices=(0, 1))
    # XNU's RAM window (/chosen darwinboot-memory-size) instead of configs/k27-adt.toml's owned_memory_size: 0x200000000 for an image
    # or ESP booted by an FD whose DarwinBoot lacks firmware/patches/darwinboot/0001 (it refuses more than 8 GiB).
    p.add_argument('--ram-window', type=lambda v: int(v, 0), help='bytes, 2 MiB steps, 256 MiB to 13 GiB')
    # The RAM SKU of the unit (tooling/adt/ram_profiles.py): its run in the dtb's /memory reg, payload.dram_size, the window
    # request and /pram. Default 16g (dts/piano.dts's own geometry: the bytes do not change), else env PIANO_RAM_PROFILE.
    p.add_argument('--ram', choices=ram_profiles.names(), default=os.environ.get('PIANO_RAM_PROFILE') or None,
                   help='the unit\'s RAM SKU (default 16g; env PIANO_RAM_PROFILE); 12g and 8g are not verified on a real unit')
    p.add_argument('--extra-ram', action='store_true',
                   help='add the 384-byte /chosen/piano-extra-ram placeholder for DarwinBoot GPU and region0 pools')
    p.add_argument('--bt-address-file', type=Path, help='the unit Bluetooth address (default: private/bluetooth-address if present)')
    p.add_argument('--no-bt-address', action='store_true', help='no /arm-io/piano-bt node')
    p.add_argument('--wifi-address-file', type=Path, help='the unit Wi-Fi address (default: private/wifi-address if present)')
    p.add_argument('--no-wifi-address', action='store_true', help="keep the identity table's /chosen mac-address-wifi0")
    # The RTC-invalid clock floor (args governance 2026-12-01: droidvm-utc leaves the command line): /chosen
    # piano-clock-floor (u32 seconds), the boot image's build time. k27 0060 falls back to it when the PMIC RTC
    # gives no date (a drained battery cleared the SDAM cell), so settime.sh never sees a 1970 calendar; timed
    # steps from there as before. Without the property that boot stays at 1970 until timed, as before.
    p.add_argument('--clock-floor', type=int, help='seconds since the epoch (the builders pass their --utc value)')
    # The OS line's identity table (default configs/k27-adt.toml, or PIANO_ADT_IDENTITY): configs/k273-adt.toml is the 27.3 line's
    # (Mac17,11). Its root and SystemOS volume UUIDs can be given here for a root image other than the table's.
    p.add_argument('--identity', type=Path, default=Path(os.environ.get('PIANO_ADT_IDENTITY', DEVICE / 'configs/k27-adt.toml')))
    p.add_argument('--root-volume-uuid', default=os.environ.get('PIANO_ROOT_VOLUME_UUID'))
    p.add_argument('--systemos-uuid', default=os.environ.get('PIANO_SYSTEMOS_UUID'))
    p.add_argument('--serial-number', default=os.environ.get('PIANO_MACOS_SERIAL'),
                   help='the unit macOS serial for / (the identity table holds the line\'s shared make-up one; '
                        'PIANO_MACOS_SERIAL is the per-serial env override, MULTICONFIG.md section 4.1)')
    # The unit's ABL fastboot serial (the per-unit hardware id): /chosen piano-hw-serial, read by PianoDwc3 for its per-unit
    # USB serial and NCM MACs (docs/drivers/usb-device-debug.md multi-unit section). Empty or absent (PIANO_HW_SERIAL unset):
    # no property, the legacy shared identity, as always in the VM.
    p.add_argument('--hw-serial', default=os.environ.get('PIANO_HW_SERIAL'),
                   help="the unit's 8-hex ABL fastboot serial (env PIANO_HW_SERIAL; empty: no property)")
    a = p.parse_args()
    profile = ram_profiles.get(a.ram) if a.ram is not None else ram_profiles.get(ram_profiles.DEFAULT)
    if profile is None:
        # argparse checks choices on the command line only: an env default is checked here.
        p.error(f'--ram {a.ram}: unknown RAM profile (known: {", ".join(ram_profiles.names())}; the unit\'s DDR top decides, '
                'tooling/adt/ram_profiles.py --dt-reg)')
    dtb = a.dtb_out or a.output.with_suffix('.hw.dtb')
    dtb.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['dtc', '-q', '-I', 'dts', '-O', 'dtb', '-i', str(RESEARCH / 'UniXNU-sm8750-common/dts'),
                    '-o', str(dtb), str(DEVICE / 'dts/piano.dts')], check=True)
    if a.psci_method:
        subprocess.run(['fdtput', '-t', 's', str(dtb), '/psci', 'method', a.psci_method], check=True)
    if profile.run != DTS_RUN:
        set_dram_run(dtb, profile)
    board = load_toml(DEVICE / 'board.toml')
    board.pop('adt', None)
    board.get('payload', {}).pop('adt', None)
    identity = a.identity if a.identity.is_absolute() else DEVICE / a.identity
    config = merge(board, load_toml(identity))
    if a.root_volume_uuid:
        config['payload']['adt']['root_match_volume_uuid'] = a.root_volume_uuid.upper()
    if a.systemos_uuid:
        config['adt']['chosen']['string']['owner-systemos-uuid'] = a.systemos_uuid.upper()
    if a.serial_number:
        if not (len(a.serial_number) == 11 and a.serial_number.isalnum()):
            raise SystemExit(f'--serial-number {a.serial_number!r}: an IOPlatformSerialNumber is 11 alphanumeric characters')
        config['adt']['root']['string']['serial-number'] = a.serial_number
    if a.hw_serial is not None:
        a.hw_serial = a.hw_serial.strip().lower()
        if a.hw_serial:
            if len(a.hw_serial) != 8 or any(c not in '0123456789abcdef' for c in a.hw_serial):
                raise SystemExit(f'--hw-serial {a.hw_serial!r}: the ABL fastboot serial is 8 hex characters')
            config['adt']['chosen']['string']['piano-hw-serial'] = a.hw_serial
    wifi = None if a.no_wifi_address else wifi_address(a.wifi_address_file or DEVICE / 'private/wifi-address', a.wifi_address_file)
    if wifi:
        if 'mac-address-wifi0' not in config['adt']['chosen'].get('bytes', {}):
            raise SystemExit(f'{identity}: no /chosen mac-address-wifi0 to replace (docs/identity.md section 9)')
        config['adt']['chosen']['bytes']['mac-address-wifi0'] = wifi.hex()
    if a.vmm_present is not None:
        config['adt']['defaults']['u32']['vmm-present'] = a.vmm_present
    if profile.run != DTS_RUN:
        # The generator's cross-check (devicetree.py: payload.dram_size must equal the dtb's memory node) and the
        # identity table's request, which is the 16g row's: both become this SKU's (tooling/adt/ram_profiles.py).
        config['payload']['dram_size'] = hex(profile.run)
        config['payload']['adt']['owned_memory_size'] = hex(profile.owned)
    if a.ram_window is not None:
        config['payload']['adt']['owned_memory_size'] = hex(a.ram_window)
    if a.clock_floor is not None:
        if a.clock_floor < 0 or a.clock_floor > 0xffffffff:
            raise SystemExit(f'--clock-floor {a.clock_floor}: not a u32 epoch second')
        config['adt']['chosen']['u32']['piano-clock-floor'] = a.clock_floor
    extra = []
    if a.gop_display:
        nodes = load_toml(DEVICE / 'configs/k27-gop-display.toml').get('arm-io', {})
        extra = [devicetree.platform_node(name, table) for name, table in nodes.items()]
    address = None if a.no_bt_address else bt_address(a.bt_address_file or DEVICE / 'private/bluetooth-address', a.bt_address_file)
    if address:
        extra.append(devicetree.node('piano-bt', [('bt-address', address)]))
    # macOS H4 metadata. The opt-in PianoBluetooth worker supplies the same private
    # address to this node and its registered IOService; no Apple UART driver matches it.
    extra.append(devicetree.node('bluetooth', [('device_type', b'bluetooth\0'),
                                              ('transport-encoding', struct.pack('<I', 1)),
                                              ('transport-speed', struct.pack('<I', 3200000))]))
    with adt_deltas(extra, oryon_topology=a.psci_method != 'hvc', pram_base=profile.pram_base):
        tree = generate(dtb, config, unique_chip_id=a.unique_chip_id, data=a.data, trust=a.trust, addon=a.addon)
    if a.extra_ram:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        from adt_extra_ram import add_extra_ram
        tree = add_extra_ram(tree)
    a.output.parent.mkdir(parents=True, exist_ok=True)
    a.output.write_bytes(tree)
    print(f'{a.output}: {len(tree)} bytes (hardware {dtb}, identity {identity.name}){", with /arm-io/gop-display" if a.gop_display else ""}'
          f'{", with the GpuAddon slot" if a.addon else ""}'
          f'{", with /arm-io/piano-bt (a private Bluetooth address)" if address else ""}'
          f'{", with the unit Wi-Fi address in /chosen mac-address-wifi0" if wifi else ""}'
          f'{", with /chosen piano-extra-ram" if a.extra_ram else ""}'
          f'{f", with /chosen piano-hw-serial {a.hw_serial}" if a.hw_serial else ""}'
          f'{f", with the RTC-invalid clock floor {a.clock_floor}" if a.clock_floor is not None else ""}')
    if profile.run != DTS_RUN:
        # 16g is the DTS's own geometry: its line stays as it always was; another SKU names what was rewritten.
        window_mib = a.ram_window >> 20 if a.ram_window is not None else profile.window_mib
        print(f'ram {profile.name}: DDR run 0x8c0000000..{profile.run_top:#x} in {dtb.name}, window request {window_mib} MiB'
              f'{"" if a.ram_window is None else " (--ram-window, not the table\'s)"} of {profile.window_mib}, /pram '
              f'{profile.pram_base:#x}; {ram_profiles.status(profile)}', file=sys.stderr)   # builders send stdout away


if __name__ == '__main__':
    main()
