#!/usr/bin/env python3
"""Drive a recorded Piano installed-ESP update and collect host evidence."""

import argparse
import base64
import contextlib
import ctypes
from dataclasses import dataclass, field
import fcntl
import hashlib
import importlib.util
from ipaddress import IPv6Address
import json
import os
from pathlib import Path
import plistlib
import re
import shlex
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import time
from xml.parsers.expat import ExpatError

import pad_gui_alive
import pad_resume
from installer_paths import configured_gpt_dir
from pad_maintenance_userland import maintenance_manifest
from pad_userland import (
    LOGIN_WINDOW_USERS, STAGE, at_login_window, bindfs_refresh_required, check_agents, check_deployed_agents,
    deployment, deploy, desk_login, login_with_retry, read_login_secret, repair_metadata,
)
from pad_userland_gate import (
    LEGACY_RECORDS, deployment_input, expected_paths, expected_userland, installed_manifest, live_scan_needs_root,
    manifest_differences, published_release, release_deployment, rollback_changes, validate_deployment, verify_live,
)

MIB = 1 << 20
RAM_WINDOW = 13308 * MIB   # the 16g RAM profile's window (tooling/adt/ram_profiles.py, the table every profile is read from)
SHA = r"[0-9a-f]{64}"
BOOT_UUID = re.compile(r"[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}")
SSD = Path(os.environ.get("PIANO_SCRATCH_ROOT") or Path(__file__).resolve().parents[2] / "out/scratch")  # maintainer scratch root
REPO_DEFAULT = Path.home() / "Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano"
PAD1_GPT = "the private evidence notes"
PAD1_EXPECT = SSD / "c177final-release/pad1/esp-pad1-0a0b00c3-c178-exact.json"
NVMEM = "/sys/bus/nvmem/devices/spmi_sdam1/nvmem"
REBOOT_SSH_LOSS_TIMEOUT = 60
MAILBOX_SIZE = 0x700000
# The maintenance-image mailbox reader is built from read-xnu-mailbox.S (build-read-xnu-mailbox.sh), never committed.
MAILBOX_READER_SHA256 = "51db9596c031a48854bed9100bb6d555a5d380e2c102a64df76c90cceb072fe0"
INTERRUPT_SIGNALS = (signal.SIGHUP, signal.SIGINT, signal.SIGQUIT, signal.SIGTERM)
PENDING_LOGIN = "PASS-PENDING-LOGIN"
PASSED = ("PASS", PENDING_LOGIN)
LOGIN_WINDOW_PANEL_FAILURE = "FAIL gui-unverified (panel pre-gate login-window, see "


def mailbox_reader():
    """The static AArch64 mailbox reader the maintenance image runs: PIANO_XNU_MAILBOX_READER if set (used as given), else
    out/w49-ultimate-installer/read-xnu-mailbox, built from read-xnu-mailbox.S by build-read-xnu-mailbox.sh when missing and
    checked against MAILBOX_READER_SHA256."""
    given = os.environ.get("PIANO_XNU_MAILBOX_READER")
    if given:
        return Path(given).read_bytes()
    here = Path(__file__).resolve().parent
    built = here.parents[1] / "out/w49-ultimate-installer/read-xnu-mailbox"
    if not built.is_file():
        subprocess.run(["bash", str(here / "build-read-xnu-mailbox.sh"), str(built)], check=True, stdout=subprocess.DEVNULL,
                       timeout=120)
    data = built.read_bytes()
    if hashlib.sha256(data).hexdigest() != MAILBOX_READER_SHA256:
        raise OSError(f"{built}: SHA-256 differs from the pinned mailbox reader; rebuild it")
    return data


@dataclass(frozen=True)
class Unit:
    serial: str
    maint_host: str
    ssh_iface: str
    esp_lba: int
    esp_mib: int
    gpt: tuple
    data_partition: tuple
    # The DDR top of the unit's hole-free run (0x8c0000000..top: tooling/adt/ram_profiles.py): an ESP's RAM profile must fit
    # below it (read_esp_image). pad1's is measured (its running DT); pad2's is a lower bound: the 24 GB unit boots the 13 GiB
    # window of the 16g profile, and its own top was never read. Keyword-only: a registry record builds a Unit positionally.
    ram_top: int | None = field(default=None, kw_only=True)
    # A registry unit may additionally pin its exact ESP window. The two reference units leave this unset: the RAM-profile
    # table and DDR-fit check supersede their old single-window gate, and permit safe smaller profiles.
    ram_window: int | None = None
    # The LAYOUT KIND picks the writer family, never the --pad label (unit_profile.UnitLayout.kind): 'pad2' is a unit layout
    # profile's table (the pad2 ESP writer with --profile, the pad2 GPT kit, the serial-checked maintenance boot); 'pad1' is
    # the fixed legacy layout (the pad1 GPT kit and the legacy cutover writer). A registry record naming a `profile` is pad2;
    # one with its geometry written out is pad1.
    layout: str = field(default="pad1", kw_only=True)
    # The unit layout profile the pad2 writer takes: a registry record's own. None for pad1, and for the pad2 reference unit
    # (hers is PAD_INSTALL_PAD2_PROFILE).
    profile: Path | None = field(default=None, kw_only=True)


UNITS = {
    "pad1": Unit("0a0b00c3", "192.168.88.2", "en8", 90139648, 1024, (
        "032323ef2bd23a7e091f8ef17a429cec03fc362e369ff6c2e0c611cc48887fce",
        "3eab2656361b18839164288529f815cacdccb21c5bfd666b66876dd2dbbdcdba",
    ), (90401792, 34150395), ram_top=0xc00000000),
    "pad2": Unit("0c0d0093", "10.80.1.46", "en11", 37187584, 2048, (
        "9f655075456c837d12dc80146620624bc93a48c6f4c8e1c6788e3c62300c3750",
        "9660c8d8d8853d9344b5fd323707828e9c9683a2554541f1aa8c49d01227e268",
    ), (37711872, 67375104), ram_top=0xc00000000, layout="pad2"),
}
# UNITS holds the two reference units and nothing else is pinned here: any further unit — every storage class, 128 GB to
# 2 TB — comes from the registry file PAD_INSTALL_UNITS through units() (2026-12-07 storage-SKU design D5), its numbers read
# from its own unit layout profile.


def profile_geometry(path, where, serial=None):
    """(esp_lba, esp_mib, (macos_data first LBA, blocks)) of a unit layout profile, through unit_profile.profile_of: the
    table is recomputed from the profile's spec and compared there, so a stale profile is refused, never guessed. SERIAL is
    the unit the profile is loaded for (a registry record's): the profile's own serial must be it, so a record for unit A
    never takes unit B's profile, whose ESP LBA and Data span are B's."""
    path = Path(path)
    require(path.is_file(), f"{where}: no unit profile at {path}")
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tooling/persist"))
    try:
        import unit_profile
        try:
            layout = unit_profile.profile_of(path, serial)
        except ValueError as exc:   # the message already names the profile file
            raise Stop(f"{where}: {exc}") from None
    finally:
        sys.path.pop(0)
    installable, refused = layout.installable
    require(installable, f"{where}: the profile's table names {', '.join(refused)}, which the installed driver refuses")
    parts = {entry["name"]: entry for entry in layout.table["entries"]}
    require("macos_data" in parts, f"{where}: the profile has no macos_data (no Data pool to update)")
    return layout.esp_first, layout.esp_blocks * 4096 // MIB, (parts["macos_data"]["first"], parts["macos_data"]["blocks"])


def extra_units():
    """The units beyond the two reference ones: the registry file PAD_INSTALL_UNITS, a JSON object label -> record, so a
    unit of any storage class updates without a source change. A record carries serial, maint_host, ssh_iface, gpt (the
    installed tables' two sha256: head, tail) and either `profile` (the unit layout profile: esp_lba, esp_mib and the Data
    partition span come from its verified table, and the profile's own serial must be the record's) or esp_lba, esp_mib and
    data_partition ([first LBA, blocks]) written out; ram_run_top (the unit's measured DDR run top, bytes) is required and
    ram_window (bytes) optionally pins the ESP window. The writer family follows the record's shape, never the label: a
    `profile` is the pad2 kind (the profile writer with that profile), a written-out geometry the pad1 kind.
    A missing or bad record is a Stop: never a guess."""
    path = os.environ.get("PAD_INSTALL_UNITS")
    if not path:
        return {}
    try:
        records = json.loads(Path(path).read_text())
    except (OSError, ValueError) as exc:
        raise Stop(f"{path}: the unit registry cannot be read ({exc})") from None
    require(isinstance(records, dict) and records, f"{path}: the unit registry is a JSON object of label -> record")
    out = {}
    for label, record in records.items():
        where = f"registry unit {label!r}"
        require(isinstance(record, dict) and all(isinstance(record.get(key), str) and record[key]
                for key in ("serial", "maint_host", "ssh_iface")),
                f"{where}: serial, maint_host and ssh_iface are required")
        gpt = record.get("gpt")
        require(isinstance(gpt, (list, tuple)) and len(gpt) == 2 and all(isinstance(value, str) and re.fullmatch(SHA, value)
                for value in gpt), f"{where}: gpt must be the installed tables' two sha256 (head, tail)")
        window = record.get("ram_window", RAM_WINDOW)
        require(type(window) is int and window > 0, f"{where}: ram_window must be a positive byte count")
        ram_top = record.get("ram_run_top")
        require(type(ram_top) is int and ram_top > 0, f"{where}: ram_run_top must be the measured DDR run top in bytes")
        profile = record.get("profile")
        if profile:
            # a unit layout profile is the pad2 kind: its writer takes this very profile (--profile), so a third unit of any
            # storage class never falls into pad1's writer arm for want of the label "pad2"
            layout_kind, profile_path = "pad2", Path(profile).expanduser().resolve()
            esp_lba, esp_mib, data_partition = profile_geometry(profile_path, where, record["serial"])
        else:
            # the geometry written out: the fixed legacy layout of another unit, pad1's writer family and GPT kit
            layout_kind, profile_path = "pad1", None
            esp_lba, esp_mib, data = record.get("esp_lba"), record.get("esp_mib"), record.get("data_partition")
            require(type(esp_lba) is int and esp_lba > 0 and type(esp_mib) is int and esp_mib > 0
                    and isinstance(data, (list, tuple)) and len(data) == 2 and all(type(value) is int and value > 0 for value in data),
                    f"{where}: esp_lba, esp_mib and data_partition ([first LBA, blocks]) are required without a profile")
            data_partition = tuple(data)
        out[label] = Unit(record["serial"], record["maint_host"], record["ssh_iface"], esp_lba, esp_mib, tuple(gpt),
                          tuple(data_partition), window, ram_top=ram_top, layout=layout_kind, profile=profile_path)
    return out


def units():
    """UNITS plus the registry's units, both read at call time (the tests patch UNITS). A registry label never replaces a
    reference unit's name."""
    merged = dict(UNITS)
    for label, unit in extra_units().items():
        require(label not in merged, f"registry unit {label!r}: the reference units' names are taken")
        merged[label] = unit
    return merged


@dataclass(frozen=True)
class Esp:
    directory: Path
    image: Path
    sha: str
    modules: int
    window: int
    record: dict
    cdhashes: frozenset
    seed: dict | None


class Stop(Exception):
    pass


class BootFastboot(Stop):
    pass


class Interrupted(KeyboardInterrupt):
    # Popen reaps the child when unwinding this exception before the lock is released.
    pass


STOP_ERRORS = (Stop, OSError, ValueError, TypeError, KeyError, struct.error, subprocess.SubprocessError, KeyboardInterrupt)


@contextlib.contextmanager
def lock_metadata(root):
    # Serialize owner-file updates across processes without blocking other units during an install.
    fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        os.close(fd)


def rename_lock_exclusive(source, destination):
    # macOS RENAME_EXCL keeps the owner and directory together without overwriting another lock.
    rename_excl = 4
    rename = ctypes.CDLL(None, use_errno=True).renamex_np
    rename.argtypes = ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint
    rename.restype = ctypes.c_int
    if rename(os.fsencode(source), os.fsencode(destination), rename_excl) != 0:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error), str(destination))


def require(condition, message):
    if not condition:
        raise Stop(message)


def digest(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def load_module(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(path.parent))
    try:
        spec.loader.exec_module(module)
    finally:
        sys.path.pop(0)
    return module


def path_env(key, default):
    return Path(os.environ.get(key, default)).expanduser().resolve()


def executable(key, default):
    name = os.environ.get(key, str(default))
    found = shutil.which(name)
    if not found and key == "PAD_INSTALL_FASTBOOT" and name == "fastboot":
        found = shutil.which(str(Path.home() / "bin/fastboot"))
    require(found, f"Missing executable {name} ({key})")
    return found


def link_local_addresses(output, pattern, iface):
    addresses = []
    for value in re.findall(pattern, output, re.MULTILINE):
        address, _, zone = value.partition("%")
        if zone and zone != iface:
            continue
        try:
            address = IPv6Address(address)
        except ValueError:
            continue
        if address.is_link_local:
            addresses.append(address)
    return dict.fromkeys(addresses)


def module_count(data):
    require(len(data) >= 4, "Truncated trust cache")
    count, = struct.unpack_from("<I", data)
    require(0 < count <= 40, f"Trust cache has {count} modules (allowed 1–40)")
    header = 4 + 4 * count
    require(len(data) >= header, "Truncated trust-cache offset table")
    offsets = struct.unpack_from(f"<{count}I", data, 4)
    require(offsets[0] == header, "Invalid first trust-cache module offset")
    for start, end in zip(offsets, (*offsets[1:], len(data))):
        require(start + 24 <= end <= len(data), "Invalid trust-cache module bounds")
        version, _, entries = struct.unpack_from("<I16sI", data, start)
        require(version == 2 and end - start == 24 + 24 * entries, "Malformed v2 trust-cache module")
    return count


def read_esp(directory, unit, common):
    image = directory / "esp.img"
    checksum = image.with_suffix(".img.sha256")
    if not checksum.is_file():
        checksum = image.with_suffix(".sha256")
    line = checksum.read_text().strip()
    match = re.fullmatch(rf"({SHA})(?:[ \t]+\*?([^\r\n]+))?", line, re.IGNORECASE)
    require(match and (not match[2] or Path(match[2]).name == image.name), f"Invalid checksum in {checksum}")
    sha = match[1].lower()
    record_path = image.with_suffix(".json")
    if not record_path.exists():
        record_path = directory / "manifest.json"
    record = json.loads(record_path.read_text())
    require(isinstance(record, dict), f"Invalid ESP build record: {record_path}")
    size = image.stat().st_size
    info = record.get("image")
    if isinstance(info, dict):
        require(info.get("path") == image.name and info.get("sha256") == sha and info.get("bytes") == size,
                f"{record_path.name} does not identify esp.img, its checksum and byte length")
    else:
        require(info == image.name and record.get("sha256") == sha,
                f"{record_path.name} does not identify esp.img and its checksum")
    require(record.get("sha256", sha) == sha and record.get("bytes", size) == size,
            f"{record_path.name} disagrees with the ESP checksum or byte length")
    return read_esp_image(image, sha, unit, common, record)


def read_esp_image(image, sha, unit, common, record=None):
    record = record or {}
    require(image.stat().st_size == unit.esp_mib * MIB, f"ESP must be {unit.esp_mib} MiB")
    fat = common.fat32_read(image, expected_sha=sha)
    require(not fat["problems"], f"Invalid FAT32 ESP: {fat['problems']}")
    require(fat["sector_bytes"] == 4096 and fat["hidden_sectors"] == unit.esp_lba,
            f"FAT32 ESP is not built for LBA {unit.esp_lba} on the selected unit")
    files = fat["files"]
    caches = [data for name, data in files.items() if name.lower().endswith("/kernel.macho.trustcache")]
    require(caches, "Missing kernel trust cache in the ESP")
    counts = [module_count(cache) for cache in caches]
    require(sum(counts) <= 40, f"ESP trust caches contain {sum(counts)} modules (cap 40)")
    adts = [data for name, data in files.items() if name.lower().endswith("/kernel.macho.adt")]
    require(adts, "Missing kernel ADT in the ESP")
    windows = [common.adt_ram_window(adt) for adt in adts]
    window = max(value if value is not None else 256 * MIB for value in windows)
    recorded_window = record.get("ram_window", window)
    require(type(recorded_window) is int and recorded_window == window,
            f"ESP ADT RAM window differs from its build record (ADT {window}, record {recorded_window!r})")
    # The RAM profile is read from each ADT's WHOLE geometry, never from the window alone (tooling/adt/ram_profiles.py
    # window_profile): an ADT whose window says 12g while its DRAM run and /pram are 16g's would pass the unit fit check
    # below with its /pram above the unit's DDR top.
    for adt, adt_window in zip(adts, windows):
        try:
            common.ram_profiles().window_profile(adt_window, adt)
        except ValueError as error:
            raise Stop(f"ESP ADT: {error}") from None
    # A window above the old DarwinBoot's 8 GiB is taken only as a RAM profile's (tooling/adt/ram_profiles.py: 16g 13308 MiB as
    # before, 12g 9212, 8g 5116), and a profile's DDR run must fit the unit's own (both tops named when it does not).
    # A registry unit may also pin its exact window; the reference units use the profile gate alone.
    ram_profile = common.ram_profile_of_window(window)
    if window > common.OLD_DARWINBOOT_WINDOW_MAX and unit.ram_window is not None:
        require(window == unit.ram_window,
                f"Unsupported DarwinBoot RAM window ({window // MIB} MiB; this unit's is {unit.ram_window // MIB} MiB)")
    require(0 < window <= common.OLD_DARWINBOOT_WINDOW_MAX or ram_profile is not None,
            f"Unsupported DarwinBoot RAM window ({window // MIB} MiB)")
    if ram_profile is not None and unit.ram_top is not None:
        row = common.ram_profiles().get(ram_profile)
        require(row.fits(unit.ram_top),
                f"ESP RAM profile {ram_profile} (DDR run to {row.run_top:#x}) does not fit this unit's DDR run (top "
                f"{unit.ram_top:#x}): build the ESP for the unit's own SKU")
    menu_path = "EFI/UniXNU/unixnu.toml"
    require(menu_path in files, "Missing boot menu in the ESP")
    menu = common.toml_loads(files[menu_path].decode())
    default = menu["boot"]["default"]
    require(record.get("default", default) == default, "ESP build record disagrees with the embedded default boot entry")
    entries = [entry for entry in menu["entry"] if entry["id"] == default and entry["type"] == "xnu"]
    require(len(entries) == 1, "ESP needs a unique default XNU entry for userland verification")
    kernel = "EFI/UniXNU/" + entries[0]["path"]
    trust_path = kernel + ".trustcache"
    require(trust_path in files, f"Missing trust cache for default boot entry {default}")
    cache_sha = hashlib.sha256(files[trust_path]).hexdigest()
    recorded_trust = record.get("files", {}).get(trust_path, cache_sha)
    require(cache_sha == recorded_trust, f"ESP trust cache differs from its build record: {trust_path}")
    hashes = frozenset(value.hex() for value in common.trust_hashes(files[trust_path]))
    seed_data = files.get(kernel.rsplit("/", 1)[0] + "/scratch-data.img")
    seed = common.seed_info(seed_data) if seed_data and len(seed_data) == 32 else None
    return Esp(image.parent, image, sha, sum(counts), window, record, hashes, seed)


def getvar(result, name):
    matches = re.findall(rf"^(?:\(bootloader\)\s*)?{re.escape(name)}:\s*([^\r\n]+)",
                         result.stdout, re.MULTILINE)
    require(result.returncode == 0 and len(matches) == 1, f"Cannot read fastboot {name}")
    return matches[0].strip()


def sdam_command(once_android):
    lines = [
        "set -e", f"p={NVMEM}", 'test -c "$p" || test -f "$p"',
        '''before=$(od -An -v -tx1 -j 72 -N 3 "$p"); set -- $before; test "$#" = 3''',
        '''keep48=$1; keep49=$2; printf 'before: %s %s %s\\n' "$@"''',
    ]
    if once_android:
        lines += [
            # A1 is the v1 one-shot with the macOS default. Preserve other selectors/defaults.
            '''case "$keep49" in 00|a0) ;; *) echo 'SDAM boot selection already set'; exit 1;; esac''',
            r'''printf '\241' | dd of="$p" bs=1 seek=73 count=1 conv=notrunc 2>/dev/null''',
            "keep49=a1",
        ]
    lines += [
        r'''printf '\000' | dd of="$p" bs=1 seek=74 count=1 conv=notrunc 2>/dev/null''',
        '''after=$(od -An -v -tx1 -j 72 -N 3 "$p"); set -- $after; test "$#" = 3''',
        '''printf 'after:  %s %s %s\\n' "$@"''',
        '''test "$1:$2:$3" = "$keep48:$keep49:00"''',
        "echo SDAM_OK",
    ]
    # Isolate set -e from maint-shell.py, which appends its own exit-status footer.
    return "( " + "; ".join(lines) + " )"


class Install:
    def __init__(self, args):
        self.args = args
        self.unit = units()[args.pad]
        self.repo = path_env("PAD_INSTALL_REPO", REPO_DEFAULT)
        self.lock_root = path_env("PAD_INSTALL_LOCK_DIR", "/tmp")
        self.runs = path_env("PAD_INSTALL_RUNS", Path.home() / "scratch/sol-runs/pad-install-runs")
        self.runs.mkdir(parents=True, mode=0o700, exist_ok=True)
        self.run = Path(tempfile.mkdtemp(prefix=f"{time.strftime('%Y%m%d-%H%M%S')}-{args.pad}-", dir=self.runs))
        self.env = dict(os.environ, PIANO_MAINT_HOST=self.unit.maint_host, PYTHONDONTWRITEBYTECODE="1")
        self.env.pop("PIANO_BOOT_FD_RAM_WINDOW", None)
        self.maintenance_active = False
        self.prewrite_safe = True
        self.rollback_plan = None
        self.writer_candidate = None
        self.deployment_verified = False
        self.bindfs_refresh_required = False
        self.resume_number = None
        self.resume_identity = None
        self.resume_previous = None
        self.resume_from_maintenance = False
        self.release_launcher = None
        self.deployment_stage = None
        self.check_resume_stage = False
        self.userland_mismatch = False
        self.expected_userland = None
        self.pending_login_items = None
        self.gui_verified_session = None
        self.remote_deadline = None
        self.poll = float(os.environ.get("PAD_INSTALL_POLL_SECONDS", "1"))
        self.boot_timeout = float(os.environ.get("PAD_INSTALL_BOOT_TIMEOUT", "240"))
        self.maint_timeout = float(os.environ.get("PAD_INSTALL_MAINT_TIMEOUT", "100"))
        self.reboot_min_uptime = int(os.environ.get("PAD_INSTALL_REBOOT_UPTIME", "240"))
        require(self.poll > 0 and self.boot_timeout > 0 and self.maint_timeout > 0 and self.reboot_min_uptime >= 0,
                "Invalid polling or timeout settings")

    def log(self, message):
        line = f"{time.strftime('%H:%M:%S')} {message}"
        print(line, flush=True)
        with (self.run / "run.log").open("a") as handle:
            print(line, file=handle)

    def check_legacy_lock(self):
        lock = self.lock_root / "piano-tablet.lock"
        if not lock.exists():
            return
        try:
            owner = (lock / "owner").read_text(errors="replace")
        except (FileNotFoundError, NotADirectoryError):
            owner = ""
        # Earlier installers also acquired serial locks, which arbitrate their installs.
        if re.match(r"pad-install \S+ pid=[1-9][0-9]*(?:\s|$)", owner):
            return
        match = re.search(r"(?:^|\s)pid=([1-9][0-9]*)(?:\s|$)", owner)
        if match:
            pid_text = match[1]
        else:
            try:
                pid_text = (lock / "pid").read_text(errors="replace")
            except (FileNotFoundError, NotADirectoryError):
                pid_text = owner.strip()
        try:
            pid = int(pid_text)
            if pid <= 0:
                raise ValueError("PID must be positive")
            os.kill(pid, 0)
        except ProcessLookupError:
            self.log(f"Ignoring stale legacy tablet lock {lock} (PID {pid} is absent)")
            return
        except PermissionError:
            pass
        except (OverflowError, ValueError):
            # Some legacy jobs do not publish a PID. Their lock may still be active.
            if lock.exists():
                raise Stop(f"Tablet lock is held: {lock} (legacy owner PID unavailable)") from None
            return
        raise Stop(f"Tablet lock is held: {lock} (legacy job PID {pid})")

    @contextlib.contextmanager
    def locks(self):
        lock = self.lock_root / f"piano-tablet-{self.unit.serial}.lock"
        owner = lock / "owner"
        acquired = False
        stale_pid = None
        # Defer termination while publishing or removing the owner and directory.
        mask = signal.pthread_sigmask(signal.SIG_BLOCK, INTERRUPT_SIGNALS)
        try:
            with lock_metadata(self.lock_root), tempfile.TemporaryDirectory(
                    dir=self.lock_root, prefix=".piano-lock-") as stage:
                staged = Path(stage) / "lock"
                staged.mkdir(mode=0o700)
                staged_owner = staged / "owner"
                staged_owner.write_text(f"pad-install {self.args.pad} pid={os.getpid()} run={self.run}\n")
                try:
                    rename_lock_exclusive(staged, lock)
                except FileExistsError:
                    stale_pid = self.stale_lock_pid(lock, owner)
                    staged_owner.replace(owner)
                acquired = True
            try:
                signal.pthread_sigmask(signal.SIG_SETMASK, mask)
                if stale_pid is not None:
                    self.log(f"Reclaimed stale tablet lock {lock} (PID {stale_pid} is absent)")
                self.check_legacy_lock()
                yield
            finally:
                signal.pthread_sigmask(signal.SIG_BLOCK, INTERRUPT_SIGNALS)
        finally:
            try:
                if acquired:
                    with lock_metadata(self.lock_root):
                        # Move the complete lock away before deleting its contents.
                        rename_lock_exclusive(lock, Path(stage))
                    shutil.rmtree(stage)
            finally:
                signal.pthread_sigmask(signal.SIG_SETMASK, mask)
            if acquired and self.maintenance_active:
                self.log("Maintenance may still be running. Unit lock released.")

    @staticmethod
    def stale_lock_pid(lock, owner):
        held = f"Tablet lock is held: {lock}"
        if lock.is_symlink() or owner.is_symlink() or not owner.is_file():
            raise Stop(f"{held} (owner PID unavailable)")
        record = owner.read_text(errors="replace")
        match = re.search(r"(?:^|\s)pid=([1-9][0-9]*)(?:\s|$)", record)
        if not match:
            raise Stop(f"{held} (owner PID unavailable)")
        try:
            pid = int(match[1])
            os.kill(pid, 0)
        except ProcessLookupError:
            return pid
        except PermissionError:
            pass
        except (OverflowError, ValueError):
            raise Stop(f"{held} (owner PID unavailable)") from None
        raise Stop(f"{held} (owner PID {pid})")

    def command(self, argv, log, timeout=None, source=None, *, sensitive=False, separate_stderr=False):
        try:
            result = subprocess.run([str(arg) for arg in argv], stdin=source or subprocess.DEVNULL,
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE if separate_stderr else subprocess.STDOUT, text=True,
                                    errors="replace", timeout=timeout, env=self.env)
        except subprocess.TimeoutExpired as exc:
            stdout, stderr = exc.stdout or "", exc.stderr or ""
            if isinstance(stdout, bytes):
                stdout = stdout.decode(errors="replace")
            if isinstance(stderr, bytes):
                stderr = stderr.decode(errors="replace")
            result = subprocess.CompletedProcess(argv, 124, stdout, stderr)
        with log.open("a") as handle:
            if not sensitive:
                handle.write(result.stdout)
            print(f"[exit {result.returncode}]", file=handle)
        return result

    def configure(self):
        args, unit = self.args, self.unit
        # The writer family follows the unit's layout kind, never the --pad label: a registry unit with a unit layout
        # profile is pad2's (the profile writer, the pad2 GPT kit), whichever label it was registered under.
        pad2 = unit.layout == "pad2"
        self.fastboot = executable("PAD_INSTALL_FASTBOOT", "fastboot")
        self.maint = path_env("PIANO_MAINT_SHELL", self.repo / "tooling/native/maint-shell.py")
        self.out = self.repo / "out/persistent" / unit.serial
        prepared = self.out / "maint/prepared.img"
        stock = self.repo / "private/v1.1.0/release/boot/boot-ram-maintenance.img"
        self.maint_image = prepared if pad2 or prepared.is_file() else stock
        if self.maint_image == prepared:
            meta = json.loads(prepared.with_suffix(".json").read_text())
            require(meta["serial"] == unit.serial and meta["identity"]["device_ip"] == unit.maint_host,
                    "Prepared maintenance image identity does not match the selected unit")
            maint_sha = meta["prepared_sha256"]
        else:
            maint_sha = "54001a50a13fe80c3bd8e926161608b71d91e57e2d6be6b83cdc2bc62b5f6fbc"
        require(digest(self.maint_image) == maint_sha, "Maintenance image SHA-256 differs from its record")
        self.env["PIANO_MAINT_SHELL"] = str(self.maint)
        self.env["PIANO_PERSIST_OUT"] = str(self.out)
        self.pins = unit.gpt
        if pad2:
            kit = path_env("PAD_INSTALL_PAD2_GPT_DIR", SSD / "pad2-win11/phase1")
            prefix = "gpt-v4"
            self.writer = path_env("PAD_INSTALL_PAD2_WRITER", Path(__file__).with_name("esp-write-pad2.py"))
            tooling = self.repo / "tooling/persist"
            if not (tooling / "esp-write-pad2.py").is_file():
                tooling = Path.home() / "scratch/wt-sol-c179/tooling/persist"
            self.env["PIANO_PAD2_ESP_TOOLING"] = str(tooling)
            # the profile writer takes the unit's own profile: a registry record's, or the pad2 reference unit's
            self.profile = unit.profile or path_env("PAD_INSTALL_PAD2_PROFILE",
                                                    Path.home() / ".config/piano/0c0d0093/pad2-triple-os-1tb.json")
            require(json.loads(self.profile.read_text()).get("serial") == unit.serial,
                    "Pad2 writer profile does not identify the selected serial")
        else:
            kit = configured_gpt_dir(self.repo)
            self.env["PIANO_GPT_DIR"] = str(kit)
            prefix = "final-gpt"
            self.writer = path_env("PAD_INSTALL_PAD1_WRITER", Path(__file__).with_name("esp-write-pad1.py"))
            self.legacy = path_env("PAD_INSTALL_PAD1_LEGACY_WRITER", Path(__file__).with_name("esp-write.py"))
            require(self.legacy.is_file(), f"Missing Pad1 cutover writer: {self.legacy}")
        actual = tuple(digest(kit / f"{prefix}-{part}.bin") for part in ("head", "tail"))
        require(actual == self.pins, f"GPT files do not match the recorded {args.pad} pins")
        require(self.maint.is_file() and self.writer.is_file(), "Missing maintenance shell or ESP writer")
        if not args.rollback:
            self.configure_boot()

    def configure_boot(self):
        args, unit = self.args, self.unit
        console = self.repo / "tooling/native/usb-console.py"
        configured_console = Path(os.environ.get("PAD_INSTALL_USB_CONSOLE", console)).expanduser()
        if configured_console.suffix == ".py" and configured_console.is_file():
            self.console = [sys.executable, "-B", str(configured_console.resolve())]
        else:
            self.console = [executable("PAD_INSTALL_USB_CONSOLE", console)]
        self.camera = executable("PAD_INSTALL_CAMERA", "imagesnap")
        self.camera_name = os.environ.get("PAD_INSTALL_C920", "HD Pro Webcam C920")
        self.console_path = os.environ.get("PAD_INSTALL_CONSOLE_DEVICE", f"/dev/cu.usbmodemPIANO{unit.serial.upper()}1")
        if args.once_android:
            self.adb = executable("PAD_INSTALL_ADB", "adb")
        self.configure_ssh(needs_sudo=True)

    def configure_ssh(self, *, needs_sudo):
        ssh = executable("PAD_INSTALL_SSH", "ssh")
        prefix = f"PAD_INSTALL_{self.args.pad.upper()}_SSH"
        self.ssh_override = os.environ.get(f"{prefix}_TARGET")
        self.ssh_target = None
        if self.ssh_override is not None:
            require(re.fullmatch(r"[\w.-]+@[a-zA-Z0-9_.:%-]+", self.ssh_override), "Invalid SSH target")
        else:
            self.ssh_iface = os.environ.get(f"{prefix}_IFACE", self.unit.ssh_iface)
            require(re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_.-]*", self.ssh_iface), "Invalid SSH interface")
            self.ifconfig = executable("PAD_INSTALL_IFCONFIG", "/sbin/ifconfig")
            self.ping6 = executable("PAD_INSTALL_PING6", "/sbin/ping6")
        key = path_env("PAD_INSTALL_SSH_KEY", self.repo / "out/desk-dev/id_ed25519")
        require(key.is_file(), f"Missing SSH identity: {key}")
        self.ssh_args = [ssh, "-T", "-i", key, "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes",
                         "-o", "StrictHostKeyChecking=accept-new", "-o", "LogLevel=ERROR",
                         "-o", f"UserKnownHostsFile={self.runs / 'known_hosts'}",
                         "-o", "ConnectTimeout=3"]
        if needs_sudo:
            self.configure_sudo()

    def resolve_ssh_target(self, log, deadline, *, validate_override=False):
        def discover_command(argv, limit):
            return self.command(argv, log, max(0, min(limit, deadline - time.monotonic())))

        def probe(target):
            return discover_command([*self.ssh_args, "-n", target, "true"], 4).returncode == 0

        if self.ssh_override is not None:
            return self.ssh_override if not validate_override or probe(self.ssh_override) else None
        cached = self.ssh_target
        if cached and probe(cached):
            return cached
        iface = self.ssh_iface
        local = discover_command([self.ifconfig, iface], 2)
        own = link_local_addresses(local.stdout, r"^\s*inet6[ \t]+(\S+)", iface)
        if local.returncode != 0 or not own:
            return None
        echo = discover_command([self.ping6, "-c", "2", "-I", iface, "ff02::1"], 4)
        for address in link_local_addresses(echo.stdout, r"^\s*\d+ bytes from ([^\s,]+)", iface):
            if time.monotonic() >= deadline:
                break
            target = f"leo@{address}%{iface}"
            if address not in own and probe(target):
                self.ssh_target = target
                self.log(f"Discovered {self.args.pad} SSH at {target}")
                return target
        return None

    def configure_sudo(self):
        self.secret = path_env("PAD_INSTALL_SUDO_SECRET", self.repo / "login.secret")
        st = self.secret.stat()
        require(stat.S_ISREG(st.st_mode) and st.st_uid == os.getuid() and not st.st_mode & 0o077 and st.st_size > 0,
                "The sudo secret must be a nonempty private file owned by the host user")

    def fb(self, *args, timeout=8):
        return self.command([self.fastboot, "-s", self.unit.serial, *args], self.run / "fastboot.log", timeout)

    def abl(self):
        result = self.fb("devices", timeout=2)
        return result.returncode == 0 and any(
            line.split()[:2] == [self.unit.serial, "fastboot"] for line in result.stdout.splitlines()
        )

    def preflight(self):
        require(self.abl(), f"{self.args.pad} ({self.unit.serial}) is not in ABL fastboot")
        values = {name: getvar(self.fb("getvar", name), name) for name in (
            "current-slot", "slot-successful:a", "slot-unbootable:a", "slot-retry-count:a", "battery-voltage"
        )}
        require(values["current-slot"] == "a" and values["slot-successful:a"] == "yes"
                and values["slot-unbootable:a"] == "no", "Slot A must be current, successful and bootable")
        retries = values["slot-retry-count:a"]
        require(retries.isdecimal() and int(retries) >= 3, f"Slot A retry count is below 3 or invalid ({retries})")
        voltage = re.fullmatch(r"(\d{4,5})(?:\s*mV)?", values["battery-voltage"])
        require(voltage and int(voltage[1]) >= 3700, f"Battery is below 3700 mV or invalid ({values['battery-voltage']})")
        self.log(f"Preflight OK, slot A successful, retry {retries}, battery {voltage[1]} mV")

    def read_ssh_manifest(self, log):
        result = self.remote(f"/bin/cat {STAGE}/manifest.tsv", log)
        if result.returncode == 0:
            return result.stdout
        return None

    def read_ssh_esp_sha(self, log):
        def disk_info(command):
            result = self.remote(f"/usr/sbin/diskutil {command}", log)
            if result.returncode == 0:
                try:
                    data = plistlib.loads(result.stdout.encode())
                    if isinstance(data, dict):
                        return data
                except (ValueError, plistlib.InvalidFileException, ExpatError):
                    pass
            return {}

        size = self.unit.esp_mib * MIB
        offset = self.unit.esp_lba * 4096
        devices = []
        for disk in disk_info("list -plist internal physical").get("AllDisksAndPartitions", []):
            for part in disk.get("Partitions", []):
                device = part.get("DeviceIdentifier", "")
                if part.get("Size") == size and re.fullmatch(r"disk[0-9]+s[0-9]+", device):
                    info = disk_info(f"info -plist /dev/{device}")
                    if info.get("PartitionMapPartitionOffset") == offset and info.get("TotalSize") == size:
                        devices.append(f"/dev/r{device}")
        if len(devices) == 1:
            device = devices[0]
            result = self.remote(f"/usr/bin/shasum -a 256 {device}", log, 180, sudo=True)
            match = re.search(rf"^({SHA}) [ *]{re.escape(device)}$", result.stdout, re.MULTILINE)
            if result.returncode == 0 and match:
                return match[1]
        return None

    def check_expected_esp(self, expected, expected_sha):
        actual = None if self.maintenance_active else self.read_ssh_esp_sha(self.run / "preflight-esp.log")
        source = "live SSH readback"
        if actual is None:
            receipt = pad_resume.last_esp_receipt(self.runs, self.args.pad, SHA)
            if receipt:
                actual, path = receipt
                source = f"last verified ESP receipt {path}"
        if actual is None:
            self.log("Installed ESP SHA-256 unavailable over SSH or from a verified receipt. Checking in maintenance.")
            return
        require(expected_sha == actual,
                f"--expect-record {expected} has image SHA-256 {expected_sha}, but {self.args.pad} "
                f"ESP SHA-256 is {actual} ({source}). Supply the record for the installed ESP.")
        self.log(f"Installed ESP SHA-256 matches --expect-record ({source})")

    def userland_preflight(self, text, changes, error=None):
        try:
            if text is None:
                raise ValueError(error or "installed manifest is unavailable")
            (self.run / "installed-manifest.tsv").write_text(text)
            differences = manifest_differences(self.expected_userland, installed_manifest(text))
        except ValueError as problem:
            self.log(f"Cannot compare installed userland manifest: {problem}")
            missing = [item.dest for key, item in self.expected_userland.items()
                       if not changes or (not item.target and key not in changes)]
            if missing:
                self.log("Expected userland paths without a verified installed manifest: " + ", ".join(missing))
                self.acknowledge_userland()
            else:
                self.log("The supplied --userland contains every expected regular file. Live verification is required.")
            return False
        for line in sorted(differences.values()):
            self.log(line)
        if not differences:
            self.log("Pre-write userland manifest matches")
        elif changes:
            unresolved = [line for key, line in differences.items()
                          if key in self.expected_userland and not self.expected_userland[key].target and key not in changes]
            if unresolved:
                self.log("--userland omits one or more differing files")
                self.acknowledge_userland()
            else:
                self.log("Pre-write userland manifest differs. The supplied deployment and live paths will be verified.")
        else:
            self.acknowledge_userland()
        return not differences

    def acknowledge_userland(self):
        reason = self.args.ack_userland_mismatch
        require(reason, "REFUSE userland-mismatch: supply the matching --userland or --ack-userland-mismatch 'reason'")
        self.log(f"ACK userland-mismatch: {reason}")

    def ms(self, command, timeout=15, *, sensitive=False):
        return self.command([sys.executable, "-B", self.maint, command, str(timeout)],
                            self.run / "maintenance.log", timeout + 12, sensitive=sensitive)

    def maintenance_ready(self, *, verify_serial=False):
        check = "printf '%s%s\\n' MAINT_ READY"
        if verify_serial or self.unit.layout == "pad2":
            check = f"grep -qw androidboot.serialno={self.unit.serial} /proc/cmdline && {check}"
        result = self.ms(check, 5)
        return result.returncode == 0 and "MAINT_READY" in result.stdout.split()

    def open_maintenance(self):
        self.maintenance_active = True
        require(self.fb("boot", self.maint_image, timeout=120).returncode == 0,
                "Maintenance RAM boot failed. Check fastboot.log.")
        deadline = time.monotonic() + self.maint_timeout
        while time.monotonic() < deadline:
            if self.maintenance_ready():
                self.extend_maintenance()
                return
            time.sleep(self.poll)
        raise Stop("Selected maintenance shell did not become ready")

    def extend_maintenance(self):
        result = self.ms("piano-maint idle 3600")
        require(result.returncode == 0, "Could not extend the maintenance idle timer")
        self.log(f"Maintenance ready at {self.unit.maint_host}")

    def reset_sdam(self, once_android=False):
        result = self.ms(sdam_command(once_android))
        require(result.returncode == 0 and "SDAM_OK" in result.stdout.split(),
                "SDAM read/write verification failed. Check maintenance.log.")

    def reboot_maintenance(self):
        result = self.ms("sync; reboot -f", 8)
        require(result.returncode in (0, 124, 125), "Maintenance rejected the reboot command")

    @contextlib.contextmanager
    def return_from_prewrite_stop(self):
        try:
            yield
        except STOP_ERRORS:
            if self.maintenance_active and self.prewrite_safe:
                try:
                    require(self.maintenance_ready(), "Selected maintenance shell is unavailable for reboot")
                    self.log("Returning to the installed system after a pre-write failure.")
                    self.reboot_maintenance()
                    if not hasattr(self, "ssh_args"):
                        self.configure_ssh(needs_sudo=False)
                    deadline = time.monotonic() + self.boot_timeout
                    log = self.run / "prewrite-return-ssh.log"
                    while (remaining := deadline - time.monotonic()) > 0:
                        if self.boot_identity(log, min(10, remaining)) is not None:
                            self.maintenance_active = False
                            self.log("Installed macOS is back on SSH.")
                            break
                        time.sleep(min(self.poll, max(0, deadline - time.monotonic())))
                    else:
                        raise Stop(f"Installed macOS did not return on SSH. See {log}.")
                except STOP_ERRORS as error:
                    self.log(f"Pre-write return could not be verified: {error}")
            raise

    def writer_command(self, action):
        argv = [sys.executable, "-B", self.writer, "--out", self.out,
                "--gpt-head", self.pins[0], "--gpt-tail", self.pins[1],
                "--log", self.run / f"esp-{action}.log"]
        if self.unit.layout == "pad2":
            # the profile writer: the same profile the Unit carries (checked against the serial in configure)
            argv += ["--profile", self.profile]
        else:
            argv += ["--legacy-writer", self.legacy]
        return [*argv, action]

    def run_writer(self, action, args):
        was_prewrite = self.prewrite_safe
        self.prewrite_safe = False
        result = self.command(self.writer_command(action) + args, self.run / f"esp-{action}.stdout")
        if was_prewrite:
            # Only a finished writer participating in the protocol can establish that no write started.
            with contextlib.suppress(OSError, ValueError):
                log = pad_resume.text(self.run / f"esp-{action}.log")
                self.prewrite_safe = (bool(re.search(r"^\d\d:\d\d:\d\d ESP_PREWRITE$", log, re.M))
                                      and not re.search(r"^\d\d:\d\d:\d\d ESP_WRITE_STARTED$", log, re.M))
        return result

    def write_esp(self, image, sha, expect):
        backup_dir = image.parent / f"backup-before-{self.run.name}"
        backup_dir.mkdir(mode=0o700)
        argv = ["--new", image, "--new-sha", sha, "--backup-dir", backup_dir]
        if expect:
            argv += ["--expect-record", expect]
        self.writer_candidate = sha
        result = self.run_writer("install", argv)
        require(result.returncode == 0, f"ESP writer exited {result.returncode}. Check esp-install logs.")
        if "ALREADY: the tablet ESP is the new image; nothing written" in result.stdout:
            self.log("ESP matches the requested image. No new backup was needed.")
            return
        match = re.search(rf"ESP_WRITE_OK new=({SHA}) backup=(.+) backup_sha=({SHA})$", result.stdout, re.MULTILINE)
        require(match and match[1] == sha, "ESP writer did not report a matching verified write")
        backup = Path(match[2]).resolve()
        require(backup.parent == backup_dir and backup.is_file(), "ESP backup is missing from the run's backup directory")
        require(digest(backup) == match[3], "ESP backup SHA-256 differs from writer evidence")
        self.rollback_plan = {"pad": self.args.pad, "image": str(image), "sha": sha,
                              "backup": str(backup), "backup_sha": match[3]}
        pad_resume.save(self.run / "rollback.json", self.rollback_plan)
        self.log(f"ESP write and backup verified. Backup at {backup}")

    def rollback(self, plan, *, failed_boot=None):
        require(plan.get("pad") == self.args.pad, "Rollback record belongs to a different unit")
        backup, image = Path(plan["backup"]), Path(plan["image"])
        backup_sha = plan["backup_sha"]
        for path, sha in ((backup, backup_sha), (image, plan["sha"])):
            require(re.fullmatch(SHA, sha) and digest(path) == sha, f"Rollback input checksum mismatch: {path}")

        deployment_path = None
        try:
            receipt, links = published_release(backup_sha)
            require(receipt, f"No userland record for ESP SHA-256 {backup_sha} in {LEGACY_RECORDS}")
            deployment_path = (backup.parent / receipt["deployment"]).resolve()
            common = load_module(self.repo / "tooling/persist/common.py", "piano_esp_common")
            esp = read_esp_image(backup, backup_sha, self.unit, common)
            changes = release_deployment(deployment_path, receipt)
            self.expected_userland = expected_paths(esp, *deployment_input(changes, links), pad=self.args.pad)
            changes = rollback_changes(plan["sha"], esp, changes)
        except (Stop, OSError, ValueError, TypeError, KeyError, struct.error, subprocess.SubprocessError) as error:
            changes = None
            if deployment_path is None:
                operator = (f"Deploy the userland release for ESP SHA-256 {backup_sha}. "
                            f"Register its checksum-bound deployment.tsv in {LEGACY_RECORDS} "
                            "and rerun --rollback to deploy it.")
            else:
                operator = (f"Make the matching userland deployment available at {deployment_path} "
                            f"for ESP SHA-256 {backup_sha}, then rerun --rollback.")
            self.log(f"Rollback userland unavailable: {error}. Operator: {operator}")
        else:
            if self.args.rollback:
                self.configure_boot()
            self.log(f"Rollback userland for ESP {backup_sha}: {deployment_path}")

        if self.args.rollback and self.maintenance_ready(verify_serial=True):
            self.maintenance_active = True
            self.extend_maintenance()
        else:
            self.preflight()
            self.open_maintenance()
        if failed_boot is not None:
            self.dump_retained_mailbox(failed_boot)
        # A separate rollback invocation must also invalidate the original resume.
        original = self.args.rollback or self.run
        pad_resume.save(original / "rollback-started.json", {"run": str(self.run), "sha": backup_sha})
        result = self.run_writer("rollback", [
            "--to", backup, "--to-sha", backup_sha, "--from-sha", plan["sha"], "--from-image", image
        ])
        evidence = f"ESP_ROLLBACK_OK {backup_sha}"
        require(result.returncode == 0 and (evidence in result.stdout
                or "ALREADY: the tablet ESP is the rollback image" in result.stdout), "ESP rollback was not verified")
        self.userland_mismatch = False
        self.log(f"ESP rollback readback verified: {backup_sha}")
        self.prewrite_safe = False
        self.reset_sdam()
        if changes is None:
            self.park_maintenance()
            raise Stop("Rollback incomplete. ESP restored and tablet parked in ABL fastboot. "
                       "Deploy the matching userland before using the restored system.")

        root = self.run / "rollback"
        root.mkdir()
        try:
            outcome, previous = self.monitor_boot(root, 1, esp, None, changes,
                                                  manifest_matches=False, after_deploy=False)
            require(outcome == "DEPLOYED", f"Rollback boot 1: {outcome}")
            outcome, _ = self.monitor_boot(root, 2, esp, previous, None,
                                           manifest_matches=True, after_deploy=True)
            require(outcome in PASSED, f"Rollback boot 2: {outcome}")
        except (Stop, OSError, subprocess.SubprocessError) as error:
            raise Stop(f"Rollback incomplete. ESP restored. {error}. See {root}.") from error
        if outcome == PENDING_LOGIN:
            self.log("ROLLBACK OK, PENDING-LOGIN")
        else:
            self.log("Rollback verified. ESP and userland restored, and GUI alive after the reboot.")

    def park_maintenance(self):
        result = self.ms("sync; piano-maint fastboot", 10)
        require(result.returncode in (0, 124, 125), "Maintenance rejected return to fastboot")
        deadline = time.monotonic() + self.maint_timeout
        while time.monotonic() < deadline:
            if self.abl():
                self.maintenance_active = False
                return
            time.sleep(self.poll)
        raise Stop("ABL fastboot did not return from maintenance")

    def reset_to_abl(self, purpose, log_dir):
        if self.abl():
            self.log(f"{self.args.pad} is already in ABL fastboot for {purpose}")
            return True
        self.log(f"Sending 'reset fastboot' to {self.args.pad} over the USB console for {purpose}")
        self.command([*self.console, "--device", self.console_path, "--send", "reset fastboot",
                      "--capture", "8", "--log-dir", log_dir],
                     log_dir.with_suffix(".log"), 12)
        deadline = time.monotonic() + self.maint_timeout
        while time.monotonic() < deadline:
            if self.abl():
                return True
            time.sleep(self.poll)
        return False

    def check_boot_fastboot(self):
        if self.abl():
            self.maintenance_active = False
            raise BootFastboot(f"{self.args.pad} ({self.unit.serial}) returned to ABL fastboot")

    @contextlib.contextmanager
    def capture_console(self, folder):
        console_dir = folder / "console"
        console_dir.mkdir(exist_ok=True)
        stdout = folder / "console.stdout"
        stderr = folder / "console.stderr"
        with stdout.open("ab") as stream, stderr.open("ab") as errors, stderr.open("rb") as status:
            status.seek(0, os.SEEK_END)
            try:
                capture = subprocess.Popen([*self.console, "--device", self.console_path, "--capture", "inf",
                                            "--log-dir", str(console_dir)],
                                           stdin=subprocess.DEVNULL, stdout=stream, stderr=errors, env=self.env)
            except OSError as error:
                self.log(f"Could not start USB console capture for {folder.name} ({error})")
                yield
                return
            with capture:
                try:
                    deadline = time.monotonic() + 3
                    seen = b""
                    while capture.poll() is None and time.monotonic() < deadline:
                        seen += status.read()
                        if b"[usb-console] connected:" in seen or b"[usb-console] waiting for the tablet" in seen:
                            break
                        time.sleep(0.02)
                    else:
                        self.log(f"USB console capture did not report readiness for {folder.name}. See {stderr}.")
                    yield
                finally:
                    if capture.poll() is None:
                        capture.terminate()
                        try:
                            capture.wait(timeout=3)
                        except subprocess.TimeoutExpired:
                            capture.kill()
            if capture.returncode not in (0, -signal.SIGTERM) and seen:
                self.log(f"USB console capture exited {capture.returncode} for {folder.name}. See {stderr}.")
        if not stdout.stat().st_size and not any(p.stat().st_size for p in console_dir.glob("*-port0.txt")):
            self.log(f"No kernel console bytes captured for {folder.name}. See {stderr}.")

    def dump_retained_console(self, folder):
        log = folder / "retained-console.log"
        try:
            result = self.command([*self.console, "--device", self.console_path, "--capture", "8",
                                   "--send", "log", "--log-dir", folder / "retained-console"],
                                  log, 12, separate_stderr=True)
            with log.open("a") as handle:
                handle.write(result.stderr or "")
            if result.stdout:
                self.log(f"Saved retained console output for {folder.name} in {log}.")
            else:
                self.log(f"No retained console bytes received for {folder.name}. See {log}.")
        except (OSError, subprocess.SubprocessError) as error:
            self.log(f"Retained console read failed for {folder.name} ({error})")

    def dump_retained_mailbox(self, folder):
        # ABL has no kernel monitor. Read the fixed XNU mailbox via the
        # existing maintenance image, then decode it on the host.
        log = folder / "retained-mailbox.log"
        dump = folder / "retained-mailbox.bin"
        try:
            reader = base64.b64encode(mailbox_reader()).decode("ascii")
            command = (
                '( set -eo pipefail; reader=$(mktemp /tmp/piano-xnu-log.XXXXXX); '
                """trap 'rm -f "$reader"' EXIT; """
                f"printf '%s' {shlex.quote(reader)} | /bin/busybox base64 -d > \"$reader\"; "
                'chmod 700 "$reader"; '
                "printf '%s%s\n' PIANO_XNU_ BEGIN; "
                '"$reader" | /bin/busybox base64; '
                "printf '%s%s\n' PIANO_XNU_ END )"
            )
            result = self.ms(command, timeout=300, sensitive=True)
            match = re.search(r"^PIANO_XNU_BEGIN\n([A-Za-z0-9+/=\n]+)^PIANO_XNU_END$", result.stdout, re.M)
            require(result.returncode == 0 and match, f"maintenance mailbox read failed (exit {result.returncode})")
            raw = base64.b64decode(match[1].replace("\n", ""), validate=True)
            require(len(raw) == MAILBOX_SIZE, f"short mailbox read ({len(raw)} bytes)")
            dump.write_bytes(raw)
            decoded = self.command([sys.executable, "-B", self.repo / "tooling/native/xnu-log.py",
                                    "decode", dump], log, 15, separate_stderr=True)
            with log.open("a") as handle:
                handle.write(decoded.stderr or "")
            require(decoded.returncode == 0 and decoded.stdout, "mailbox has no decodable kernel text")
            (folder / "retained-kernel.log").write_text(decoded.stdout)
            self.log(f"Saved retained kernel log for {folder.name} in {folder / 'retained-kernel.log'}.")
        except (Stop, OSError, ValueError, subprocess.SubprocessError) as error:
            with log.open("a") as handle:
                print(error, file=handle)
            self.log(f"Retained mailbox read unavailable for {folder.name}. See {log}.")

    def diagnose_abl(self, folder):
        try:
            self.preflight()
            self.open_maintenance()
            try:
                self.dump_retained_mailbox(folder)
            finally:
                self.park_maintenance()
        except (Stop, OSError, subprocess.SubprocessError) as error:
            self.log(f"ABL diagnostics incomplete for {folder.name} ({error})")

    @staticmethod
    def log_gui_probe(log, result, secrets=()):
        stdout, stderr = result.stdout or "", result.stderr or ""
        for secret in filter(None, secrets):
            stdout = stdout.replace(secret, "[redacted]")
            stderr = stderr.replace(secret, "[redacted]")
        with log.open("a") as handle:
            print(f"[probe exit {result.returncode}]\n[stdout]\n{stdout}", file=handle)
            print(f"[stderr]\n{stderr}", file=handle)

    def remote(self, shell, log, timeout=10, source=None, *, sudo=False, gui_probe=False):
        deadline = time.monotonic() + timeout
        if self.remote_deadline is not None:
            deadline = min(deadline, self.remote_deadline)
        target = self.resolve_ssh_target(log, deadline, validate_override=gui_probe)
        if target is None or time.monotonic() >= deadline:
            message = f"No SSH destination ready for {self.args.pad}\n"
            if gui_probe:
                result = subprocess.CompletedProcess(self.ssh_args, 69, "", message)
                self.log_gui_probe(log, result)
                return result
            with log.open("a") as handle:
                handle.write(message)
            return subprocess.CompletedProcess(self.ssh_args, 69, message)
        remaining = max(0, deadline - time.monotonic())
        if sudo:
            with self.secret.open("rb") as credential:
                if gui_probe:
                    secrets = credential.read().decode(errors="replace").splitlines()
                    credential.seek(0)
                    with log.open("a") as handle:
                        print(f"[SSH target {target}]", file=handle)
                result = self.command([*self.ssh_args, target, f"/usr/bin/sudo -S -p '' {shell}"],
                                      log, remaining, credential, sensitive=True, separate_stderr=gui_probe)
                if gui_probe:
                    self.log_gui_probe(log, result, secrets)
        else:
            result = self.command([*self.ssh_args, target, shell], log, remaining, source)
        # Keep the last validated address across failed commands. Each use checks
        # it before falling back to multicast, which can miss a live peer.
        return result

    def boot_identity(self, log, timeout=10, *, require_valid_response=False):
        result = self.remote("/usr/sbin/sysctl -n kern.boottime kern.bootsessionuuid", log, timeout)
        epoch = re.search(r"\bsec\s*=\s*([0-9]+)", result.stdout)
        sessions = [line for line in result.stdout.splitlines() if BOOT_UUID.fullmatch(line)]
        if result.returncode == 0 and epoch and len(sessions) == 1:
            return pad_gui_alive.BootIdentity(sessions[0], int(epoch[1]))
        if require_valid_response and result.returncode not in (69, 124, 255):
            raise pad_gui_alive.GuiUnverified("SSH answered without a valid macOS boot identity")
        return None

    def shot(self, folder, name):
        photo = folder / f"{name}.jpg"
        try:
            result = self.command([self.camera, "-q", "-w", "1", "-d", self.camera_name, photo],
                                  folder / "camera.log", 15)
        except OSError as error:
            self.log(f"C920 shot unavailable: {folder.name}/{name} ({error})")
            return
        if result.returncode != 0 or not photo.is_file():
            self.log(f"C920 shot unavailable: {folder.name}/{name}")

    def deploy_boot(self, identity, changes, folder):
        installing = folder.parent == self.run
        stage = folder.parent / "userland"
        if installing:
            self.userland_mismatch = True
            if stage.exists():
                stage = folder / "userland"
        login_attempted = False
        if installing and self.resume_identity == identity and self.args.login_secret:
            # A resumed boot is already pinned. Try its login before waiting for the deployment probe.
            login_attempted = self.qualify_deployment_console(identity, folder)
        login = None
        if self.args.login_secret and not login_attempted:
            # No auto-login (pad1's owner setting): the deployment probe logs in through the HID keyboard as soon as it
            # sees the login window instead of waiting 180 s for nobody. The 12-07 pad1 run had --login-secret and
            # --input-device and still stopped at the window: desk-login.sh now takes this installer's SSH transport
            # and the run's input device, and nothing depends on the stage's own login helpers.
            def login():
                nonlocal login_attempted
                login_attempted = desk_login(self, folder / "desk-login.log")
                if login_attempted:
                    self.ensure_keep_awake(folder / "agents.log")
                return login_attempted
        try:
            verified_at, self.bindfs_refresh_required = deploy(
                self, changes, root=stage, boot_session=identity.session,
                preserve_on_error=any(item.cdhashes for item in self.expected_userland.values()), login=login)
        except (OSError, ValueError, Stop) as error:
            self.log(f"userland-mismatch: {error}")
            return "FAIL userland-mismatch"
        if installing:
            self.deployment_verified = True
            self.userland_mismatch = False
            self.deployment_stage = stage
            if self.rollback_plan:
                pad_resume.save(self.run / "deployed.json", {"sha": self.rollback_plan["sha"],
                                "stage": str(stage.relative_to(self.run))})
        try:
            for report in pad_gui_alive.pre_deploy_reports(self, identity, verified_at, folder / "crash-reports.log"):
                self.log(f"Boot 1: expected pre-deploy WindowServer crash report {report}")
        except (pad_gui_alive.GuiUnverified, OSError) as error:
            self.log(f"Boot 1: could not collect pre-deploy WindowServer crash reports ({error})")
        self.finish_deployment_boot(identity, folder, try_login=not login_attempted)
        return "DEPLOYED"

    def finish_deployment_boot(self, identity, folder, *, try_login=True):
        if self.bindfs_refresh_required:
            self.log("Bindfs views need a refresh. Deferring the panel and per-user checks until after the orderly reboot.")
        else:
            self.qualify_deployment_console(identity, folder, try_login=try_login)

    def qualify_deployment_console(self, identity, folder, *, try_login=True):
        self.pending_login_items = None
        log = folder / "agents.log"
        if not at_login_window(self, identity.session, log):
            return False
        attempted = try_login and bool(self.args.login_secret)
        if attempted and login_with_retry(self, identity.session, log):
            self.ensure_keep_awake(log)
            return True
        if not self.args.login_secret:
            self.log("Keyboard login not requested.")
        self.pending_login_items = []
        return attempted

    def qualify_boot(self, identity, esp, folder, changes, manifest_matches, *, after_deploy=False):
        self.pending_login_items = None
        if self.check_resume_stage and folder.parent == self.run:
            self.verify_resume_stage(folder / "ssh.log")
        if self.resume_number == 1 and self.deployment_verified and not after_deploy and folder.parent == self.run:
            # The original deployment succeeded in this session.
            self.finish_deployment_boot(identity, folder)
            return "DEPLOYED"
        if changes and not manifest_matches:
            return self.deploy_boot(identity, changes, folder)
        deadline = pad_gui_alive.monotonic() + pad_gui_alive.GUI_TIMEOUT
        userland_verified = False
        differing_files = []
        self.remote_deadline = deadline
        try:
            userland_verified = verify_live(self, self.expected_userland, esp.cdhashes,
                                           folder / "userland-verify.log", differing_files)
        except (OSError, ValueError, Stop) as error:
            self.log(f"userland-mismatch: {error}")
        finally:
            self.remote_deadline = None
        if folder.parent == self.run and (userland_verified or differing_files):
            self.userland_mismatch = bool(differing_files)
        if changes and not userland_verified:
            return self.deploy_boot(identity, changes, folder)
        login_attempted = False
        if after_deploy and self.bindfs_refresh_required and userland_verified and self.args.login_secret:
            login_attempted = self.qualify_deployment_console(identity, folder)
            if login_attempted:
                deadline = pad_gui_alive.monotonic() + pad_gui_alive.GUI_TIMEOUT
        receipt = {"pad": self.args.pad, "boot": identity.epoch, "boot_session": identity.session,
                   "directory": str(esp.directory), "sha256": esp.sha}
        if not esp.record:
            receipt["backup"] = str(esp.image)
        (folder / "gui-esp.json").write_text(json.dumps(receipt) + "\n")
        self.gui_verified_session = None
        try:
            pad_gui_alive.verify_gui_alive(self, identity, esp.cdhashes, folder / "gui.log", deadline,
                                           check_boot=self.check_boot_fastboot)
            # The Aqua check may lean on this panel evidence for a dark login window.
            self.gui_verified_session = identity.session
        except pad_gui_alive.GuiDead as error:
            return f"FAIL gui-dead ({error})"
        except (pad_gui_alive.GuiUnverified, OSError, subprocess.SubprocessError) as error:
            return f"FAIL gui-unverified ({error})"
        if not userland_verified:
            return "FAIL userland-mismatch"
        log = folder / "agents.log"
        try_login = bool(self.args.login_secret) and not login_attempted
        try:
            if after_deploy:
                stage = self.deployment_stage if folder.parent == self.run else None
                mode = "after-login" if login_attempted and self.pending_login_items is None else "check"
                if not try_login and at_login_window(self, identity.session, log):
                    mode = "manual"
                self.pending_login_items = check_deployed_agents(self, stage or folder.parent / "userland", identity, log,
                                                                 mode=mode, try_login=try_login)
            elif try_login or at_login_window(self, identity.session, log):
                # No deployment archive on an unchanged install. Pin the stage to the
                # preflight manifest and the installer digest in its checksum table.
                result = self.remote(f"/bin/cat {STAGE}/SHA256SUMS", log)
                require(result.returncode == 0, "Cannot read installed stage checksums")
                manifest = (self.run / "installed-manifest.tsv").read_text()
                self.pending_login_items = check_agents(self, manifest, result.stdout, identity, log,
                                                       mode="manual", try_login=try_login)
        except (OSError, ValueError, Stop) as error:
            self.log(f"userland-mismatch: {error}")
            return "FAIL userland-mismatch"
        # Release-specific GUI gates also consume this verdict. Finish them
        # before monitor_boot publishes the pending items for this boot.
        return "PASS"

    def wait_for_boot_guard(self):
        deadline = time.monotonic() + self.reboot_min_uptime
        if self.reboot_min_uptime:
            self.log(f"Waiting {self.reboot_min_uptime} s of boot-guard settling time before the orderly reboot")
        while (remaining := deadline - time.monotonic()) > 0:
            self.check_boot_fastboot()
            time.sleep(min(max(1, self.poll), 5, remaining))

    def monitor_boot(self, root, number, esp, previous, changes, *, manifest_matches, after_deploy):
        folder = root / f"boot-{number:02d}"
        retry_session = self.resume_identity if number == self.resume_number and root == self.run else None
        if number == self.resume_number and folder.exists():
            # Keep the stopped boot and all earlier attempts at their logged paths.
            attempt = 1
            while (root / f"boot-{number:02d}-retry-{attempt}").exists():
                attempt += 1
            folder = root / f"boot-{number:02d}-retry-{attempt}"
        folder.mkdir()
        final_boot = after_deploy or number == self.args.boots
        reboot_log = root / "macos-reboot.log"
        outcome, identity = "TIMEOUT", None
        fastboot = stop = None
        with contextlib.ExitStack() as captures:
            captures.enter_context(self.capture_console(folder))
            try:
                if retry_session:
                    require(self.boot_identity(folder / "ssh.log") == retry_session,
                            "Stopped boot session changed before qualification")
                elif number == 1 or (self.resume_from_maintenance and number == self.resume_number):
                    self.reboot_maintenance()
                elif not after_deploy:
                    self.reboot_macos(reboot_log)
                elif self.needs_reboot_fallback(previous, reboot_log):
                    # Give the reset helper sole ownership of the console.
                    captures.close()
                    require(self.reset_to_abl("the reboot fallback", root / "reboot-console"),
                            "Reboot fallback could not reach ABL fastboot. See reboot-console.log.")
                    captures.enter_context(self.capture_console(folder))
                    self.reboot_fastboot()

                deadline = time.monotonic() + self.boot_timeout
                ssh_log = folder / "ssh.log"
                self.shot(folder, "after-reboot")
                while time.monotonic() < deadline:
                    self.check_boot_fastboot()
                    try:
                        candidate = self.boot_identity(ssh_log, min(10, deadline - time.monotonic()),
                                                       require_valid_response=True)
                    except pad_gui_alive.GuiUnverified as error:
                        self.maintenance_active = False
                        outcome = f"FAIL gui-unverified ({error}. See {ssh_log})"
                    else:
                        if candidate is not None and candidate != previous:
                            require(not retry_session or candidate == retry_session,
                                    "Stopped boot session changed during qualification")
                            identity = candidate
                            if root == self.run and self.rollback_plan:
                                pad_resume.save(folder / "resume.json", {
                                    "sha": esp.sha, "session": identity.session, "epoch": identity.epoch,
                                    "python": os.environ.get("PAD_INSTALL_PYTHON", ""),
                                    "panel": getattr(self.args, "check_pad2_panel", False)})
                            self.maintenance_active = False
                            self.check_boot_fastboot()
                            outcome = self.qualify_boot(identity, esp, folder, changes, manifest_matches,
                                                        after_deploy=after_deploy)
                            if outcome == "PASS" and self.pending_login_items is not None:
                                outcome = PENDING_LOGIN
                            break
                    time.sleep(self.poll)
                self.check_boot_fastboot()
                if outcome == "DEPLOYED" or (outcome in PASSED and not final_boot):
                    self.wait_for_boot_guard()
                elif outcome == "PASS":
                    self.final_state(root / "final-ssh.log")
                if outcome in (*PASSED, "DEPLOYED") and self.pending_login_items is not None:
                    require(self.boot_identity(ssh_log) == identity, "macOS boot changed after login window verification")
            except BootFastboot as error:
                fastboot = error
            except (Stop, OSError, subprocess.SubprocessError) as error:
                stop = error
                try:
                    self.check_boot_fastboot()
                except BootFastboot as returned:
                    fastboot = returned
                if outcome != "PASS" or self.pending_login_items is not None:
                    outcome = f"FAIL boot ({error})"
            self.shot(folder, "fail" if fastboot else outcome.split()[0].lower())

        if not fastboot:
            try:
                self.check_boot_fastboot()
            except BootFastboot as error:
                fastboot = error

        if not fastboot and (stop or not (outcome in (*PASSED, "DEPLOYED") or outcome.startswith("FAIL gui-unverified"))):
            self.dump_retained_console(folder)
            try:
                self.check_boot_fastboot()
            except BootFastboot as error:
                fastboot = error
        if fastboot:
            self.log(str(fastboot))
            outcome = f"FAIL fastboot ({fastboot})" if identity is not None else "FROZE"
        label = "Boot" if root == self.run else "Rollback boot"
        self.log(f"{label} {number}: {outcome}")
        if outcome == "DEPLOYED" and self.pending_login_items is not None:
            self.log(f"{label} {number}: {PENDING_LOGIN} awaiting a console session.")
        elif outcome == PENDING_LOGIN and final_boot:
            items = ", ".join(self.pending_login_items) or "console session"
            self.log(f"{PENDING_LOGIN} pending per-user items: {items}. "
                     f"After login run: sudo sh {STAGE}/install.sh --check")
        (folder / "outcome").write_text(outcome + "\n")
        if stop and not fastboot:
            raise stop
        return outcome, identity

    @staticmethod
    def retryable_gate(outcome):
        return outcome.startswith(("FAIL gui-unverified", "FAIL gui-dead")) or outcome == "FAIL userland-mismatch"

    def print_rollback(self):
        if not self.rollback_plan:
            self.log("No pre-install backup is available from this run.")
            return
        self.log("Rollback command: " + self.recovery_command("--rollback"))

    def boot_series(self, esp, changes, manifest_matches):
        previous = self.resume_previous
        deployed = self.deployment_verified and (self.resume_number or 1) > 1
        for number in range(self.resume_number or 1, max(2, self.args.boots) + 1):
            try:
                outcome, previous = self.monitor_boot(self.run, number, esp, previous, changes if number == 1 else None,
                                                       manifest_matches=manifest_matches, after_deploy=deployed)
            except Stop:
                self.print_rollback()
                raise
            if outcome == "DEPLOYED":
                deployed = True
                continue
            panel_rollback = (self.args.rollback_on_fail and self.rollback_plan
                              and outcome.startswith(LOGIN_WINDOW_PANEL_FAILURE))
            if outcome.startswith("FAIL gui-unverified") and not panel_rollback:
                if self.deployment_verified and self.rollback_plan and previous:
                    verify = self.resume_command()
                else:
                    script = Path(__file__).with_name("verify-gui-alive.sh")
                    verify = shlex.join([str(script), "--pad", self.args.pad, "--esp", str(esp.directory)])
                self.log("Automatic rollback skipped. Operator: review the boot logs and decide whether to retry "
                         f"verification. Retry command: {verify}")
                raise Stop(f"Boot {number}: {outcome}")
            if outcome not in PASSED:
                self.print_rollback()
                folder = self.run / f"boot-{number:02d}"
                in_abl = outcome == "FROZE" or outcome.startswith("FAIL fastboot")
                gui_failed = outcome.startswith("FAIL gui-dead") or panel_rollback
                if self.args.rollback_on_fail and self.rollback_plan and (in_abl or gui_failed):
                    if gui_failed:
                        require(self.reset_to_abl("automatic rollback", self.run / "rollback-console"),
                                "Automatic rollback could not reach ABL fastboot. See rollback-console.log.")
                    self.rollback(self.rollback_plan, failed_boot=folder)
                elif in_abl and not self.resume_number:
                    self.diagnose_abl(folder)
                elif self.deployment_verified and self.rollback_plan and previous and (
                    gui_failed or outcome == "FAIL userland-mismatch"
                ):
                    self.log("Retry command: " + self.resume_command())
                raise Stop(f"Boot {number}: {outcome}")
            if deployed or number == self.args.boots:
                return

    def resume_command(self):
        return self.recovery_command("--resume")

    def report_mismatch(self):
        if not self.userland_mismatch:
            return
        if not self.rollback_plan:
            if self.writer_candidate is None:
                return
            marker = r"^(?:\d\d:\d\d:\d\d )?ESP_WRITE_OK new=" + self.writer_candidate + r" backup="
            if not any(re.search(marker, pad_resume.text(self.run / name), re.M)
                       for name in ("esp-install.stdout", "esp-install.log")):
                return
        self.log("TABLET STATE: new ESP, old userland — resume or roll back now")
        self.log("Resume command: " + self.resume_command())
        self.log("Rollback command: " + self.recovery_command("--rollback"))

    def recovery_command(self, action):
        env = [f"{name}={os.environ[name]}" for name in ("PAD_INSTALL_PYTHON", "PAD_INSTALL_BOOT_TIMEOUT")
               if os.environ.get(name)]
        launcher = (Path(sys.modules["__main__"].__file__).resolve() if self.release_launcher is not None
                    else Path(__file__).with_name("pad-install.sh"))
        args = [str(launcher), "--pad", self.args.pad, action, str(self.run)]
        if self.args.login_secret:
            args.extend(["--login-secret", str(self.args.login_secret.resolve()), "--input-device", self.args.input_device])
        return shlex.join((["env", *env] if env else []) + args)

    def reboot_macos(self, log, *, fallback=False):
        result = self.remote("/sbin/reboot", log, timeout=15, sudo=True)
        if result.returncode not in (0, 124, 255):
            require(fallback, "macOS reboot command was rejected")
            self.log(f"Orderly reboot command exited {result.returncode}. Checking SSH before console fallback.")

    def needs_reboot_fallback(self, previous, log):
        self.log("Requesting orderly reboot after userland deployment")
        deadline = time.monotonic() + REBOOT_SSH_LOSS_TIMEOUT
        self.reboot_macos(log, fallback=True)
        while time.monotonic() < deadline:
            try:
                identity = self.boot_identity(log, min(10, deadline - time.monotonic()), require_valid_response=True)
            except pad_gui_alive.GuiUnverified:
                # SSH answered, but this response cannot confirm a reboot.
                identity = previous
            if identity is None:
                self.log("SSH disconnected after the orderly reboot request")
                return False
            if identity != previous:
                self.log("A new macOS boot session answered SSH after the orderly reboot request")
                return False
            time.sleep(max(0, min(self.poll, deadline - time.monotonic())))
        self.log(f"SSH did not disconnect within {REBOOT_SSH_LOSS_TIMEOUT} s. Using the console reboot fallback.")
        return True

    def reboot_fastboot(self):
        require(self.fb("reboot").returncode == 0, "ABL fastboot rejected the reboot. See fastboot.log.")
        deadline = time.monotonic() + self.maint_timeout
        while time.monotonic() < deadline:
            if not self.abl():
                return
            time.sleep(self.poll)
        raise Stop("ABL fastboot did not exit after the reboot. See fastboot.log.")

    def android_once(self):
        self.log("Booting one-shot Android before the macOS boot series")
        folder = self.run / "android-once"
        attempt = 0
        while folder.exists():
            attempt += 1
            folder = self.run / f"android-once-retry-{attempt}"
        folder.mkdir()
        with self.capture_console(folder):
            self.boot_android_once(folder)
        pad_resume.save(self.run / "android-complete.json", {"evidence": folder.name})

    def boot_android_once(self, folder):
        self.reboot_maintenance()
        log = folder / "adb.log"

        def adb(*args):
            return self.command([self.adb, "-s", self.unit.serial, *args], log, 8)

        deadline = time.monotonic() + self.boot_timeout
        while time.monotonic() < deadline:
            result = adb("shell", "getprop", "sys.boot_completed")
            if result.returncode == 0 and result.stdout.strip() == "1":
                self.maintenance_active = False
                break
            if self.abl():
                self.maintenance_active = False
                raise Stop("Fastboot returned before Android completed booting")
            time.sleep(self.poll)
        else:
            raise Stop("One-shot Android did not report boot completion over ADB")
        self.shot(folder, "android-up")
        result = adb("reboot", "bootloader")
        require(result.returncode == 0, "Android rejected the request to return to ABL")
        deadline = time.monotonic() + self.maint_timeout
        while time.monotonic() < deadline:
            if self.abl():
                self.preflight()
                self.open_maintenance()
                flag = self.ms(f"od -An -v -tx1 -j 73 -N 1 {NVMEM}")
                require(flag.returncode == 0 and flag.stdout.strip() in ("00", "a0"),
                        "The installed selector did not consume the Android one-shot")
                self.reset_sdam()
                return
            time.sleep(self.poll)
        raise Stop("Waiting for the one-shot Android return to ABL timed out")

    def final_state(self, log):
        deadline = time.monotonic() + self.boot_timeout
        while time.monotonic() < deadline:
            result = self.remote("/usr/bin/stat -f %Su /dev/console", log)
            user = result.stdout.strip()
            if result.returncode == 0 and re.fullmatch(r"[a-zA-Z0-9_.-]+", user) and user not in LOGIN_WINDOW_USERS:
                break
            self.check_boot_fastboot()
            time.sleep(self.poll)
        else:
            raise Stop("macOS responds to SSH, but no logged-in console user was observed")
        self.ensure_keep_awake(log)
        self.log(f"Final state verified: SSH up, console user {user}, caffeinate running")

    def ensure_keep_awake(self, log):
        result = self.remote(
            "/usr/bin/pgrep -x caffeinate >/dev/null || "
            "{ /usr/bin/nohup /usr/bin/caffeinate -dims </dev/null >/dev/null 2>&1 & /bin/sleep 1; }; "
            "/usr/bin/pgrep -x caffeinate", log)
        require(result.returncode == 0, "Unable to verify caffeinate on macOS")

    def verify_resume_stage(self, log):
        names = ("manifest.tsv", "SHA256SUMS")
        expected = [digest(self.deployment_stage / name) + "  " + name for name in names]
        result = self.remote(f"cd {STAGE} && /usr/bin/shasum -a 256 manifest.tsv SHA256SUMS", log, 30)
        require(result.returncode == 0 and result.stdout.splitlines() == expected, "Deployed stage metadata differs")
        self.check_resume_stage = False

    def resume_position(self, original, attempts, stage, sha):
        number = max(attempts, default=1)
        folder = attempts.get(number)
        outcome = pad_resume.text(folder / "outcome").strip() if folder else ""
        for n in range(1, number):
            earlier = pad_resume.text(attempts[n] / "outcome").strip()
            require(earlier in PASSED or (n == 1 and earlier == "DEPLOYED" and stage),
                    f"Boot {n} did not qualify")
        last = 2 if stage else self.args.boots
        require(number <= last, "Unexpected boot number for this install")
        if outcome == "DEPLOYED" or (outcome in PASSED and number < last):
            require(outcome != "DEPLOYED" or (stage and number == 1), "Missing verified userland deployment")
            number += 1
            folder = None
        elif outcome in PASSED:
            require((original / "install-intent.json").is_file() or any(" STOP:" in line for line in
                    pad_resume.text(original / "run.log").splitlines()[-1:]),
                    f"Run did not stop at a retryable gate: {outcome}")
        elif outcome:
            require(self.retryable_gate(outcome) or outcome in ("TIMEOUT", "FROZE")
                    or outcome.startswith(("FAIL boot", "FAIL fastboot")), f"Unknown boot outcome: {outcome}")
        elif folder and (folder / "outcome").exists() and not (original / "install-intent.json").exists():
            raise Stop("Empty outcome did not identify a retryable gate")

        previous = pad_resume.boot_identity(attempts.get(number - 1), sha, BOOT_UUID)
        identity = pad_resume.boot_identity(folder, sha, BOOT_UUID, previous)
        failed_identity_probe = outcome.startswith("FAIL gui-unverified (SSH answered without a valid macOS boot identity")
        if folder and self.retryable_gate(outcome) and not failed_identity_probe:
            require(identity is not None, "Missing or ambiguous stopped boot identity")
        return number, identity, previous, outcome

    def recover_boot_transition(self, esp, plan, mismatch):
        # There is no pinned macOS identity across an interrupted reboot. Read
        # back the candidate from the selected unit before touching userland.
        self.configure()
        if not self.maintenance_ready():
            require(self.reset_to_abl("resume readback", self.run / "resume-console"),
                    "Cannot reach the selected unit for resume ESP readback")
            self.preflight()
            self.open_maintenance()
        self.maintenance_active = True
        command = (f"dd if=/dev/sda bs=4096 skip={self.unit.esp_lba} count={self.unit.esp_mib * MIB // 4096} "
                   "2>/dev/null | /bin/busybox sha256sum")
        readback = self.ms(command, 600)
        require(readback.returncode == 0 and re.search(r"^" + esp.sha + r"  -$", readback.stdout, re.M),
                "Current ESP differs from the verified install or could not be read. Resume stopped before deployment")
        self.rollback_plan, self.userland_mismatch = plan, mismatch
        self.log("Resume ESP readback verified.")
        if self.args.once_android:
            flag = self.ms(f"od -An -v -tx1 -j 73 -N 1 {NVMEM}")
            require(flag.returncode == 0 and flag.stdout.strip() in ("00", "a0", "a1"),
                    "Unrecognized Android one-shot selector during resume")
            self.reset_sdam(flag.stdout.strip() != "a1")
            self.android_once()
        else:
            self.reset_sdam()
        self.resume_from_maintenance = True

    def resume_payload(self, esp, config, mismatch):
        directory = config["userland"]
        pin = config.get("deployment_sha256")
        if not directory and not mismatch:
            return None
        if not pin:
            release, _ = published_release(esp.sha)
            release = release or esp.record.get("c179_userland", {})
            if release.get("deployment"):
                path = (esp.directory / release["deployment"]).resolve()
                if mismatch and not directory:
                    directory = path.parent
                if directory and Path(directory) / "deployment.tsv" == path:
                    pin = release["deployment_sha256"]
        if not directory:
            return None
        rows = deployment(Path(directory), expected_sha=pin)
        validate_deployment(self.expected_userland, rows)
        return rows

    def resume(self):
        original = self.args.resume.resolve()
        require(not any((original / name).exists() for name in ("rollback-started.json", "esp-rollback.stdout", "rollback")),
                "A rollback was already attempted")
        require(not (original / "install-complete.json").exists(), "Run did not stop at a retryable gate: already complete")
        plan = pad_resume.esp_receipt(original, self.args.pad, SHA)
        image = Path(plan["image"])
        require(image.is_absolute() and image.name == "esp.img", "Invalid candidate image path")
        self.args.esp = image.resolve().parent
        attempts = pad_resume.boot_attempts(original)
        stage = pad_resume.deployed_stage(original, plan["sha"])
        config = pad_resume.configuration(original, image, self.args.pad, attempts, stage)
        require(config.get("sha", plan["sha"]) == plan["sha"], "Install intent differs from the verified write")
        binding = config["python"]
        require(binding == os.environ.get("PAD_INSTALL_PYTHON", ""),
                f"Resume requires the original installer launcher (PAD_INSTALL_PYTHON={binding!r})")
        if Path(binding).name == "with-bindings":
            launcher = self.release_launcher or Path(sys.modules["__main__"].__file__).resolve()
            require(launcher == Path(binding).resolve(),
                    "Invoke pad-install.sh with the original release bindings")
        if config["panel"]:
            require(hasattr(self.args, "check_pad2_panel"), "Resume requires production panel gate support")
            self.args.check_pad2_panel = True
        self.args.boots = config["boots"]
        require(type(self.args.boots) is int and self.args.boots >= 1, "Invalid original boot count")
        number, identity, previous, outcome = self.resume_position(original, attempts, stage, plan["sha"])
        matches = config["manifest_matches"]
        log = self.run / "resume-check.log"
        self.fastboot = executable("PAD_INSTALL_FASTBOOT", "fastboot")
        self.configure_boot()
        current = self.boot_identity(log)
        if identity and current and current != identity:
            raise Stop("The selected unit is no longer in the stopped boot session")
        self.log(f"Resuming {original} at boot {number}. Checks: {log}")
        self.run = original
        self.resume_number = number
        mismatch = not stage and (not matches or outcome == "FAIL userland-mismatch")
        if current and current in (identity, previous):
            self.rollback_plan, self.userland_mismatch = plan, mismatch
        common = load_module(self.repo / "tooling/persist/common.py", "piano_esp_common")
        esp = read_esp(self.args.esp, self.unit, common)
        require(esp.sha == plan["sha"], "Candidate ESP differs from the verified write")
        self.expected_userland = expected_userland(esp, pad=self.args.pad)
        self.require_verified_ram(esp, common)
        if esp.window > common.OLD_DARWINBOOT_WINDOW_MAX:   # the installed FD needs darwinboot/0001 for any request above 8 GiB
            self.env["PIANO_BOOT_FD_RAM_WINDOW"] = "1"
        if identity and current == identity:
            self.resume_identity = identity
        elif previous and current == previous:
            self.resume_previous = previous
        else:
            self.args.once_android = (config["once_android"] and not attempts
                                      and not (original / "android-complete.json").is_file())
            self.recover_boot_transition(esp, plan, mismatch)
        self.rollback_plan = plan
        self.deployment_stage = stage
        self.deployment_verified = stage is not None
        if stage:
            self.bindfs_refresh_required = bindfs_refresh_required(pad_resume.text(stage / "ssh.log"))
        self.userland_mismatch = mismatch
        rows = None
        if number == 1 and not stage:
            rows = self.resume_payload(esp, config, mismatch)
            # A partial apply can leave matching live files on a stale view.
            # Retry the archive so the apply can report the boot's refresh status.
            if rows and any((root / "deployment.tar").is_file() for root in pad_resume.deployment_stages(original)):
                matches = False
        self.check_resume_stage = stage is not None
        if stage and not self.resume_from_maintenance:
            self.verify_resume_stage(log)
        self.log(f"Resuming boot {number} with " + ("verified deployment." if stage else "live userland qualification."))
        self.boot_series(esp, rows, matches)
        pad_resume.save(original / "install-complete.json", {"sha": esp.sha})

    def require_verified_ram(self, esp, common):
        """An ESP of a RAM profile no unit ever verified (8g, 12g: tooling/adt/ram_profiles.py) is written only on purpose:
        --unverified-ram, and the run log says so. 16g and a window of no profile are as before."""
        row = common.ram_profiles().get(common.ram_profile_of_window(esp.window))
        if row is not None and not row.measured:
            require(self.args.unverified_ram,
                    f"ESP RAM profile {row.name} was never verified on a real unit: --unverified-ram installs it anyway")
            self.log(f"RAM profile {row.name}: NOT verified on a real unit (--unverified-ram): DDR run to {row.run_top:#x}, "
                     f"window {row.window_mib} MiB")

    def execute(self):
        self.log(f"Run folder: {self.run}")
        if self.args.login_secret:
            read_login_secret(self.args.login_secret)
            require((self.repo / "tooling/native/piano-input.py").is_file(), "Missing piano-input.py keyboard helper")
        if self.args.resume:
            with self.locks():
                self.resume()
            return
        if self.args.repair_metadata:
            rows = deployment(self.args.userland)
            self.configure_ssh(needs_sudo=self.args.apply_metadata)
            with self.locks():
                repair_metadata(self, rows, self.args.apply_metadata)
            return
        self.configure()
        if self.args.rollback:
            with self.locks(), self.return_from_prewrite_stop():
                record = self.args.rollback / "rollback.json"
                plan = (json.loads(record.read_text()) if record.is_file()
                        else pad_resume.esp_receipt(self.args.rollback, self.args.pad, SHA))
                self.rollback(plan)
            return
        common = load_module(self.repo / "tooling/persist/common.py", "piano_esp_common")
        esp = read_esp(self.args.esp.resolve(), self.unit, common)
        self.expected_userland = expected_userland(esp, pad=self.args.pad)
        self.require_verified_ram(esp, common)
        if esp.window > common.OLD_DARWINBOOT_WINDOW_MAX:   # the installed FD needs darwinboot/0001 for any request above 8 GiB
            self.env["PIANO_BOOT_FD_RAM_WINDOW"] = "1"
        expected = self.args.expect_record
        expected_sha = None
        if expected is None and self.args.pad == "pad1":
            expected = PAD1_EXPECT
        if expected:
            expected = expected.resolve()
            record = json.loads(expected.read_text())
            require(isinstance(record.get("files"), dict) and record["files"],
                    "--expect-record must name the installed build record or an expected-files record")
            if self.unit.layout == "pad2":   # the profile writer matches build records by image name
                require(record.get("image"), "Pad2 requires a build record with an image name")
            image_header = record.get("image")
            expected_sha = record.get("sha256")
            if isinstance(image_header, dict):
                expected_sha = image_header.get("sha256", expected_sha)
            if expected_sha is not None:
                require(isinstance(expected_sha, str) and re.fullmatch(SHA, expected_sha.lower()),
                        f"--expect-record has an invalid image SHA-256: {expected}")
                expected_sha = expected_sha.lower()
        rows = deployment(self.args.userland) if self.args.userland else None
        if rows:
            validate_deployment(self.expected_userland, rows)
        ram_profile = common.ram_profile_of_window(esp.window)
        self.log(f"ESP {esp.sha}, {esp.modules} trust-cache modules, {esp.window // MIB} MiB RAM window"
                 + (f" ({ram_profile})" if ram_profile not in (None, "16g") else ""))
        trusted = sum(bool(item.cdhashes) for item in self.expected_userland.values())
        self.log(f"ESP userland manifest: {len(self.expected_userland)} live paths, {trusted} with CDHashes")
        with self.locks(), self.return_from_prewrite_stop():
            text = self.read_ssh_manifest(self.run / "preflight-ssh.log")
            if text is not None:
                self.log("macOS manifest read over SSH.")
            else:
                self.log("macOS manifest unavailable over SSH. Using the maintenance manifest.")
                self.maintenance_active = self.maintenance_ready(verify_serial=True)
            if expected_sha:
                self.check_expected_esp(expected, expected_sha)
            if text is not None:
                manifest_matches = self.userland_preflight(text, rows)
            if self.maintenance_active:
                self.log(f"Continuing from the existing maintenance RAM boot for {self.args.pad} ({self.unit.serial}).")
                self.extend_maintenance()
            else:
                require(self.reset_to_abl("installer preflight", self.run / "preflight-console"),
                        f"{self.args.pad} ({self.unit.serial}) is not in ABL fastboot after the USB console reset. "
                        "See preflight-console.log.")
                self.preflight()
                self.open_maintenance()
            if text is None:
                try:
                    text = maintenance_manifest(self, esp.seed, common)
                    error = None
                except (OSError, ValueError, struct.error) as failure:
                    error = str(failure)
                manifest_matches = self.userland_preflight(text, rows, error)
            self.userland_mismatch = not manifest_matches
            pad_resume.save(self.run / "install-intent.json", {
                "image": str(esp.image), "sha": esp.sha, "pad": self.args.pad,
                "userland": str(self.args.userland.resolve()) if rows else None,
                "deployment_sha256": digest(self.args.userland / "deployment.tsv") if rows else None,
                "manifest_matches": manifest_matches, "boots": self.args.boots, "once_android": self.args.once_android,
                "python": os.environ.get("PAD_INSTALL_PYTHON", ""), "panel": getattr(self.args, "check_pad2_panel", False)})
            self.write_esp(esp.image, esp.sha, expected)
            self.prewrite_safe = False
            self.reset_sdam(self.args.once_android)
            if self.args.once_android:
                try:
                    self.android_once()
                except Stop:
                    self.print_rollback()
                    raise
            self.boot_series(esp, rows, manifest_matches)
            pad_resume.save(self.run / "install-complete.json", {"sha": esp.sha})

    def verify_current_gui(self):
        self.log(f"Run folder: {self.run}")
        self.configure_ssh(needs_sudo=True)
        common = load_module(self.repo / "tooling/persist/common.py", "piano_esp_common")
        folder = self.run / "boot-01"
        folder.mkdir()
        log = folder / "gui.log"
        with self.locks():
            try:
                esp = read_esp(self.args.esp.resolve(), self.unit, common) if self.args.esp else None
                deadline = pad_gui_alive.monotonic() + pad_gui_alive.GUI_TIMEOUT
                end = deadline + pad_gui_alive.GUI_GRACE
                ssh_log = folder / "ssh.log"
                reason = "no macOS SSH boot identity"
                boot = None
                backoff = 2
                while pad_gui_alive.monotonic() < end:
                    try:
                        boot = self.boot_identity(ssh_log, min(10, end - pad_gui_alive.monotonic()),
                                                  require_valid_response=True)
                    except pad_gui_alive.GuiUnverified as error:
                        reason = str(error)
                    if boot is not None:
                        break
                    pause = min(backoff, end - pad_gui_alive.monotonic())
                    if pause > 0:
                        pad_gui_alive.sleep(pause)
                    backoff = min(2 * backoff, pad_gui_alive.FRAME_INTERVAL)
                if boot is None:
                    raise pad_gui_alive.GuiUnverified(f"{reason}. See {ssh_log}")
                if esp is None:
                    runs = f"*-{self.args.pad}-*"
                    receipts = [*self.runs.glob(f"{runs}/boot-*/gui-esp.json"),
                                *self.runs.glob(f"{runs}/rollback/boot-*/gui-esp.json")]
                    for path in sorted(receipts, reverse=True):
                        receipt = json.loads(path.read_text())
                        session = receipt.get("boot_session")
                        same_boot = receipt["boot"] == boot.epoch if session is None else session == boot.session
                        if same_boot and receipt["pad"] == self.args.pad:
                            if "backup" in receipt:
                                esp = read_esp_image(Path(receipt["backup"]), receipt["sha256"], self.unit, common)
                            else:
                                esp = read_esp(Path(receipt["directory"]), self.unit, common)
                                require(esp.sha == receipt["sha256"], "ESP image differs from the verified install receipt")
                            break
                if esp is None:
                    raise pad_gui_alive.GuiUnverified("no verified ESP receipt for this boot. Supply --esp DIR for the booted image")
                pad_gui_alive.verify_gui_alive(self, boot, esp.cdhashes, log, deadline)
            except pad_gui_alive.GuiDead as error:
                self.log(f"FAIL gui-dead ({error})")
                return 1
            except (Stop, OSError, ValueError, TypeError, KeyError, struct.error, subprocess.SubprocessError) as error:
                self.log(f"FAIL gui-unverified ({error})")
                return 1
        self.log("PASS gui-alive")
        return 0


def parse_args():
    parser = argparse.ArgumentParser(prog="pad-install.sh", description=__doc__)
    parser.add_argument("--pad", required=True, choices=units())
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--esp", type=Path, metavar="DIR")
    action.add_argument("--resume", type=Path, metavar="RUN",
                        help="continue deployment or boot qualification after a verified ESP write")
    action.add_argument("--rollback", type=Path, metavar="RUN")
    action.add_argument("--repair-metadata", action="store_true", help="preview repair of a booted tablet's userland stage")
    parser.add_argument("--userland", type=Path, metavar="DIR")
    parser.add_argument("--login-secret", type=Path, metavar="FILE",
                        help="read the manual-login password from FILE for keyboard input")
    parser.add_argument("--input-device", metavar="DEV", help="piano-input keyboard port for --login-secret")
    parser.add_argument("--ack-userland-mismatch", metavar="REASON",
                        help="log an override of the pre-write manifest comparison")
    parser.add_argument("--apply-metadata", action="store_true", help="apply the printed metadata repair plan")
    parser.add_argument("--boots", type=int, default=1,
                        help="boot count for unchanged userland (default 1); deployments qualify on boot 2")
    parser.add_argument("--expect-record", type=Path, metavar="JSON")
    parser.add_argument("--once-android", action="store_true")
    parser.add_argument("--rollback-on-fail", action="store_true")
    parser.add_argument("--unverified-ram", action="store_true",
                        help="install an ESP of the 8g or 12g RAM profile: neither was ever verified on a real unit "
                             "(tooling/adt/ram_profiles.py); the run log records it")
    args = parser.parse_args()
    if (args.login_secret is None) != (args.input_device is None) or args.input_device == "":
        parser.error("--login-secret FILE and --input-device DEV must be supplied together")
    if args.login_secret is not None:
        if args.repair_metadata:
            parser.error("keyboard login is a boot qualification option")
        if not args.login_secret.is_file() or not os.access(args.login_secret, os.R_OK):
            parser.error("--login-secret requires a readable file")
        args.login_secret = args.login_secret.resolve()
    if args.boots < 1:
        parser.error("--boots must be at least 1")
    if args.ack_userland_mismatch is not None and (
        not args.esp or not args.ack_userland_mismatch.strip()
        or any(not char.isprintable() for char in args.ack_userland_mismatch)
    ):
        parser.error("--ack-userland-mismatch requires --esp and a nonempty single-line reason")
    if args.rollback and (args.userland or args.expect_record or args.once_android or args.rollback_on_fail or args.unverified_ram
                          or args.boots != 1):
        parser.error("--rollback takes only --pad and the original run folder")
    if args.resume and (args.userland or args.expect_record or args.once_android or args.rollback_on_fail or args.boots != 1):
        parser.error("--resume takes the original run folder and boot login options")
    if args.apply_metadata and not args.repair_metadata:
        parser.error("--apply-metadata requires --repair-metadata")
    if args.repair_metadata and (
        not args.userland or args.expect_record or args.once_android or args.rollback_on_fail or args.boots != 1
    ):
        parser.error("--repair-metadata requires --userland DIR and runs independently of ESP and boot options")
    return args


def main(*, verify=False, verify_gui=False, release_launcher=None):
    run = None
    stopping = False

    def interrupted(_signal, _frame):
        nonlocal stopping
        if not stopping:
            stopping = True
            raise Interrupted

    handlers = {sig: signal.getsignal(sig) for sig in INTERRUPT_SIGNALS}
    try:
        for sig in handlers:
            signal.signal(sig, interrupted)
        if verify_gui:
            parser = argparse.ArgumentParser(prog="verify-gui-alive.sh", description="Verify the booted macOS GUI over SSH")
            parser.add_argument("--pad", required=True, choices=units())
            parser.add_argument("--esp", type=Path, metavar="DIR",
                                help="verified host copy of the booted ESP, if this boot has no installer receipt")
            run = Install(parser.parse_args(sys.argv[2:]))
            return run.verify_current_gui()
        if verify:
            parser = argparse.ArgumentParser(prog="verify-live-userland.sh", description="Verify live ESP userland over SSH")
            parser.add_argument("--pad", required=True, choices=units())
            parser.add_argument("--esp", required=True, type=Path, metavar="DIR")
            run = Install(parser.parse_args(sys.argv[2:]))
            run.log(f"Run folder: {run.run}")
            common = load_module(run.repo / "tooling/persist/common.py", "piano_esp_common")
            esp = read_esp(run.args.esp.resolve(), run.unit, common)
            expected = expected_userland(esp, pad=run.args.pad)
            run.configure_ssh(needs_sudo=live_scan_needs_root(expected.values()))
            with run.locks():
                log = run.run / "userland-verify.log"
                identity = run.boot_identity(log)
                good = identity is not None and verify_live(run, expected, esp.cdhashes, log)
                if identity is None or run.boot_identity(log) != identity:
                    run.log("userland-mismatch: no stable macOS SSH boot identity")
                    good = False
            run.log("PASS" if good else "FAIL userland-mismatch")
            return 0 if good else 1
        run = Install(parse_args())
        run.release_launcher = release_launcher
        run.execute()
    except STOP_ERRORS as error:
        message = f"STOP: {error if not isinstance(error, KeyboardInterrupt) else 'interrupted'}"
        if run:
            run.log(message)
            run.report_mismatch()
        else:
            print(message, file=sys.stderr)
        return 1
    finally:
        for sig, handler in handlers.items():
            signal.signal(sig, handler)
    return 0


if __name__ == "__main__":
    sys.exit(main(verify=sys.argv[1:2] == ["verify-live"], verify_gui=sys.argv[1:2] == ["verify-gui"]))
