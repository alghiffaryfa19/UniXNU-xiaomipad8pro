from argparse import Namespace
import contextlib
from dataclasses import replace
from datetime import datetime
import grp
import hashlib
import io
import json
import os
from pathlib import Path
import pwd
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from unittest.mock import Mock, patch
from zoneinfo import ZoneInfo

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import pad_install
from pad_install import (
    MAILBOX_SIZE, MIB, NVMEM, PAD1_GPT, RAM_WINDOW, UNITS, Install, Stop, main, module_count, sdam_command, verify_live,
)
from pad_userland import APPLY, HASH_STAGE, File, checksum_text, deployment, merge_stage, read_login_secret, repair_stage
from pad_userland_gate import ADRENO_ADDON, ADRENO_FRAMEWORKS

HERE = Path(__file__).resolve().parent
TARGET = "/usr/local/bin/piano-test"
CAPTURE = HERE / "fixtures/pad2-userland"
NATIVE_PATH = "files/gpu-nativeadrenometal/Contents/MacOS/NativeAdrenoMetal"
NATIVE_DEST = "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
NATIVE_NEW = "7d115c8cfd1df4e5dc9fdd7354319838989ede5b8f15c252dcc171f15c746983"
GL_CDHASH = "67d87431510c7a08b4cb5b39408c11f76b80482c"
ZINIT_CDHASH = "4aee917090b02a10bb294b163dd9776864ebfdc2"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def cache(count):
    offset = 4 + 4 * count
    return (struct.pack("<I", count) +
            b"".join(struct.pack("<I", offset + i * 24) for i in range(count)) +
            struct.pack("<I16sI", 2, b"", 0) * count)


COMMON = """
import hashlib, importlib.util, json, struct, tomllib
from pathlib import Path
OLD_DARWINBOOT_WINDOW_MAX = 8192 << 20
# The real RAM SKU table (tooling/adt/ram_profiles.py): the installer's window gate is tested against it.
_spec = importlib.util.spec_from_file_location('ram_profiles', __RAM_PROFILES__)
_table = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_table)
def ram_profiles():
    return _table
def ram_profile_of_window(window):
    row = _table.of_window(window)
    return row.name if row else None
toml_loads = tomllib.loads
def trust_hashes(data):
    first = struct.unpack_from('<I', data, 4)[0]
    return {data[first + 24:first + 44]}
def fat32_read(image, expected_sha):
    with image.open('rb') as handle:
        if hashlib.file_digest(handle, 'sha256').hexdigest() != expected_sha:
            raise ValueError('ESP image SHA-256 differs from its record')
    cfg = json.loads(image.with_suffix('.fixture').read_text())
    count = cfg['count']
    offsets = [4 + 4 * count + 24 * i + (24 if i else 0) for i in range(count)]
    first = struct.pack('<I16sI', 2, b'', 1) + bytes.fromhex(cfg.get('cdhash', 'ab' * 20)) + bytes(4)
    data = struct.pack(f'<{count+1}I', count, *offsets) + first + struct.pack('<I16sI', 2, b'', 0) * (count - 1)
    return {'problems': [], 'sector_bytes': 4096, 'hidden_sectors': cfg['lba'], 'files': {
      'EFI/UniXNU/Payloads/k273/kernel.macho.trustcache': data,
      'EFI/UniXNU/Payloads/k273/kernel.macho.adt': adt_of(cfg),
      'EFI/UniXNU/unixnu.toml': b'[boot]\\ndefault="macos-27.3"\\n[[entry]]\\nid="macos-27.3"\\ntype="xnu"\\npath="Payloads/k273/kernel.macho"\\n'}}
def adt_of(cfg):
    # The ESP's ADT as make-piano-adt.py writes one for a RAM profile row: /chosen dram-base, dram-size and
    # darwinboot-memory-size, and /pram. The real ram_profiles reads them: the installer takes the window's row only when the
    # DRAM run and /pram are that row's too (window_profile).
    def node(props, children=()):
        out = struct.pack('<II', len(props), len(children))
        for name, value in props:
            out += name.encode().ljust(32, b'\\0') + struct.pack('<I', len(value)) + value + b'\\0' * (-len(value) % 4)
        return out + b''.join(children)
    q = lambda value: struct.pack('<Q', value)
    return node([('name', b'\\0')], [
        node([('name', b'chosen\\0'), ('dram-base', q(_table.RUN_BASE)), ('dram-size', q(cfg.get('dram') or 0x340000000)),
              ('darwinboot-memory-size', q(cfg['window']))]),
        node([('name', b'pram\\0'), ('reg', struct.pack('<QQ', cfg.get('pram') or 0xbffe00000, _table.PRAM_SIZE))])])
def adt_ram_window(adt):
    return _table.adt_facts(adt)['window']
""".replace("__RAM_PROFILES__", repr(str(HERE.parents[1] / "adt" / "ram_profiles.py")))
sys.path.insert(0, str(HERE.parents[1] / "adt"))
import ram_profiles  # noqa: E402  the RAM SKU table the installer reads through the repository's common.py


class InstallTests(unittest.TestCase):
    def setUp(self):
        self.sandbox = tempfile.TemporaryDirectory(prefix="fixture-", dir=HERE)
        self.addCleanup(self.sandbox.cleanup)
        self.root = Path(self.sandbox.name).resolve()
        self.repo = self.root / "repo"
        self.locks = self.root / "locks"
        self.locks.mkdir()
        self.runs = self.root / "runs"
        self.pad = "pad2"
        self.state = {"serial": UNITS[self.pad].serial, "mode": "abl"}
        self.esp = self.root / "ESP with spaces"
        self.esp.mkdir()
        self.image = self.esp / "esp.img"
        with self.image.open("wb") as image:
            image.truncate(MIB)
        self.digest = sha(self.image.read_bytes())
        self.backup = self.root / "original.img"
        self.backup.write_bytes(b"original".ljust(MIB, b"\0"))
        self.backup_sha = sha(self.backup.read_bytes())
        self.registry = self.root / "userland-records.json"
        self.head, self.tail = b"test head", b"test tail"
        self.units = {pad: replace(unit, esp_mib=1, gpt=(sha(self.head), sha(self.tail)))
                      for pad, unit in UNITS.items()}

        # The fake tablet is a set of real subprocesses, so these wall-clock deadlines also include host scheduling time.
        # Ten seconds leaves ample room on the four-vCPU CI runner; timeout_boot still exercises the real timeout path.
        self.env = dict(os.environ, TEST_PAD_ROOT=str(self.root), PAD_INSTALL_REPO=str(self.repo),
                        PAD_INSTALL_LOCK_DIR=str(self.locks), PAD_INSTALL_RUNS=str(self.runs),
                        PAD_INSTALL_PAD2_GPT_DIR=str(self.root / "test GPT"),
                        PIANO_GPT_DIR=str(self.repo / PAD1_GPT),
                        PAD_INSTALL_PAD2_PROFILE=str(self.root / "profile.json"),
                        PAD_INSTALL_SUDO_SECRET=str(self.root / "sudo.secret"),
                        PAD_INSTALL_PAD1_SSH_TARGET="leo@fake-tablet",
                        PAD_INSTALL_PAD2_SSH_TARGET="leo@fake-tablet", PAD_INSTALL_BOOT_TIMEOUT="10",
                        PAD_INSTALL_MAINT_TIMEOUT="10", PAD_INSTALL_POLL_SECONDS="0.01", PAD_INSTALL_REBOOT_UPTIME="0")
        self.env.pop("PAD_INSTALL_CONSOLE_DEVICE", None)
        # The mailbox protocol is under test, not the runner's cross-linker. A fresh CI checkout otherwise builds this
        # host tool first; a toolchain failure there masks the fake maintenance command's intended success or failure.
        reader = self.root / "mailbox-reader"
        reader.write_bytes(b"\x7fELF\x02fixture\0/dev/mem\0")
        self.env["PIANO_XNU_MAILBOX_READER"] = str(reader)
        for key, name in (("PAD_INSTALL_FASTBOOT", "fastboot"), ("PAD_INSTALL_ADB", "adb"),
                          ("PAD_INSTALL_SSH", "ssh"), ("PAD_INSTALL_CAMERA", "imagesnap"),
                          ("PAD_INSTALL_IFCONFIG", "ifconfig"), ("PAD_INSTALL_PING6", "ping6"),
                          ("PAD_INSTALL_USB_CONSOLE", "usb-console"), ("PIANO_MAINT_SHELL", "maint-shell.py"),
                          ("PAD_INSTALL_PAD2_WRITER", "writer2.py"), ("PAD_INSTALL_PAD1_WRITER", "writer1.py")):
            path = self.root / name
            shutil.copyfile(HERE / "fake-command.py", path)
            path.chmod(0o700)
            self.env[key] = str(path)
        self.write("repo/tooling/persist/common.py", COMMON)
        self.write("repo/tooling/native/xnu-log.py", '''import pathlib, struct, sys
assert sys.argv[1] == "decode"
raw = pathlib.Path(sys.argv[2]).read_bytes()
assert len(raw) == 0x700000
signature, start, size = struct.unpack_from("<4sII", raw)
assert signature == b"DBGC" and start == size
sys.stdout.buffer.write(raw[12:12+size])
''')
        self.write("repo/out/desk-dev/id_ed25519", "fake identity")
        self.write("profile.json", json.dumps({"serial": UNITS["pad2"].serial}))
        secret = self.write("sudo.secret", "fake-test-secret\n")
        secret.chmod(0o600)
        for directory, prefix in ((self.root / "test GPT", "gpt-v4"), (self.repo / PAD1_GPT, "final-gpt")):
            directory.mkdir(parents=True)
            (directory / f"{prefix}-head.bin").write_bytes(self.head)
            (directory / f"{prefix}-tail.bin").write_bytes(self.tail)
        for unit in self.units.values():
            target = f"repo/out/persistent/{unit.serial}/maint/prepared"
            self.write(target + ".img", "fake maintenance")
            self.write(target + ".json", json.dumps({"serial": unit.serial,
                       "identity": {"device_ip": unit.maint_host}, "prepared_sha256": sha(b"fake maintenance")}))

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def setup_image(self, count=40, window=RAM_WINDOW, lba=None, dram=None, pram=None):
        lba = self.units[self.pad].esp_lba if lba is None else lba   # a registry unit's: its ESP LBA, given by the test
        row = ram_profiles.of_window(window)
        if row and dram is None:   # a profile's window asks for its own DRAM run and /pram, as make-piano-adt.py writes them
            dram, pram = row.run, row.pram_base
        self.write("ESP with spaces/esp.fixture", json.dumps(
            {"count": count, "window": window, "lba": lba, "dram": dram, "pram": pram}))
        self.write("original.fixture", json.dumps({"count": 1, "window": 256 * MIB, "lba": lba}))
        self.write("ESP with spaces/esp.img.sha256", f"{self.digest}  {self.image}\n")
        self.stage_expected("test contents")
        self.register_rollback_userland("test contents")

    def register_rollback_userland(self, contents, dest=TARGET, links=None):
        payload = self.write("rollback-release/root" + dest, contents)
        manifest = self.write("rollback-release/deployment.tsv",
                              f"tablet_path\tsha256\tmode\towner\n{dest}\t{sha(payload.read_bytes())}\t0755\troot:wheel\n")
        self.registry.write_text(json.dumps({
            "links": links or {},
            "releases": [
                {"esp_sha256": [self.digest], "deployment": str(self.root / "userland/deployment.tsv"),
                 "deployment_sha256": "f" * 64},
                {"esp_sha256": [self.backup_sha], "deployment": str(manifest),
                 "deployment_sha256": sha(manifest.read_bytes())},
            ],
        }))
        return manifest

    def stage_expected(self, data, update_installed=True):
        path = "files/unit/piano-test"
        payload = self.write("userland/" + path, data)
        expected = f"unit\tfile\t1\t0755\troot\twheel\t{sha(payload.read_bytes())}\t{path}\t{TARGET}\t-\n"
        manifest = self.write("userland/manifest.tsv", expected)
        fixture = json.loads(self.image.with_suffix(".fixture").read_text())
        self.write("ESP with spaces/esp.json", json.dumps(
            {"ram_window": fixture["window"], "image": "esp.img", "sha256": self.digest,
             "userland": {"directory": "../userland", "manifest_sha256": sha(manifest.read_bytes())}}))
        if update_installed:
            self.write("manifest.tsv", expected)
            self.write("SHA256SUMS", checksum_text(
                {"manifest.tsv": sha(manifest.read_bytes()), "install.sh": "a" * 64, path: sha(payload.read_bytes())}))
            self.state["live_userland"] = {TARGET: ["-", sha(payload.read_bytes()), "-"]}

    def saved_rollback_plan(self):
        self.write("saved-install/rollback.json", json.dumps({
            "pad": self.pad, "image": str(self.image), "sha": self.digest,
            "backup": str(self.backup), "backup_sha": self.backup_sha,
        }))
        return self.root / "saved-install"

    def run_tool(self, *args, rollback=None, resume=False, repair=False, verify_gui=False, continue_run=None):
        if not resume and not continue_run:
            self.write("state.json", json.dumps(self.state))
        operation = ["--rollback", str(rollback)] if rollback else ["--esp", str(self.esp)]
        if continue_run:
            operation = ["--resume", str(continue_run)]
        if repair:
            operation = ["--repair-metadata"]
        argv = ["pad-install.sh", "--pad", self.pad, *operation, *map(str, args)]
        if verify_gui:
            argv = ["pad_install.py", "verify-gui", "--pad", self.pad, *map(str, args)]
        out = io.StringIO()
        base = time.monotonic()
        self.gui_sleeps = []
        clocks = []
        for module in ("pad_install", "pad_userland"):
            # Some timing tests install their own instrumented clock around run_tool; leave that outer fixture in charge.
            if isinstance(sys.modules[module].time, Mock):
                clocks.append(contextlib.nullcontext())
                continue
            pauses = []
            clock = Mock(wraps=time)
            clock.monotonic.side_effect = lambda pauses=pauses: time.monotonic() + sum(pauses)
            def pause(seconds, pauses=pauses, module=module):
                if module == "pad_install" and seconds == 0.02:
                    time.sleep(seconds)  # Console readiness is a real subprocess pipe, not a simulated device wait.
                    return
                # A 10 ms device poll is one fake subprocess, not 10 ms of host work. Advance a second per poll so a
                # negative 10 s boot case needs ten subprocesses, while a positive case still gets ten real attempts.
                pauses.append(seconds * (100 if module == "pad_install" and seconds < 0.02 else 1))
                time.sleep(0)  # Yield to a loaded host without making a simulated device wait consume wall time.
            clock.sleep.side_effect = pause
            clocks.append(patch(f"{module}.time", clock))
        real_run = subprocess.run
        def run_with_scheduling_allowance(*args, **kwargs):
            # Virtual polling must not shrink the REAL timeout of the fake subprocess it launches. Keep the round-two
            # ten-second scheduling allowance even after the simulated device deadline has nearly elapsed.
            if kwargs.get("timeout") is not None:
                kwargs["timeout"] = max(10, kwargs["timeout"])
            return real_run(*args, **kwargs)
        with contextlib.ExitStack() as stack:
            for context in (
                    patch.dict(os.environ, self.env, clear=True), patch("pad_install.UNITS", self.units),
                    patch("pad_userland_gate.LEGACY_RECORDS", self.registry),
                    patch("pad_install.maintenance_manifest", side_effect=lambda *args: self.maintenance_fixture()),
                    patch("pad_gui_alive.monotonic", side_effect=lambda: base + sum(self.gui_sleeps)),
                    patch("pad_gui_alive.sleep", side_effect=self.gui_sleeps.append),
                    patch("pad_install.subprocess.run", side_effect=run_with_scheduling_allowance),
                    *clocks, patch.object(sys, "argv", argv), contextlib.redirect_stdout(out)):
                stack.enter_context(context)
            rc = main(verify_gui=verify_gui)
        return rc, out.getvalue()

    def maintenance_fixture(self):
        if self.state.get("maintenance_manifest_unavailable"):
            raise ValueError("simulated maintenance manifest read failure")
        return (self.root / "manifest.tsv").read_text()

    def calls(self, name=None):
        file = self.root / "calls.jsonl"
        rows = [json.loads(line) for line in file.read_text().splitlines()] if file.is_file() else []
        return [row for row in rows if name is None or row[0] == name]

    def capture_index(self, folder, *, calls=None):
        return next(i for i, (name, args, *_) in enumerate(self.calls() if calls is None else calls)
                    if name == "usb-console" and "--send" not in args and Path(args[-1]).parent.name == folder)

    def console_command_index(self, command, calls):
        return next(i for i, (name, args, *_) in enumerate(calls)
                    if name == "usb-console" and "--send" in args and args[args.index("--send") + 1] == command)

    def run_folder(self):
        return max(Path(self.env["PAD_INSTALL_RUNS"]).iterdir(),
                   key=lambda path: path.stat().st_mtime_ns if path.is_dir() else 0)

    def use_usb_ssh(self, iface=None):
        prefix = f"PAD_INSTALL_{self.pad.upper()}_SSH"
        del self.env[f"{prefix}_TARGET"]
        self.env["PAD_INSTALL_BOOT_TIMEOUT"] = "10"
        if iface:
            self.env[f"{prefix}_IFACE"] = iface
        self.state.update(ssh_iface=iface or self.units[self.pad].ssh_iface,
                          ssh_addresses={"1": "fe80::c98:671c:abcd:1", "2": "fe80::1c36:8e49:abcd:2",
                                         "3": "fe80::c98:671c:abcd:3", "4": "fe80::1c36:8e49:abcd:4"})

    def layout_profile(self, serial, blocks):
        """A unit layout profile of BLOCKS (layout_pad2.py's default policy) for SERIAL: what layout_pad2.py --json
        completes and the operator fills the serial into."""
        out = self.root / f"layout-{blocks}-{serial or 'noserial'}.json"
        r = subprocess.run([sys.executable, "-B", str(HERE.parents[1] / "persist" / "layout_pad2.py"), "--blocks", str(blocks),
                            "--json", str(out)], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr)
        profile = json.loads(out.read_text())
        profile["serial"] = serial
        out.write_text(json.dumps(profile))
        return out

    def registry_record(self, serial, profile=None):
        """A registry record (PAD_INSTALL_UNITS) for SERIAL: its own `profile`, or its geometry written out."""
        record = {"serial": serial, "maint_host": "10.80.1.46", "ssh_iface": "en11",
                  "gpt": [sha(self.head), sha(self.tail)], "ram_run_top": 0xc00000000}
        if profile:
            record["profile"] = str(profile)
        else:
            record.update(esp_lba=90139648, esp_mib=1024, data_partition=[90401792, 34150395])
        return record

    def test_registry_profile_must_be_the_units_own(self):
        """A registry record for unit A naming unit B's profile (B's ESP LBA and Data span) is a Stop before any device
        call, and so are a profile that names no serial and a REFUSED detection (detect-unit.py keeps its layout); the
        unit's own profile gives the Unit its geometry."""
        self.pad, self.state["serial"] = "third", "aaaa0001"
        foreign = self.layout_profile("bbbb0002", 257933312)
        refused = self.layout_profile("aaaa0001", 32083968)
        refused.write_text(json.dumps({**json.loads(refused.read_text()), "verdict": "REFUSED",
                                       "checks": [{"what": "bootloader unlocked", "ok": False, "detail": "no"}]}))
        for bad, message in (
                (foreign, "the profile is unit bbbb0002's, not unit aaaa0001's"),
                (self.layout_profile("", 32083968), "the profile names no serial, so it cannot be taken for unit aaaa0001"),
                (refused, "a REFUSED detection (verdict REFUSED: bootloader unlocked: no)")):
            with self.subTest(profile=bad.name):
                self.env["PAD_INSTALL_UNITS"] = str(self.write("units.json", json.dumps(
                    {"third": self.registry_record("aaaa0001", bad)})))
                err = io.StringIO()
                with contextlib.redirect_stderr(err):
                    rc, output = self.run_tool()
                self.assertEqual(rc, 1, output)
                self.assertIn(f"STOP: registry unit 'third': {bad.name}: {message}", err.getvalue())
        self.assertFalse(self.calls())
        own = self.layout_profile("aaaa0001", 32083968)
        self.env["PAD_INSTALL_UNITS"] = str(self.write("units.json", json.dumps(
            {"third": self.registry_record("aaaa0001", own)})))
        with patch.dict(os.environ, self.env, clear=True):
            unit = pad_install.extra_units()["third"]
        self.assertEqual((unit.serial, unit.esp_lba, unit.esp_mib, unit.data_partition),
                         ("aaaa0001", 7827456, 2048, (8351744, 31557631 - 8351744 + 1)))   # the 128 GB table's esp and macos_data
        self.assertEqual((unit.layout, unit.profile), ("pad2", own))       # the kind and the profile travel with the Unit

    def registry_unit(self, label, serial, record, esp_mib):
        """A third unit from PAD_INSTALL_UNITS (its maintenance image written as setUp does for the reference units); the
        ESP image is ESP_MIB MiB, the size the registry record makes of the Unit."""
        self.pad, self.state["serial"] = label, serial
        self.env["PAD_INSTALL_UNITS"] = str(self.write("units.json", json.dumps({label: record})))
        self.env[f"PAD_INSTALL_{label.upper()}_SSH_TARGET"] = "leo@fake-tablet"
        self.write(f"repo/out/persistent/{serial}/maint/prepared.img", "fake maintenance")
        self.write(f"repo/out/persistent/{serial}/maint/prepared.json", json.dumps({"serial": serial,
                   "identity": {"device_ip": record["maint_host"]}, "prepared_sha256": sha(b"fake maintenance")}))
        with self.image.open("wb") as image:
            image.truncate(esp_mib * MIB)                               # sparse
        with self.image.open("rb") as image:
            self.digest = hashlib.file_digest(image, "sha256").hexdigest()

    def test_a_registry_unit_with_a_profile_installs_through_the_profile_writer(self):
        """P1-1: a third unit registered with its own unit layout profile is the pad2 kind whatever its label: the profile
        writer runs with THAT profile on its command line (never pad1's legacy writer, never the pad2 reference unit's
        profile), its maintenance boot is serial-checked, and its own serial is on every fastboot call."""
        own = self.layout_profile("aaaa0001", 32083968)
        self.registry_unit("third", "aaaa0001", self.registry_record("aaaa0001", own), esp_mib=2048)
        self.setup_image(lba=7827456)                                    # the 128 GB table's ESP: LBA 7827456, 2 GiB
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertEqual(self.calls("writer1"), [])
        call = self.calls("writer2")[0]
        self.assertEqual(call[2:], ["10.80.1.46", "1"])
        self.assertEqual(call[1][call[1].index("--profile") + 1], str(own))
        self.assertNotIn("--legacy-writer", call[1])
        self.assertNotIn(self.env["PAD_INSTALL_PAD2_PROFILE"], call[1])
        self.assertIn("androidboot.serialno=aaaa0001", self.calls("maint-shell")[0][1][0])
        self.assertTrue(all(call[1][:2] == ["-s", "aaaa0001"] for call in self.calls("fastboot")))
        self.assertFalse(list(self.locks.iterdir()))

    def test_a_registry_unit_with_its_geometry_written_out_keeps_the_pad1_writer(self):
        """A record without a profile (the fixed legacy layout's numbers written out) is the pad1 kind: the legacy cutover
        writer, as pad1 itself (the record's default window is the 16g one, so the writer gets the FD flag as pad2's does)."""
        self.registry_unit("third", "aaaa0001", {**self.registry_record("aaaa0001"), "esp_mib": 1}, esp_mib=1)
        self.setup_image(lba=90139648)
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertEqual(self.calls("writer2"), [])
        call = self.calls("writer1")[0]
        self.assertEqual(call[2:], ["10.80.1.46", "1"])
        self.assertEqual(call[1][call[1].index("--legacy-writer") + 1], str(HERE.parent / "esp-write.py"))

    def test_stock_esp_writer_commands_use_bundled_copies(self):
        env = {key: value for key, value in self.env.items() if not key.endswith("WRITER")}
        with patch.dict(os.environ, env, clear=True), patch("pad_install.UNITS", self.units):
            for pad in self.units:
                with self.subTest(pad=pad):
                    run = Install(Namespace(pad=pad, rollback=True))
                    run.configure()
                    self.assertEqual(run.env["PIANO_MAINT_HOST"], self.units[pad].maint_host)
                    for action in ("install", "rollback"):
                        command = run.writer_command(action)
                        self.assertEqual(command[2], HERE.parent / f"esp-write-{pad}.py")
                        self.assertEqual(command[-1], action)
                        if pad == "pad1":
                            self.assertEqual(command[command.index("--legacy-writer") + 1], HERE.parent / "esp-write.py")

    def test_pad2_two_boots_record_and_secret(self):
        self.setup_image()
        record = self.write("old record.json", json.dumps({"image": "old.img", "files": {"old": "private"}}))
        rc, output = self.run_tool("--boots", "2", "--expect-record", record)
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 2: PASS", output)
        self.assertEqual(output.count("GUI verified: WindowServer PID 420 stable for 60 s"), 2)
        self.assertEqual(self.gui_sleeps, [10] * 12)
        self.assertIn("console user leo, caffeinate running", output)
        self.assertIn("pad2 is already in ABL fastboot for installer preflight", output)
        self.assertFalse(any("--send" in args for _, args, *_ in self.calls("usb-console")))
        call = self.calls("writer2")[0]
        self.assertEqual(call[2:], ["10.80.1.46", "1"])
        self.assertIn(str(record), call[1])
        self.assertTrue(all(call[1][:2] == ["-s", "0c0d0093"] for call in self.calls("fastboot")))
        self.assertEqual(len(list(self.run_folder().glob("boot-*/console/kernel-port0.txt"))), 2)
        calls = self.calls()
        maintenance_reboot = next(i for i, (name, args, *_) in enumerate(calls)
                                  if name == "maint-shell" and args[0] == "sync; reboot -f")
        orderly_reboot = next(i for i, (name, args, *_) in enumerate(calls)
                              if name == "ssh" and args[-1].endswith("/sbin/reboot"))
        self.assertLess(self.capture_index("boot-01", calls=calls), maintenance_reboot)
        self.assertLess(self.capture_index("boot-02", calls=calls), orderly_reboot)
        self.assertEqual(len(list(self.run_folder().glob("boot-*/*.jpg"))), 4)
        for path in self.run_folder().rglob("*.log"):
            self.assertNotIn("fake-test-secret", path.read_text())
        self.assertFalse(list(self.locks.iterdir()))

    def test_pad1_dispatch_and_small_ram_window(self):
        self.pad = "pad1"
        self.state["serial"] = self.units[self.pad].serial
        self.use_usb_ssh()
        self.env["PIANO_BOOT_FD_RAM_WINDOW"] = "1"
        self.setup_image(window=8192 * MIB)
        record = self.write("pad1.json", json.dumps({"files": {"prior": "a" * 64}}))
        rc, output = self.run_tool("--expect-record", record)
        self.assertEqual(rc, 0, output)
        self.assertEqual(self.calls("writer1")[0][2:], ["192.168.88.2", None])
        self.assertIn("/dev/cu.usbmodemPIANO0A0B00C31", self.calls("usb-console")[0][1])
        self.assertEqual(self.calls("ping6")[0][1], ["-c", "2", "-I", "en8", "ff02::1"])

    def test_usb_ssh_rediscovers_changed_address_and_reuses_winner(self):
        self.setup_image()
        self.use_usb_ssh("en42")
        rc, output = self.run_tool("--boots", "2")
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 2: PASS", output)
        calls = [row[1] for row in self.calls("ssh")]
        old = "leo@fe80::c98:671c:abcd:1%en42"
        new = "leo@fe80::1c36:8e49:abcd:2%en42"
        probes = [args[-2] for args in calls if args[-1] == "true"]
        self.assertEqual(set(probes), {old, new, "leo@fe80::2%en42"})
        self.assertGreater(probes.count(new), 1)
        reboot = next(index for index, args in enumerate(calls) if args[-1].endswith("/sbin/reboot"))
        self.assertEqual(calls[reboot + 1][-2:], [old, "true"])
        identities = [args[-2] for args in calls if args[-1].startswith("/usr/sbin/sysctl -n kern.boottime ")]
        self.assertEqual(identities, [old, new])
        # One preflight attempt and one multicast discovery per boot. Subsequent
        # commands on each boot should use the cached winner.
        self.assertEqual(len(self.calls("ping6")), 3)

    def test_repo_console_can_be_a_nonexecutable_python_script(self):
        self.setup_image()
        path = self.write("repo/tooling/native/usb-console.py", (HERE / "fake-command.py").read_text())
        self.assertFalse(path.stat().st_mode & 0o111)
        del self.env["PAD_INSTALL_USB_CONSOLE"]
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertTrue(self.calls("usb-console"))

    def test_slot_and_battery_gates(self):
        self.setup_image()
        for var, value in (("battery-voltage", "3699"), ("slot-retry-count:a", "2"),
                           ("slot-successful:a", "no"), ("current-slot", "b"), ("slot-unbootable:a", "yes")):
            with self.subTest(var=var):
                self.state[var] = value
                rc, output = self.run_tool()
                self.assertEqual(rc, 1, output)
                del self.state[var]
        self.assertFalse(any("boot" in row[1] for row in self.calls("fastboot")))

    def test_only_scoped_fastboot_device_matches(self):
        self.setup_image()
        self.state["listed_serial"] = "0a0b00c3"
        rc, output = self.run_tool()
        self.assertEqual(rc, 1)
        self.assertIn("not in ABL fastboot", output)
        self.assertFalse(self.calls("writer2"))

    def test_same_unit_lock_and_live_legacy_job_refuse_before_device_io(self):
        self.setup_image()
        for name in ("piano-tablet.lock", "piano-tablet-0c0d0093.lock"):
            with self.subTest(name=name):
                lock = self.write(f"locks/{name}/owner", f"pool job pid={os.getpid()}\n").parent
                rc, output = self.run_tool()
                self.assertEqual(rc, 1)
                self.assertIn(f"Tablet lock is held: {lock}", output)
                self.assertEqual(list(self.locks.iterdir()), [lock])
                self.assertEqual((lock / "owner").read_text(), f"pool job pid={os.getpid()}\n")
                shutil.rmtree(lock)
        self.assertFalse(self.calls())

    def test_pidless_legacy_job_is_still_refused(self):
        self.setup_image()
        owner = self.write("locks/piano-tablet.lock/owner", "/fixture/pool/rounds/current\n")
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("legacy owner PID unavailable", output)
        self.assertEqual(list(self.locks.iterdir()), [owner.parent])
        self.assertFalse(self.calls())

    def test_stale_legacy_pid_does_not_block_or_remove_lock(self):
        self.setup_image()
        with subprocess.Popen([sys.executable, "-B", "-c", "pass"]) as dead:
            self.assertEqual(dead.wait(timeout=5), 0)
        pid_file = self.write("locks/piano-tablet.lock/pid", f"{dead.pid}\n")
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertIn("Ignoring stale legacy tablet lock", output)
        self.assertEqual(pid_file.read_text(), f"{dead.pid}\n")
        self.assertEqual(list(self.locks.iterdir()), [pid_file.parent])

    def test_legacy_installer_owner_uses_serial_locks(self):
        self.setup_image()
        legacy = self.write("locks/piano-tablet.lock/owner", f"pad-install pad1 pid={os.getpid()} run=/fixture\n")
        other = self.write("locks/piano-tablet-0a0b00c3.lock/owner", legacy.read_text())
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertEqual(set(self.locks.iterdir()), {legacy.parent, other.parent})
        self.assertEqual(legacy.read_text(), other.read_text())

    def test_different_units_can_install_concurrently(self):
        self.setup_image()
        ready = self.root / "pad1-ready"
        release = self.root / "pad1-release"
        runner = """
from pathlib import Path
import sys
from test_pad_install import InstallTests

fixture = InstallTests()
try:
    fixture.setUp()
    fixture.pad = 'pad1'
    fixture.env['PAD_INSTALL_LOCK_DIR'] = sys.argv[1]
    fixture.state.update(serial=fixture.units['pad1'].serial, hold_preflight=sys.argv[2:])
    fixture.setup_image()
    expected = fixture.write('prior.json', '{"files":{"prior":"fixture"}}')
    status, output = fixture.run_tool('--expect-record', expected)
    print(output)
    sys.exit(status)
finally:
    fixture.doCleanups()
"""
        with subprocess.Popen([sys.executable, "-B", "-c", runner, self.locks, ready, release],
                              cwd=HERE, env=dict(os.environ, PYTHONPATH=str(HERE.parent)),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as pad1:
            try:
                deadline = time.monotonic() + 5
                while not ready.exists() and pad1.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertTrue(ready.exists(), "Pad1 did not reach the first mocked SSH call")
                lock = self.locks / "piano-tablet-0a0b00c3.lock"
                self.assertEqual(list(self.locks.iterdir()), [lock])
                self.assertIn(f"pid={pad1.pid}", (lock / "owner").read_text())
                rc, output = self.run_tool()
                self.assertEqual(rc, 0, output)
                self.assertIn("Boot 1: PASS", output)
                self.assertIsNone(pad1.poll())
                self.assertEqual(list(self.locks.iterdir()), [lock])
            finally:
                release.touch()
                try:
                    output, _ = pad1.communicate(timeout=20)
                except subprocess.TimeoutExpired:
                    pad1.kill()
                    pad1.communicate(timeout=5)
                    raise
        self.assertEqual(pad1.returncode, 0, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertFalse(list(self.locks.iterdir()))

    def test_preflight_rejects_image_cap_wrong_unit_and_checksum(self):
        for options, message in (({"count": 41}, "41 modules"), ({"lba": 123}, "not built for LBA"),
                                 ({"window": 9000 * MIB}, "Unsupported DarwinBoot"),
                                 ({"window": 12288 * MIB}, "Unsupported DarwinBoot"),
                                 ({"window": 0}, "Unsupported DarwinBoot")):
            with self.subTest(options=options):
                self.setup_image(**options)
                rc, output = self.run_tool()
                self.assertEqual(rc, 1, output)
                self.assertIn(message, output)
        self.setup_image()
        with self.image.open("r+b") as handle:
            handle.write(b"changed")
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("ESP image SHA-256 differs", output)
        self.assertFalse(self.calls())

    def test_ram_profile_windows_need_the_unverified_flag_and_set_the_fd_flag(self):
        """8g and 12g (tooling/adt/ram_profiles.py) pass the window gate only with --unverified-ram; the log names the SKU, and the
        writer gets the FD flag exactly when the request is above the old DarwinBoot's 8 GiB (12g yes, 8g no)."""
        for name, flag in (("12g", "1"), ("8g", None)):
            row = ram_profiles.get(name)
            with self.subTest(sku=name):
                self.setUp()
                self.setup_image(window=row.owned)
                rc, output = self.run_tool()
                self.assertEqual(rc, 1, output)
                self.assertIn(f"ESP RAM profile {name} was never verified on a real unit", output)
                self.assertFalse(self.calls())
                rc, output = self.run_tool("--unverified-ram")
                self.assertEqual(rc, 0, output)
                self.assertIn(f"{row.window_mib} MiB RAM window ({name})", output)
                self.assertIn(f"RAM profile {name}: NOT verified on a real unit (--unverified-ram)", output)
                self.assertEqual(self.calls("writer2")[0][3], flag)
        self.assertEqual(RAM_WINDOW, ram_profiles.get("16g").owned, "the default window is the 16g row's")

    def test_ram_profile_must_fit_the_units_ddr_run(self):
        """A 16g ESP on a unit whose DDR run ends at the 12 GB top is refused with both tops named before anything is written;
        the 12g ESP fits it (still unverified on a unit), and the 8g one fits every unit."""
        self.units = {pad: replace(unit, ram_top=0xb00000000) for pad, unit in self.units.items()}
        self.setup_image()
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("ESP RAM profile 16g (DDR run to 0xc00000000) does not fit this unit's DDR run (top 0xb00000000)", output)
        self.assertFalse(self.calls())
        for name in ("12g", "8g"):
            with self.subTest(sku=name):
                self.setUp()
                self.units = {pad: replace(unit, ram_top=0xb00000000) for pad, unit in self.units.items()}
                self.setup_image(window=ram_profiles.get(name).owned)
                rc, output = self.run_tool("--unverified-ram")
                self.assertEqual(rc, 0, output)
                self.assertIn(f"RAM window ({name})", output)

    def test_esp_adt_must_be_one_sku(self):
        """P1-3: the RAM profile is read from the ADT's WHOLE geometry. On a 12 GB unit a 12g window over the 16 GB DRAM
        run and /pram (make-piano-adt.py --ram 16g --ram-window 0x23fc00000) passes the fit check by its window alone; it
        is refused before anything is written, and so is a 12g ADT whose /pram is another SKU's. The 12g ADT itself
        installs as before."""
        twelve, sixteen = ram_profiles.get("12g"), ram_profiles.get("16g")
        for dram, pram, text in (
                (sixteen.run, sixteen.pram_base,
                 f"a 12g window over another SKU's geometry: window {twelve.owned} is not 16g's 13308 MiB ({sixteen.owned:#x}); "
                 "the window is 12g's but the DRAM run is 16g's"),
                (twelve.run, sixteen.pram_base,
                 f"a 12g window over another SKU's geometry: /pram at {sixteen.pram_base} is not 12g's {twelve.pram_base:#x}")):
            with self.subTest(text=text):
                self.setUp()
                self.units = {pad: replace(unit, ram_top=0xb00000000) for pad, unit in self.units.items()}
                self.setup_image(window=twelve.owned, dram=dram, pram=pram)
                rc, output = self.run_tool("--unverified-ram")
                self.assertEqual(rc, 1, output)
                self.assertIn(f"STOP: ESP ADT: {text}", output)
                self.assertFalse(self.calls())
        self.setUp()
        self.units = {pad: replace(unit, ram_top=0xb00000000) for pad, unit in self.units.items()}
        self.setup_image(window=twelve.owned)                     # the 12g ADT: its own DRAM run and /pram
        rc, output = self.run_tool("--unverified-ram")
        self.assertEqual(rc, 0, output)
        self.assertIn("RAM window (12g)", output)

    def test_unit_without_a_ddr_top_takes_16g_and_needs_the_flag_for_another_sku(self):
        """A unit registered without a DDR top (Unit.ram_top None): the 16g ESP installs as no image was ever checked against
        a unit; another SKU still needs --unverified-ram."""
        for window, args, code, text in ((RAM_WINDOW, (), 0, "13308 MiB RAM window"),
                                         (ram_profiles.get("12g").owned, (), 1, "never verified on a real unit"),
                                         (ram_profiles.get("12g").owned, ("--unverified-ram",), 0, "RAM window (12g)")):
            with self.subTest(window=window // MIB, args=args):
                self.setUp()
                self.units = {pad: replace(unit, ram_top=None) for pad, unit in self.units.items()}
                self.setup_image(window=window)
                rc, output = self.run_tool(*args)
                self.assertEqual(rc, code, output)
                self.assertIn(text, output)

    def test_nested_builder_manifest_without_window_selects_darwinboot(self):
        self.setup_image()
        canonical = json.loads((self.esp / "esp.json").read_text())["userland"]
        (self.esp / "esp.json").unlink()
        self.write("ESP with spaces/manifest.json", json.dumps(
            {"image": {"path": "esp.img", "sha256": self.digest, "bytes": MIB}, "userland": canonical}))
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertIn("13308 MiB RAM window", output)
        self.assertEqual(self.calls("writer2")[0][3], "1")

    def test_esp_records_reject_wrong_byte_count_and_explicit_window(self):
        self.setup_image()
        nested = {"path": "esp.img", "sha256": self.digest, "bytes": MIB}
        for record, expected in (
            ({"image": {**nested, "bytes": MIB - 1}}, "byte length"),
            ({"image": {**nested, "sha256": "a" * 64}}, "checksum"),
            ({"image": nested, "ram_window": 256 * MIB}, "ADT RAM window differs"),
            ({"image": "esp.img", "sha256": self.digest, "ram_window": 256 * MIB}, "ADT RAM window differs"),
        ):
            with self.subTest(record=record):
                self.write("ESP with spaces/esp.json", json.dumps(record))
                rc, output = self.run_tool()
                self.assertEqual(rc, 1, output)
                self.assertIn(expected, output)
        self.assertFalse(self.calls())

    def test_pinned_gpt_mismatch_stops_early(self):
        self.setup_image()
        self.write("test GPT/gpt-v4-tail.bin", "wrong GPT")
        rc, output = self.run_tool()
        self.assertEqual(rc, 1)
        self.assertIn("GPT files do not match", output)
        self.assertFalse(self.calls())

    def test_freeze_saves_console_and_prints_replayable_rollback(self):
        self.setup_image()
        self.state["freeze_boot"] = 1
        rc, output = self.run_tool("--boots", "3")
        self.assertEqual(rc, 1)
        self.assertIn("Boot 1: FROZE", output)
        folder = self.run_folder()
        self.assertIn("last kernel line", (folder / "boot-01/console/kernel-port0.txt").read_text())
        self.assertIn("retained fixture panic", (folder / "boot-01/retained-kernel.log").read_text())
        self.assertEqual(json.loads((self.root / "state.json").read_text())["mode"], "abl")
        self.assertIn(f"--rollback {folder}", output)
        self.assertEqual(len(self.calls("writer2")), 1)
        self.assertFalse((folder / "boot-02").exists())
        # Control a distinct name because both invocations use this unittest's PID.
        self.env["PAD_INSTALL_RUNS"] = str(self.root / "rollback-runs")
        rc, output = self.run_tool(rollback=folder, resume=True)
        self.assertEqual(rc, 0, output)
        self.assertIn("Rollback verified. ESP and userland restored", output)
        self.assertEqual((self.run_folder() / "rollback/boot-02/outcome").read_text(), "PASS\n")
        self.assertEqual(len(self.calls("writer2")), 2)

    def test_freeze_auto_rollback_is_opt_in(self):
        self.setup_image()
        self.state["freeze_boot"] = 1
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1)
        self.assertIn("Rollback verified", output)
        self.assertEqual(len(self.calls("writer2")), 2)
        self.assertFalse(list(self.locks.iterdir()))

    def test_manual_rollback_resumes_after_esp_restore_and_reboots_with_gl_nam(self):
        self.setup_image()
        self.register_rollback_userland("GL NAM fixture", NATIVE_DEST)
        fixture = self.backup.with_suffix(".fixture")
        cfg = json.loads(fixture.read_text())
        fixture.write_text(json.dumps(dict(cfg, cdhash=GL_CDHASH)))
        self.state.update(already_rollback=True, rollback_cdhash=GL_CDHASH,
                          rollback_deployment_cdhash=f"arm64e={GL_CDHASH}",
                          live_userland={NATIVE_DEST: ["-", sha(b"zinit NAM fixture"), f"arm64e={ZINIT_CDHASH}"]},
                          crash_reports=[["WindowServer-before-rollback-deploy.ips", 101]])
        with patch("pad_userland_gate.signatures", return_value={"arm64e": GL_CDHASH}):
            rc, output = self.run_tool(rollback=self.saved_rollback_plan())
        self.assertEqual(rc, 0, output)
        self.assertIn("expected pre-deploy WindowServer crash report", output)
        self.assertIn("Rollback verified. ESP and userland restored", output)
        run = self.run_folder()
        self.assertIn("ALREADY:", (run / "esp-rollback.stdout").read_text())
        self.assertFalse((run / "rollback/boot-01/gui.log").exists())
        self.assertEqual((run / "rollback/boot-01/outcome").read_text(), "DEPLOYED\n")
        self.assertEqual((run / "rollback/boot-02/outcome").read_text(), "PASS\n")
        self.assertIn(GL_CDHASH, (run / "rollback/boot-02/gui.log").read_text())
        receipt = json.loads((run / "rollback/boot-02/gui-esp.json").read_text())
        self.assertEqual(receipt["backup"], str(self.backup))
        self.assertEqual(receipt["sha256"], self.backup_sha)
        self.assertTrue(receipt["boot_session"].endswith("000000000002"))
        staged = json.loads((self.root / "state.json").read_text())
        self.assertEqual(staged["live_userland"][NATIVE_DEST], ["-", sha(b"GL NAM fixture"), f"arm64e={GL_CDHASH}"])
        calls = self.calls()
        write, deploy, reboot, gui = (
            next(i for i, call in enumerate(calls) if predicate(call)) for predicate in (
                lambda row: row[0] == "writer2" and "rollback" in row[1],
                lambda row: row[0] == "ssh" and " deploy " in row[1][-1],
                lambda row: row[0] == "ssh" and row[1][-1].endswith(" /sbin/reboot"),
                lambda row: row[0] == "ssh" and "pad-gui-alive sample" in row[1][-1],
            ))
        self.assertEqual([write, deploy, reboot, gui], sorted({write, deploy, reboot, gui}))
        rc, output = self.run_tool(verify_gui=True, resume=True)
        self.assertEqual(rc, 0, output)
        self.assertIn("PASS gui-alive", output)

    def test_manual_rollback_with_no_matching_record_parks_and_requests_userland(self):
        self.setup_image()
        records = json.loads(self.registry.read_text())
        records["releases"].pop()
        self.registry.write_text(json.dumps(records))
        rc, output = self.run_tool(rollback=self.saved_rollback_plan())
        self.assertEqual(rc, 1, output)
        self.assertIn(f"No userland record for ESP SHA-256 {self.backup_sha}", output)
        self.assertIn(f"Deploy the userland release for ESP SHA-256 {self.backup_sha}", output)
        self.assertIn("ESP restored and tablet parked in ABL fastboot", output)
        self.assertNotIn("Rollback verified", output)
        self.assertFalse(self.calls("ssh"))
        self.assertFalse(any(args[0] == "sync; reboot -f" for _, args, *_ in self.calls("maint-shell")))

    def test_automatic_rollback_with_no_matching_record_parks_and_requests_userland(self):
        self.setup_image()
        self.registry.write_text('{"links": {}, "releases": []}')
        self.state["freeze_boot"] = 1
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FROZE", output)
        self.assertIn(f"Deploy the userland release for ESP SHA-256 {self.backup_sha}", output)
        self.assertNotIn("Rollback verified", output)
        self.assertEqual(len(self.calls("writer2")), 2)
        self.assertEqual(json.loads((self.root / "state.json").read_text())["mode"], "abl")

    def test_rollback_parks_when_deployment_checksum_or_trust_cache_does_not_match(self):
        self.setup_image()
        plan = self.saved_rollback_plan()
        for bad_manifest in (True, False):
            with self.subTest(bad_manifest=bad_manifest):
                release = self.register_rollback_userland("GL NAM fixture", NATIVE_DEST)
                if bad_manifest:
                    release.write_text(release.read_text() + "\n")
                with patch("pad_userland_gate.signatures", return_value={"arm64e": GL_CDHASH}):
                    rc, output = self.run_tool(rollback=plan)
                self.assertEqual(rc, 1, output)
                self.assertIn("differs from its receipt" if bad_manifest else "absent from the ESP trust cache", output)
                self.assertIn(str(release), output)
                self.assertNotIn("Rollback verified", output)
                self.assertEqual(json.loads((self.root / "state.json").read_text())["mode"], "abl")
        self.assertFalse(self.calls("ssh"))

    def test_failed_rollback_deployment_does_not_reboot_or_verify(self):
        self.setup_image()
        self.state["deploy_error"] = True
        rc, output = self.run_tool(rollback=self.saved_rollback_plan())
        self.assertEqual(rc, 1, output)
        self.assertIn("Rollback boot 1: FAIL userland-mismatch", output)
        self.assertNotIn("Rollback verified", output)
        self.assertFalse((self.run_folder() / "rollback/boot-02").exists())
        self.assertFalse(any(args[-1].endswith(" /sbin/reboot") for _, args, *_ in self.calls("ssh")))

    def test_rollback_requires_both_live_userland_and_gui_on_the_following_boot(self):
        self.setup_image()
        self.state["gui_by_boot"] = {"2": "crash-loop"}
        rc, output = self.run_tool(rollback=self.saved_rollback_plan())
        self.assertEqual(rc, 1, output)
        self.assertIn("Rollback boot 1: DEPLOYED", output)
        self.assertIn("Rollback boot 2: FAIL gui-dead", output)
        self.assertNotIn("Rollback verified", output)
        self.assertEqual(len(self.calls("writer2")), 1)

        self.state["gui_by_boot"] = {}
        self.state["live_by_boot"] = {"2": {TARGET: ["-", sha(b"stale Cryptex contents"), "-"]}}
        rc, output = self.run_tool(rollback=self.saved_rollback_plan())
        self.assertEqual(rc, 1, output)
        self.assertIn("GUI verified", output)
        self.assertIn("Rollback boot 2: FAIL userland-mismatch", output)
        self.assertNotIn("Rollback verified", output)

    def test_boot_timeout_releases_maintenance_lock(self):
        self.setup_image()
        self.state["timeout_boot"] = 1
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1)
        self.assertIn("Boot 1: TIMEOUT", output)
        self.assertEqual(len(self.calls("writer2")), 1)
        self.assertIn("Maintenance may still be running. Unit lock released.", output)
        self.assertFalse(list(self.locks.iterdir()))

    def test_later_boot_requires_fresh_identity(self):
        self.setup_image()
        self.state["stale_ssh"] = True
        rc, output = self.run_tool("--boots", "2")
        self.assertEqual(rc, 1)
        self.assertIn("Boot 2: TIMEOUT", output)

    def test_bad_backup_or_writer_error_does_not_reboot(self):
        self.setup_image()
        for flag in ("bad_backup", "writer_error", "writer_started_error", "sdam_error"):
            with self.subTest(flag=flag):
                self.state[flag] = True
                self.env["PAD_INSTALL_RUNS"] = str(self.root / flag)
                self.env["PAD_INSTALL_LOCK_DIR"] = str(self.root / (flag + "-locks"))
                Path(self.env["PAD_INSTALL_LOCK_DIR"]).mkdir()
                rc, output = self.run_tool()
                self.assertEqual(rc, 1, output)
                if flag == "writer_error":
                    self.assertIn("STOP: ESP writer exited 1", output)
                self.assertIn("Maintenance may still be running. Unit lock released.", output)
                self.assertFalse(list(Path(self.env["PAD_INSTALL_LOCK_DIR"]).iterdir()))
                del self.state[flag]
        self.assertFalse(any("reboot -f" in " ".join(row[1]) for row in self.calls("maint-shell")))

    def test_writer_prewrite_stop_returns_to_installed_ssh_before_reporting_stop(self):
        self.setup_image()
        self.state["writer_prewrite_error"] = True
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertLess(output.index("Installed macOS is back on SSH."), output.index("STOP: ESP writer exited 1"))
        commands = [args[0] for _, args, *_ in self.calls("maint-shell")]
        self.assertEqual(commands.count("sync; reboot -f"), 1)
        self.assertFalse(any("SDAM_OK" in command for command in commands))
        self.assertNotIn("Maintenance may still be running", output)
        self.assertIn("[exit 0]", (self.run_folder() / "prewrite-return-ssh.log").read_text())
        self.assertEqual(json.loads((self.root / "state.json").read_text())["mode"], "macos")
        self.assertFalse(list(self.locks.iterdir()))

    def test_prewrite_return_timeout_preserves_original_stop(self):
        self.setup_image()
        self.state.update(writer_prewrite_error=True, timeout_boot=1)
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("Pre-write return could not be verified: Installed macOS did not return on SSH", output)
        self.assertIn("STOP: ESP writer exited 1", output)
        self.assertFalse(list(self.locks.iterdir()))

    def test_android_is_one_shot_then_macos_is_scored(self):
        self.setup_image()
        rc, output = self.run_tool("--once-android")
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS", output)
        writes = [row[1][0] for row in self.calls("maint-shell") if "SDAM_OK" in row[1][0]]
        self.assertEqual(len(writes), 2)
        self.assertIn("seek=73", writes[0])
        self.assertNotIn("seek=73", writes[1])
        self.assertEqual(self.calls("adb")[-1][1], ["-s", "0c0d0093", "reboot", "bootloader"])
        reboot = next(i for i, (name, args, *_) in enumerate(self.calls())
                      if name == "maint-shell" and args[0] == "sync; reboot -f")
        self.assertLess(self.capture_index("android-once"), reboot)

    def test_already_installed_freeze_has_no_rollback(self):
        self.setup_image()
        self.state.update(already=True, freeze_boot=1)
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1)
        self.assertIn("No pre-install backup", output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_gui_crash_loop_on_second_boot_rolls_back_through_abl(self):
        self.setup_image()
        self.state["gui_by_boot"] = {"2": "crash-loop"}
        rc, output = self.run_tool("--boots", "3", "--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertIn("Boot 2: FAIL gui-dead (WindowServer changed from PID 420 started at 102 to PID 421", output)
        self.assertIn("Rollback verified. ESP and userland restored", output)
        folder = self.run_folder()
        gui_log = (folder / "boot-02/gui.log").read_text()
        self.assertIn("PIANO_GUI\tWS\t420 102", gui_log)
        self.assertIn("PIANO_GUI\tWS\t421 103", gui_log)
        self.assertFalse((folder / "boot-03").exists())
        calls = self.calls()
        dump = self.console_command_index("log", calls)
        reset = self.console_command_index("reset fastboot", calls)
        restore = next(i for i, (name, args, *_) in enumerate(calls) if name == "writer2" and "rollback" in args)
        self.assertIn("retained console fixture", (folder / "boot-02/retained-console.log").read_text())
        self.assertLess(dump, reset)
        self.assertLess(reset, restore)
        self.assertFalse(list(self.locks.iterdir()))

    def test_boot_2_ssh_loss_then_fastboot_rolls_back_with_retained_panic(self):
        self.setup_image()
        self.use_usb_ssh()
        self.state.update(gui_abl_boot=2, gui_abl_delay=2, check_capture_lifetime=True)
        rc, output = self.run_tool("--boots", "2", "--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertIn("Boot 2: FAIL fastboot (pad2 (0c0d0093) returned to ABL fastboot)", output)
        self.assertNotIn("Automatic rollback skipped", output)
        self.assertIn("Rollback verified", output)
        folder = self.run_folder() / "boot-02"
        gui_log = (folder / "gui.log").read_text()
        self.assertIn("cannot collect sample evidence over root SSH (exit 255)", gui_log)
        self.assertIn("cannot collect sample evidence over root SSH (exit 69)", gui_log)
        with self.assertRaises(ProcessLookupError):
            os.kill(int((folder / "console/fixture.pid").read_text()), 0)
        self.assertEqual((folder / "retained-mailbox.bin").stat().st_size, MAILBOX_SIZE)
        self.assertIn("retained fixture panic", (folder / "retained-kernel.log").read_text())
        calls = self.calls()
        dump = next(i for i, (name, args, *_) in enumerate(calls)
                    if name == "maint-shell" and "PIANO_XNU_ BEGIN" in args[0])
        restore = next(i for i, (name, args, *_) in enumerate(calls) if name == "writer2" and "rollback" in args)
        self.assertLess(dump, restore)
        self.assertFalse(any("--send" in args for _, args, *_ in self.calls("usb-console")))

    def test_fastboot_at_gui_deadline_overrides_unverified(self):
        self.setup_image()
        self.state["gui_abl_boot"] = 1
        with patch("pad_gui_alive.GUI_TIMEOUT", 11), patch("pad_gui_alive.GUI_GRACE", 0):
            rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL fastboot", output)
        self.assertIn("ESP rollback readback verified", output)
        self.assertIn("Rollback boot 1: DEPLOYED", output)
        self.assertNotIn("Rollback verified", output)  # The shortened window cannot qualify rollback boot 2.

    def test_fastboot_during_final_ssh_check_rolls_back_despite_unreadable_mailbox(self):
        self.setup_image()
        self.state.update(abl_at_final_state=True, mailbox_unreadable=True)
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("GUI verified", output)
        self.assertIn("Boot 1: FAIL fastboot", output)
        self.assertIn("Retained mailbox read unavailable", output)
        self.assertIn("Rollback verified", output)
        self.assertIn("maintenance mailbox read failed", (self.run_folder() / "boot-01/retained-mailbox.log").read_text())

    def test_fastboot_while_waiting_for_second_reboot_fails_first_boot(self):
        self.setup_image()
        self.state["abl_during_settle"] = True
        self.env["PAD_INSTALL_REBOOT_UPTIME"] = "5"
        rc, output = self.run_tool("--boots", "2", "--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Waiting 5 s of boot-guard settling time", output)
        self.assertIn("Boot 1: FAIL fastboot", output)
        self.assertIn("Rollback verified", output)
        self.assertFalse((self.run_folder() / "boot-02").exists())

    def test_other_serial_in_fastboot_does_not_trigger_rollback_after_ssh_loss(self):
        self.setup_image()
        self.state.update(gui_abl_boot=1, late_listed_serial=UNITS["pad1"].serial)
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-unverified", output)
        self.assertIn("Automatic rollback skipped", output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_gui_passes_with_captured_pad2_ssh_discovery_and_late_userland(self):
        self.setup_image()
        self.use_usb_ssh()
        self.env["PAD_INSTALL_BOOT_TIMEOUT"] = "120"  # 120 virtual one-second polls for the captured discovery replay.
        capture = (HERE / "fixtures/pad2-gui-ssh.log").read_text()
        records = {"ifconfig": [], "ping6": []}
        for output, code in re.findall(r"(.*?)^\[exit (\d+)\]\n", capture, re.MULTILINE | re.DOTALL):
            output = output.removeprefix("No SSH destination ready for pad2\n")
            if output.startswith(("ifconfig:", "en11:")):
                records["ifconfig"].append([output, int(code)])
            elif output.startswith("PING6"):
                records["ping6"].append([output, int(code)])
        boot_output = next(line for line in capture.splitlines() if line.startswith("{ sec"))
        self.state.update(ssh_replay=records, ssh_addresses={"1": "fe80::1c36:8e49:88a1:fa70"},
                          boot_epoch=1796323605, boot_identity_output=boot_output,
                          gui_pid=172, gui_recheck_losses=[0, 2, 7])

        def verify_after_userland(*args):
            result = verify_live(*args)
            self.gui_sleeps.append(180)  # Model the original run's consumed primary window.
            return result

        with patch("pad_install.verify_live", side_effect=verify_after_userland):
            rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertIn("GUI verified: WindowServer PID 172", output)
        self.assertGreater(sum(self.gui_sleeps), 180)
        self.assertLess(sum(self.gui_sleeps), 300)
        folder = self.run_folder() / "boot-01"
        self.assertEqual((folder / "ssh.log").read_text(),
                         capture.replace(boot_output + "\n", boot_output + "\n00000000-0000-4000-8000-000000000001\n"))
        gui_log = (folder / "gui.log").read_text()
        self.assertEqual(gui_log.count("[probe exit 69]"), 3)
        self.assertIn("PIANO_GUI\tWS\t172 1796323605", gui_log)
        self.assertIn("[sudo GUI probe final]", gui_log)
        calls = [row[1] for row in self.calls("ssh")]
        for check, probe in zip(calls, calls[1:]):
            if "pad-gui-alive" in probe[-1]:
                self.assertEqual(check[-3:], ["-n", "leo@fe80::1c36:8e49:88a1:fa70%en11", "true"])
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_gui_all_unknown_retries_through_grace_and_asks_operator(self):
        self.setup_image()
        self.state["gui"] = "unavailable"
        rc, output = self.run_tool("--rollback-on-fail", "--boots", "2")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-unverified", output)
        self.assertIn("Automatic rollback skipped. Operator:", output)
        self.assertIn("verify-gui-alive.sh --pad pad2 --esp", output)
        self.assertEqual(self.gui_sleeps[:4], [2, 4, 8, 10])
        self.assertEqual(sum(self.gui_sleeps), 300)
        folder = self.run_folder()
        gui_log = (folder / "boot-01/gui.log").read_text()
        for entry in ("[sudo GUI probe sample] /usr/bin/sudo", "[probe exit 255]", "[probe exit 124]",
                      "[probe exit 0]", "[stdout]", "[stderr]", "root SSH disconnected ([redacted])",
                      "probe returned no usable GUI evidence"):
            self.assertIn(entry, gui_log)
        self.assertEqual(gui_log.count("[sudo GUI probe sample]"), gui_log.count("[probe exit "))
        self.assertNotIn("fake-test-secret", gui_log)
        self.assertTrue((folder / "rollback.json").is_file())
        self.assertFalse((folder / "boot-02").exists())
        self.assertFalse(any("--send" in row[1] for row in self.calls("usb-console")))
        self.assertEqual(len(self.calls("writer2")), 1)
        self.assertFalse(list(self.locks.iterdir()))

    def test_gui_uses_grace_when_late_userland_leaves_too_little_time_to_check_stability(self):
        self.setup_image()

        def verify_after_userland(*args):
            result = verify_live(*args)
            self.gui_sleeps.append(175)
            return result

        with patch("pad_install.verify_live", side_effect=verify_after_userland):
            rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertEqual(sum(self.gui_sleeps), 235)

    def test_gui_unknown_after_observed_pid_is_not_a_disappearance(self):
        self.setup_image()
        self.state["gui"] = "lost-after-sample"
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-unverified", output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_gui_empty_final_probe_is_retried(self):
        self.setup_image()
        self.state["gui"] = "final-retry"
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        gui_log = (self.run_folder() / "boot-01/gui.log").read_text()
        self.assertEqual(gui_log.count("[sudo GUI probe final]"), 2)
        self.assertIn("[unknown] final probe returned no usable GUI evidence", gui_log)

    def test_gui_new_crash_report_is_confirmed_failure(self):
        self.setup_image()
        self.state["gui_by_boot"] = {"1": "crash-report"}
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-dead (new WindowServer crash report WindowServer-", output)
        self.assertIn("Rollback verified", output)

    def test_gui_confirmed_missing_windowserver_fails_after_window(self):
        self.setup_image()
        self.state["gui_by_boot"] = {"1": "missing"}
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-dead (WindowServer is missing within 180 s of SSH readiness)", output)
        self.assertIn("Rollback verified", output)
        self.assertEqual(sum(self.gui_sleeps), 180 + 60)

    def test_gui_metal_absent(self):
        self.setup_image()
        self.state["gui"] = "metal-absent"
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-dead (WindowServer PID 420 logged No suitable Metal devices present)", output)
        self.assertFalse(any("rollback" in row[1] for row in self.calls("writer2")))

    def test_gui_frames_stuck_for_full_deadline(self):
        self.setup_image()
        self.state["gui"] = "flat"
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-unverified (panel frame counters did not advance", output)
        self.assertEqual(sum(self.gui_sleeps), 180)

    def test_gui_static_idle_content_frames_do_not_prove_progress(self):
        self.setup_image()
        self.state["gui"] = "content-only"
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("panel frame counters did not advance", output)

    def test_gui_accepts_completed_gop_copies_without_dpu_flips(self):
        self.setup_image()
        self.state["gui"] = "gop-copy"
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertIn("NativeGopDisplay swaps 30 to 35", output)

    def test_gui_rejects_gop_submissions_without_completed_copies(self):
        self.setup_image()
        self.state["gui"] = "gop-submissions"
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("panel frame counters did not advance", output)

    def test_gui_accepts_earlier_frame_progress_from_same_windowserver(self):
        self.setup_image()
        self.state["gui"] = "then-idle"
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertIn("PianoDpu flips 5 to 10", output)

    def test_gui_unreadable_boot_identity_after_ssh_is_unverified(self):
        self.setup_image()
        self.state["unreadable_boot_identity"] = True
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-unverified (SSH answered without a valid macOS boot identity.", output)
        self.assertIn("Automatic rollback skipped", output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_gui_pid_reuse_does_not_satisfy_continuity(self):
        self.setup_image()
        self.state["gui"] = "pid-reuse"
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-dead (WindowServer changed from PID 420 started at 101 to PID 420 started at 102)",
                      output)
        self.assertEqual(sum(self.gui_sleeps), 30)

    def test_gui_cdhash_not_in_esp_cache(self):
        self.setup_image()
        self.state["gui"] = "untrusted"
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn(f"Boot 1: FAIL gui-unverified (NativeAdrenoMetal CDHash {'ba' * 20} is absent from the ESP trust cache",
                      output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_gui_missing_log_footer_fails_closed(self):
        self.setup_image()
        self.state["gui"] = "truncated-log"
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-unverified (incomplete or invalid WindowServer Metal log evidence", output)

    def test_standalone_gui_defaults_to_this_boots_esp_receipt(self):
        self.setup_image()
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        receipt = json.loads((self.run_folder() / "boot-01/gui-esp.json").read_text())
        state = json.loads((self.root / "state.json").read_text())
        state["boot_epoch"] = receipt["boot"] + 1
        self.write("state.json", json.dumps(state))
        count = len(self.calls())
        rc, output = self.run_tool(verify_gui=True, resume=True)
        self.assertEqual(rc, 0, output)
        self.assertIn("PASS gui-alive", output)
        self.assertEqual({row[0] for row in self.calls()[count:]}, {"ssh"})

    def test_standalone_gui_accepts_a_matching_legacy_receipt(self):
        self.setup_image()
        self.state.update(mode="macos", boot=1)
        self.write("runs/old-pad2-fixture/boot-01/gui-esp.json", json.dumps({
            "pad": self.pad, "boot": 101, "directory": str(self.esp), "sha256": self.digest,
        }))
        rc, output = self.run_tool(verify_gui=True)
        self.assertEqual(rc, 0, output)
        self.assertIn("PASS gui-alive", output)

    def test_standalone_gui_requires_booted_esp_and_reports_initial_metal_absence(self):
        self.setup_image()
        self.state.update(mode="macos", boot=2, gui="metal-initially-absent")
        self.write("runs/old-pad2-fixture/boot-01/gui-esp.json", json.dumps({
            "pad": self.pad, "boot": 101, "directory": str(self.esp), "sha256": self.digest,
        }))
        rc, output = self.run_tool(verify_gui=True)
        self.assertEqual(rc, 1, output)
        self.assertIn("FAIL gui-unverified (no verified ESP receipt for this boot.", output)
        rc, output = self.run_tool("--esp", self.esp, verify_gui=True)
        self.assertEqual(rc, 1, output)
        self.assertIn("FAIL gui-dead (WindowServer PID 420 logged Metal device initially absent)", output)
        self.assertEqual({row[0] for row in self.calls()}, {"ssh"})

    def test_gui_rollback_does_not_write_if_console_cannot_reach_abl(self):
        self.setup_image()
        self.state.update(gui="metal-absent", gui_reset_failure=True)
        rc, output = self.run_tool("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-dead", output)
        self.assertIn("Automatic rollback could not reach ABL fastboot", output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def prepare_userland_overlay(self):
        self.setup_image()
        self.stage_expected("new contents", update_installed=False)
        source = self.write("userland/root" + TARGET, "new contents")
        self.write("userland/deployment.tsv",
                   f"tablet_path\tsha256\tmode\towner\n{TARGET}\t{sha(source.read_bytes())}\t0755\troot:wheel\n")
        manifest = self.write("manifest.tsv", "# existing state\n")
        self.write("SHA256SUMS", f"{sha(manifest.read_bytes())}  manifest.tsv\n{'a' * 64}  install.sh\n")

    def test_userland_upload_and_final_state(self):
        self.prepare_userland_overlay()
        self.use_usb_ssh()
        rc, output = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 0, output)
        self.assertIn("Userland deployment verified for 1 files", output)
        self.assertLess(output.index("Userland deployment verified"), output.index("Requesting orderly reboot"))
        self.assertLess(output.index("Requesting orderly reboot"), output.index("Boot 2: PASS"))
        self.assertNotIn("Boot 1: PASS", output)
        calls = self.calls()
        reboot = next(i for i, (name, args, *_) in enumerate(calls)
                      if name == "ssh" and args[-1].endswith("/sbin/reboot"))
        self.assertLess(self.capture_index("boot-02", calls=calls), reboot)
        with tarfile.open(self.root / "uploaded.tar") as bundle:
            self.assertEqual(bundle.extractfile("files/pad-install" + TARGET).read(), b"new contents")
            self.assertIn(TARGET, bundle.extractfile("manifest.tsv").read().decode())
        self.assertIn("Userland rollback folder", (self.run_folder() / "userland/ssh.log").read_text())
        self.assertNotIn("fake-test-secret", (self.run_folder() / "userland/ssh.log").read_text())
        self.assertEqual(self.calls("ping6")[0][1], ["-c", "2", "-I", "en11", "ff02::1"])

    def change_fake_state(self, **updates):
        path = self.root / "state.json"
        path.write_text(json.dumps(dict(json.loads(path.read_text()), **updates)))

    def test_resume_after_verified_write_before_first_boot(self):
        self.prepare_manual_login()
        with patch.object(Install, "reset_sdam", side_effect=Stop("injected post-write stop")):
            rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        run = self.run_folder()
        self.assertFalse((run / "boot-01").exists())
        self.assertIn("TABLET STATE: new ESP, old userland — resume or roll back now", log)
        for action in ("resume", "rollback"):
            self.assertIn(f"--{action} {run}", log)
        # Stop after the writer's own receipt but before the parent's rollback.json.
        (run / "rollback.json").unlink()
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 0, log)
        self.assertIn("Resume ESP readback verified", log)
        self.assertIn("Boot 1: DEPLOYED", log)
        self.assertIn("Boot 2: PASS-PENDING-LOGIN", log)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_resume_undeployed_preserves_failed_attempt_then_qualifies(self):
        self.prepare_manual_login()
        self.state["deploy_error"] = True
        rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        self.assertIn("TABLET STATE: new ESP, old userland — resume or roll back now", log)
        run = self.run_folder()
        original = (run / "userland/ssh.log").read_bytes()
        self.change_fake_state(deploy_error=False)
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 0, log)
        self.assertEqual((run / "userland/ssh.log").read_bytes(), original)
        self.assertEqual((run / "boot-01/outcome").read_text(), "FAIL userland-mismatch\n")
        self.assertIn("Boot 1: DEPLOYED", log)
        self.assertIn("Boot 2: PASS-PENDING-LOGIN", log)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_resume_at_login_window_attempts_keyboard_login_before_deployment(self):
        self.prepare_manual_login()
        self.state.update(deploy_error=True, login_window_on_boots=[1])
        rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        self.assertIn("Boot 1: FAIL userland-mismatch", log)
        run = self.run_folder()
        secret = self.write("login.secret", "fixture-resume-password\n")
        self.write("repo/tooling/native/piano-input.py", (HERE / "fake-command.py").read_text())
        self.change_fake_state(deploy_error=False)
        start = len(self.calls())

        with patch("pad_userland.time", sleep=lambda _: None, monotonic=time.monotonic):
            rc, log = self.run_tool("--login-secret", secret, "--input-device", "/fixture/input", continue_run=run)

        self.assertEqual(rc, 0, log)
        self.assertEqual(log.count("Attempting keyboard login"), 1)
        self.assertIn("Boot 2: PASS", log)
        commands = self.calls()[start:]
        submit = next(i for i, (name, args, *_) in enumerate(commands) if name == "piano-input" and "--stdin" in args)
        deploy_probe = next(i for i, (name, args, *_) in enumerate(commands)
                            if name == "ssh" and shlex.split(args[-1])[-4:-2] == ["pad-aqua", "deploy"])
        self.assertLess(submit, deploy_probe)

    def test_resume_deployed_before_outcome_does_not_apply_twice(self):
        self.prepare_manual_login()
        with patch("pad_gui_alive.pre_deploy_reports", side_effect=KeyboardInterrupt):
            rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        self.assertNotIn("TABLET STATE:", log)
        run = self.run_folder()
        self.assertFalse((run / "boot-01/outcome").exists())
        self.assertTrue((run / "deployed.json").is_file())
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 0, log)
        self.assertIn("Boot 2: PASS-PENDING-LOGIN", log)
        self.assertEqual(sum(args[-1].startswith("/bin/cat >") for _, args, *_ in self.calls("ssh")), 1)

    def test_resume_between_deployment_boot_and_orderly_reboot(self):
        self.prepare_manual_login()
        monitor = Install.monitor_boot
        def interrupt_second(unit, root, number, *args, **kwargs):
            if number == 2:
                raise KeyboardInterrupt
            return monitor(unit, root, number, *args, **kwargs)
        with patch.object(Install, "monitor_boot", interrupt_second):
            rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        run = self.run_folder()
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 0, log)
        self.assertNotIn("Boot 1:", log)
        self.assertIn("Boot 2: PASS-PENDING-LOGIN", log)
        self.assertEqual(sum(args[-1].endswith("/sbin/reboot") for _, args, *_ in self.calls("ssh")), 1)

    def test_resume_interrupted_reboot_rejects_previous_session_as_boot_two(self):
        self.prepare_manual_login()
        def interrupt(unit, previous, log):
            unit.boot_identity(unit.run / "boot-02/ssh.log")
            raise KeyboardInterrupt
        with patch.object(Install, "needs_reboot_fallback", interrupt):
            rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        run = self.run_folder()
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 0, log)
        first = json.loads((run / "boot-01/resume.json").read_text())
        second = json.loads((run / "boot-02-retry-1/resume.json").read_text())
        self.assertNotEqual(first["session"], second["session"])
        self.assertIn("Boot 2: PASS-PENDING-LOGIN", log)

    def test_resume_second_boot_failed_system_gate_rechecks_without_apply_or_reboot(self):
        self.prepare_manual_login()
        self.state["system_job_missing"] = True
        rc, log = self.run_tool("--userland", self.root / "userland")
        run = self.run_folder()
        self.assertEqual(rc, 1, log)
        self.assertIn("Boot 2: FAIL userland-mismatch", log)
        self.assertNotIn("TABLET STATE:", log)
        self.change_fake_state(system_job_missing=False)
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 0, log)
        self.assertEqual((run / "boot-02-retry-1/outcome").read_text(), "PASS-PENDING-LOGIN\n")
        self.assertEqual(sum(args[-1].startswith("/bin/cat >") for _, args, *_ in self.calls("ssh")), 1)
        self.assertEqual(sum(args[-1].endswith("/sbin/reboot") for _, args, *_ in self.calls("ssh")), 1)

    def test_verified_live_byte_mismatch_prints_state_and_both_commands(self):
        self.setup_image()
        self.state["live_userland"][TARGET][1] = sha(b"previous release")
        rc, log = self.run_tool()
        self.assertEqual(rc, 1, log)
        state = "TABLET STATE: new ESP, old userland — resume or roll back now"
        run = self.run_folder()
        self.assertEqual(log.count(state), 1)
        lines = log.split(state + "\n", 1)[1].splitlines()
        self.assertRegex(lines[0], rf"Resume command: .*--resume {re.escape(str(run))}$")
        self.assertRegex(lines[1], rf"Rollback command: .*--rollback {re.escape(str(run))}$")

    def test_resume_readback_blocks_deploy_if_esp_was_replaced(self):
        self.prepare_manual_login()
        with patch.object(Install, "reset_sdam", side_effect=Stop("injected post-write stop")):
            rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        run = self.run_folder()
        self.change_fake_state(esp_sha=self.backup_sha)
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 1, log)
        self.assertIn("Current ESP differs", log)
        self.assertNotIn("TABLET STATE:", log)
        self.assertFalse((run / "boot-01").exists())
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_interrupted_writer_recovers_from_its_own_readback_log(self):
        self.prepare_manual_login()
        command = Install.command
        def interrupt(unit, argv, log, *args, **kwargs):
            result = command(unit, argv, log, *args, **kwargs)
            if log.name == "esp-install.stdout":
                (unit.run / "esp-install.log").write_text(result.stdout)
                log.write_text("partial stdout")
                raise KeyboardInterrupt
            return result
        with patch.object(Install, "command", interrupt):
            rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        self.assertEqual(log.count("TABLET STATE: new ESP, old userland — resume or roll back now"), 1)
        run = self.run_folder()
        self.assertFalse((run / "rollback.json").exists())
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 0, log)
        self.assertIn("Boot 2: PASS-PENDING-LOGIN", log)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_resume_failed_boot_three_gate_does_not_reboot_or_deploy(self):
        self.setup_image()
        self.state["gui_by_boot"] = {"3": "crash-report"}
        rc, log = self.run_tool("--boots", "3")
        self.assertEqual(rc, 1, log)
        self.assertIn("Boot 3: FAIL gui-dead", log)
        self.assertNotIn("TABLET STATE:", log)
        run = self.run_folder()
        self.change_fake_state(gui_by_boot={})
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 0, log)
        self.assertIn("Boot 3: PASS", log)
        self.assertEqual((run / "boot-03-retry-1/outcome").read_text(), "PASS\n")
        self.assertEqual(sum(args[-1].endswith("/sbin/reboot") for _, args, *_ in self.calls("ssh")), 2)
        self.assertEqual(self.run_tool(continue_run=run)[0], 1)

    def test_resume_after_restore_refuses_stale_install(self):
        self.prepare_manual_login()
        self.state["deploy_error"] = True
        rc, log = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 1, log)
        run = self.run_folder()
        self.change_fake_state(mode="abl", deploy_error=False)
        rc, log = self.run_tool(rollback=run, resume=True)
        self.assertEqual(rc, 0, log)
        self.assertTrue(log.rstrip().endswith("ROLLBACK OK, PENDING-LOGIN"), log)
        calls = len(self.calls())
        rc, log = self.run_tool(continue_run=run)
        self.assertEqual(rc, 1, log)
        self.assertIn("rollback was already attempted", log)
        self.assertEqual(calls, len(self.calls()))

    def test_pending_first_boot_only_passes_after_second_boot_agent_check(self):
        self.prepare_userland_overlay()
        self.state["aqua_deploy"] = False
        for missing in (False, True):
            with self.subTest(agent_missing=missing):
                self.state["agent_missing"] = missing
                rc, output = self.run_tool("--userland", self.root / "userland", "--rollback-on-fail")
                self.assertEqual(rc, int(missing), output)
                self.assertIn("Aqua PENDING after 180 s", output)
                self.assertIn("Boot 1: DEPLOYED", output)
                self.assertIn("Boot 2: " + ("FAIL userland-mismatch" if missing else "PASS"), output)
                self.assertEqual("Rollback command:" in output, missing)

    def prepare_manual_login(self, *, deploy=True):
        if deploy:
            self.prepare_userland_overlay()
        else:
            self.setup_image()
        manifest = self.root / "manifest.tsv"
        old_sha = sha(manifest.read_bytes())
        sums = self.root / "SHA256SUMS"
        checksums = sums.read_text()
        with manifest.open("a") as handle:
            for kind, directory, label in (("agent", "LaunchAgents", "fixture.agent"),
                                           ("daemon", "LaunchDaemons", "fixture.daemon")):
                rel = f"files/session/{label}.plist"
                digest = sha(label.encode())
                if not deploy:
                    self.write("userland/" + rel, label)
                    self.state["live_userland"][f"/Library/{directory}/{label}.plist"] = ["-", digest, "-"]
                checksums += f"{digest}  {rel}\n"
                handle.write(f"session\t{kind}\t1\t0644\troot\twheel\t{digest}\t{rel}\t"
                             f"/Library/{directory}/{label}.plist\t{label}\n")
        sums.write_text(checksums.replace(old_sha, sha(manifest.read_bytes())))
        if not deploy:
            shutil.copyfile(manifest, self.root / "userland/manifest.tsv")
            record = self.esp / "esp.json"
            info = json.loads(record.read_text())
            info["userland"]["manifest_sha256"] = sha(manifest.read_bytes())
            record.write_text(json.dumps(info))
        self.state.update(login_window=True, pending_agents=["fixture.agent"], console_user="root")

    def test_manual_login_pending_is_success_without_rollback(self):
        self.prepare_manual_login()
        rc, output = self.run_tool("--userland", self.root / "userland", "--rollback-on-fail")
        self.assertEqual(rc, 0, output)
        self.assertEqual((self.run_folder() / "boot-02/outcome").read_text(), "PASS-PENDING-LOGIN\n")
        self.assertIn("gui/UID/fixture.agent. After login run: sudo sh /private/var/piano/userland/install.sh --check",
                      output)
        self.assertNotIn("Rollback command:", output)
        self.assertNotIn("STOP:", output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_manual_login_without_redeploy_qualifies_the_same_stage(self):
        self.prepare_manual_login(deploy=False)
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS-PENDING-LOGIN", output)
        self.assertIn("gui/UID/fixture.agent", output)

    def test_manual_login_missing_system_job_retains_failure(self):
        self.prepare_manual_login()
        self.state["system_job_missing"] = True
        rc, output = self.run_tool("--userland", self.root / "userland", "--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 2: FAIL userland-mismatch", output)
        self.assertIn("Rollback command:", output)
        self.assertNotIn("Boot 2: PASS-PENDING-LOGIN", output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_manual_login_live_hash_or_cdhash_mismatch_fails_before_input(self):
        self.prepare_manual_login()
        self.state["login_window_on_boots"] = [2]
        secret = self.write("login.secret", "fixture-keyboard-password")
        self.write("repo/tooling/native/piano-input.py", "raise AssertionError('unexpected input')\n")
        for digest, cdhash in (("0" * 64, "-"), (sha(b"new contents"), "arm64e=" + "ba" * 20)):
            with self.subTest(cdhash=cdhash):
                self.state["live_by_boot"] = {"2": {TARGET: ["-", digest, cdhash]}}
                rc, output = self.run_tool("--userland", self.root / "userland", "--login-secret", secret,
                                           "--input-device", "/fixture/input", "--rollback-on-fail")
                self.assertEqual(rc, 1, output)
                self.assertIn("Boot 2: FAIL userland-mismatch", output)
                self.assertNotIn("Attempting keyboard login", output)
                self.assertFalse((self.run_folder() / "boot-02/agents.log").exists())

    def test_configured_auto_login_passes_without_keyboard_input(self):
        self.prepare_userland_overlay()
        self.state["auto_user"] = "leo"
        secret = self.write("login.secret", "fixture-keyboard-password")
        self.write("repo/tooling/native/piano-input.py", "raise AssertionError('unexpected input')\n")
        rc, output = self.run_tool("--userland", self.root / "userland", "--login-secret", secret,
                                   "--input-device", "/fixture/input")
        self.assertEqual(rc, 0, output)
        self.assertEqual((self.run_folder() / "boot-02/outcome").read_text(), "PASS\n")
        self.assertIn("Aqua READY for console user leo in gui/501", output)
        self.assertNotIn("Attempting keyboard login", output)

    def run_keyboard_fixture(self, *, deploy, success_on=1, helper_error=False, ax_trusted=True):
        self.prepare_manual_login(deploy=deploy)
        self.state.update(login_window_on_boots=[2], login_on_submit=success_on, keyboard_error=helper_error,
                          login_ax_trusted=ax_trusted)
        args = ("--userland", self.root / "userland") if deploy else ("--boots", "2")
        secret = self.write("login.secret", "Sp ace!$,argv-sentinel\n")
        device = "/fixture/input port"
        self.write("repo/tooling/native/piano-input.py", (HERE / "fake-command.py").read_text())
        keyboard = self.root / "keyboard.jsonl"
        delays = []

        def sleep(seconds):
            count = len(keyboard.read_text().splitlines()) if keyboard.exists() else 0
            delays.append((count, seconds))

        with patch("pad_userland.time") as clock:
            clock.sleep.side_effect = sleep
            clock.monotonic.side_effect = lambda: sum(seconds for _, seconds in delays)
            rc, output = self.run_tool(*args, "--login-secret", secret, "--input-device", device, "--rollback-on-fail")

        self.assertEqual(rc, 0, output)
        folder = self.run_folder()
        for path in [self.root / "calls.jsonl", keyboard, *folder.rglob("*.log")]:
            self.assertNotIn(secret.read_bytes().rstrip(), path.read_bytes(), path.name)
        self.assertNotIn(secret.read_text().strip(), output)
        submitted = [json.loads(line) for line in keyboard.read_text().splitlines()]
        expected = [[["--device", device, "key", key], sha(b"")] for key in ("shift", "cmd+a", "delete")]
        expected.append([["--device", device, "--delay", "40", "type", "--stdin", "--enter"], sha(secret.read_bytes())])
        attempts = 1 if success_on == 1 and not helper_error else 2
        self.assertEqual(submitted, expected * attempts)
        self.assertEqual([d for d in delays if d[0] % 4], [(1, 6), (3, 1)] + ([(5, 6), (7, 1)] if attempts == 2 else []))
        self.assertEqual([n for n, seconds in delays if seconds == 20], [4] if attempts == 2 else [])
        self.assertEqual(output.count("Attempting keyboard login"), attempts)
        commands = [call[1][-1] for call in self.calls("ssh")]
        after_login = [i for i, command in enumerate(commands) if "after-login" in shlex.split(command)]
        awake = [i for i, command in enumerate(commands) if command.startswith("/usr/bin/pgrep -x caffeinate")]
        success = success_on in (1, 2) and not helper_error
        self.assertEqual((folder / "boot-02/outcome").read_text(), "PASS\n" if success else "PASS-PENDING-LOGIN\n")
        if success:
            self.assertEqual(len(after_login), 1)
            self.assertLess(awake[0], after_login[0])
            self.assertIn("console user leo, caffeinate running", output)
        else:
            self.assertEqual(after_login, [])
            self.assertEqual(awake, [])
            self.assertIn("After login run: sudo sh /private/var/piano/userland/install.sh --check", output)
            self.assertNotIn("STOP:", output)
            self.assertNotIn("FAIL", output)
        if attempts == 2:
            self.assertEqual(sum(seconds for n, seconds in delays if n == 4), 45 + 20)
        if not success:
            self.assertEqual(sum(seconds for n, seconds in delays if n == 8), 45)

    def test_keyboard_login_secret_only_on_stdin_and_agents_requalified(self):
        self.run_keyboard_fixture(deploy=True)

    def test_keyboard_login_unchanged_stage_with_explicit_input(self):
        self.run_keyboard_fixture(deploy=False)

    def test_keyboard_login_ax_denial_uses_login_frame_fallback(self):
        self.run_keyboard_fixture(deploy=False, ax_trusted=False)

    def test_keyboard_login_unconfirmed_twice_is_pending(self):
        self.run_keyboard_fixture(deploy=False, success_on=0)

    def test_keyboard_login_helper_errors_twice_are_pending(self):
        self.run_keyboard_fixture(deploy=True, helper_error=True)

    def test_keyboard_login_retry_qualifies_after_second_attempt(self):
        self.run_keyboard_fixture(deploy=False, success_on=2)

    def test_manual_login_not_requested_never_uses_keyboard(self):
        self.prepare_manual_login(deploy=False)
        self.write("repo/tooling/native/piano-input.py", (HERE / "fake-command.py").read_text())
        rc, output = self.run_tool("--boots", "2")
        self.assertEqual(rc, 0, output)
        self.assertEqual((self.run_folder() / "boot-02/outcome").read_text(), "PASS-PENDING-LOGIN\n")
        self.assertNotIn("Attempting keyboard login", output)
        self.assertIn("Keyboard login not requested.", output)
        self.assertIn("After login run: sudo sh /private/var/piano/userland/install.sh --check", output)
        self.assertEqual(self.calls("piano-input"), [])
        self.assertFalse((self.root / "keyboard.jsonl").exists())

    def run_panel_fixture(self, *args, continue_run=None):
        import pad_install
        import pad_userland_gate

        self.state["panel_fixture"] = True
        self.write("repo/tooling/native/piano-input.py", (HERE / "fake-command.py").read_text())
        with patch.object(sys, "path", [str(HERE.parent / "release-bindings"), *sys.path]):
            from bindings import bind
        elapsed = []
        with (patch.object(Install, "qualify_boot", Install.qualify_boot),
              patch("pad_install.LEGACY_RECORDS"), patch("pad_userland_gate.LEGACY_RECORDS"),
              patch("pad_userland.time") as clock):
            bind(pad_install, pad_userland_gate)
            clock.sleep.side_effect = elapsed.append
            clock.monotonic.side_effect = lambda: sum(elapsed)
            return self.run_tool(*args, continue_run=continue_run)

    def stage_desk_login(self):
        """The real desk-login.sh and panel-lit.sh in the fixture repo; the fake camera and an ffmpeg that grades its
        frame lit come first on PATH (desk-login.sh finds its tools there; the installer's own keep their paths)."""
        (self.repo / "tooling/native").mkdir(parents=True, exist_ok=True)
        for name in ("desk-login.sh", "panel-lit.sh"):
            shutil.copyfile(HERE.parents[1] / "native" / name, self.repo / "tooling/native" / name)
        self.write("ffmpeg", "#!/bin/sh\necho 'lavfi.signalstats.YAVG=130'\n")
        (self.root / "ffmpeg").chmod(0o700)
        self.env["PATH"] = f"{self.root}:{self.env['PATH']}"

    def check_login_precedes_panel(self, *, deploy):
        self.prepare_manual_login(deploy=deploy)
        self.state["login_window_on_boots"] = [1, 2]
        # Under the fixture repo's private/: where desk-login.sh accepts a secret from (boot 1's deployment probe).
        secret = self.write("repo/private/login with spaces.secret", "fixture-panel-password\n")
        args = ("--userland", self.root / "userland") if deploy else ("--boots", "2")
        if deploy:
            self.stage_desk_login()
        with patch("pad_userland.read_login_secret", wraps=read_login_secret) as read_secret:
            rc, output = self.run_panel_fixture(*args, "--login-secret", os.path.relpath(secret),
                                                "--input-device", "/fixture/input")
        self.assertEqual(rc, 0, output)
        # Boot 1's deployment probe logs in through desk-login.sh (the script reads the secret itself); every other
        # login is the boot-2 sequence.
        self.assertEqual([call.args for call in read_secret.call_args_list], [(secret,)] * (1 if deploy else 2))
        calls = self.calls()
        submits = [i for i, (name, args, *_) in enumerate(calls) if name == "piano-input" and "--stdin" in args]
        panels = [i for i, (name, args, *_) in enumerate(calls) if name == "ssh" and args[-1] == "/bin/sh -s"]
        self.assertEqual((len(submits), len(panels)), (2, 2))
        self.assertLess(submits[0], panels[0])
        self.assertLess(panels[0], submits[1])
        self.assertLess(submits[1], panels[1])
        run = self.run_folder()
        self.assertEqual((run / "boot-01/outcome").read_text(), "DEPLOYED\n" if deploy else "PASS\n")
        self.assertEqual((run / "boot-02/outcome").read_text(), "PASS\n")
        self.assertNotIn(secret.read_text().strip(), output)
        for path in [self.root / "calls.jsonl", *run.rglob("*.log")]:
            self.assertNotIn(secret.read_bytes().rstrip(), path.read_bytes(), path.name)

    def test_login_precedes_panel_on_deployment_and_qualification_boots(self):
        self.check_login_precedes_panel(deploy=True)

    def test_login_precedes_panel_on_each_boot_without_deployment(self):
        self.check_login_precedes_panel(deploy=False)

    def test_deployment_probe_logs_in_through_desk_login_at_the_login_window(self):
        # 12-07, run 20261207-111836-pad1: --login-secret and --input-device were given, yet the probe waited 180 s at
        # the window and stopped on "new ESP, old userland". The probe now logs in once through desk-login.sh with this
        # installer's SSH transport and the run's input device (the secret by file), then the Aqua session is READY.
        self.prepare_manual_login()
        self.state["login_window_on_boots"] = [1]
        self.write("repo/tooling/native/piano-input.py", (HERE / "fake-command.py").read_text())
        self.stage_desk_login()
        secret = self.write("repo/private/login.secret", "fixture-panel-password\n")
        rc, output = self.run_panel_fixture("--userland", self.root / "userland", "--login-secret", secret,
                                            "--input-device", "/fixture/input")
        self.assertEqual(rc, 0, output)
        for line in ("Console at the login window without a confirmed auto-login user. Typing the HID login before "
                     "live deployment.", "Aqua: logged in through HID", "Aqua READY for console user leo in gui/501",
                     "Boot 1: DEPLOYED"):
            self.assertIn(line, output)
        self.assertNotIn("Attempting keyboard login", output)
        run = self.run_folder()
        self.assertEqual((run / "boot-01/outcome").read_text(), "DEPLOYED\n")
        self.assertEqual((run / "boot-02/outcome").read_text(), "PASS\n")
        log = (run / "boot-01/desk-login.log").read_text()
        self.assertIn("the desktop: the Finder opened (new PID and console user confirmed)", log)
        self.assertTrue(log.endswith("[exit 0]\n"), log)
        reads = [args for _, args, *_ in self.calls("ssh") if "CGSSessionScreenIsLocked" in args[-1]]
        self.assertEqual(len(reads), 2)                      # --now: the state before typing, then the proof
        self.assertEqual([args[-2] for args in reads], ["leo@fake-tablet"] * 2)
        self.assertTrue(all("BatchMode=yes" in args for args in reads))
        keys = [args for _, args, *_ in self.calls("piano-input")]
        self.assertEqual(keys[0], ["--device", "/fixture/input", "status"])
        self.assertIn(["--device", "/fixture/input", "key", "shift"], keys)
        self.assertEqual(keys.count(["--device", "/fixture/input", "type", "--stdin", "--enter"]), 1)
        self.assertNotIn(secret.read_text().strip(), output)
        for path in [self.root / "calls.jsonl", self.root / "keyboard.jsonl", *run.rglob("*.log")]:
            self.assertNotIn(secret.read_bytes().rstrip(), path.read_bytes(), path.name)

    def test_panel_passes_at_login_window_without_input_options(self):
        self.prepare_manual_login()
        self.state.update(login_window_on_boots=[1, 2], auto_user="?")
        rc, output = self.run_panel_fixture("--userland", self.root / "userland")
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS-PENDING-LOGIN", output)
        self.assertIn("Boot 2: PASS-PENDING-LOGIN", output)
        run = self.run_folder()
        self.assertEqual((run / "boot-01/outcome").read_text(), "DEPLOYED\n")
        self.assertEqual((run / "boot-02/outcome").read_text(), "PASS-PENDING-LOGIN\n")
        for boot in ("boot-01", "boot-02"):
            self.assertIn(f"{boot} panel pre-gate: login-window", output)
            self.assertIn("panel pre-gate PASS",
                          (run / boot / "panel-pre-gate.log").read_text())
        self.assertEqual(self.calls("piano-input"), [])

    def test_unconfirmed_keyboard_login_still_runs_login_window_panel_probe(self):
        self.prepare_manual_login(deploy=False)
        self.state.update(login_window_on_boots=[1], login_on_submit=0)
        secret = self.write("login.secret", "fixture-panel-password\n")
        rc, output = self.run_panel_fixture("--login-secret", secret, "--input-device", "/fixture/input")
        self.assertEqual(rc, 0, output)
        self.assertEqual(output.count("Attempting keyboard login"), 2)
        self.assertIn("boot-01 panel pre-gate: login-window", output)
        boot = self.run_folder() / "boot-01"
        self.assertEqual((boot / "outcome").read_text(), "PASS-PENDING-LOGIN\n")
        self.assertIn("panel pre-gate PASS", (boot / "panel-pre-gate.log").read_text())

    def test_stalled_login_window_panel_triggers_automatic_rollback(self):
        self.prepare_manual_login(deploy=False)
        self.state.update(login_window_on_boots=[1], panel_stalled=True)
        rc, output = self.run_panel_fixture("--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        run = self.run_folder()
        log = run / "boot-01/panel-pre-gate.log"
        self.assertEqual((run / "boot-01/outcome").read_text(),
                         f"FAIL gui-unverified (panel pre-gate login-window, see {log})\n")
        self.assertIn("panel frame counters did not advance", log.read_text())
        self.assertTrue(any("rollback" in args for _, args, *_ in self.calls("writer2")))
        self.assertEqual((run / "rollback/boot-01/outcome").read_text(), "DEPLOYED\n")
        self.assertEqual((run / "rollback/boot-02/outcome").read_text(), "PASS\n")
        self.assertIn("Rollback verified.", output)

    def test_panel_runs_on_existing_desktop_without_keyboard_input(self):
        self.setup_image()
        secret = self.write("login.secret", "fixture-panel-password\n")
        rc, output = self.run_panel_fixture("--login-secret", secret, "--input-device", "/fixture/input")
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertIn("boot-01 panel pre-gate: desktop", output)
        self.assertIn("displayID=1 pixels=3200x2136 modes=25 hz=120",
                      (self.run_folder() / "boot-01/panel-pre-gate.log").read_text())
        self.assertEqual((self.root / "desktop-panel-script").read_bytes(),
                         (HERE.parent / "release-bindings/panel-pre-gate.sh").read_bytes())
        # With an input device the gate wakes the panel once before the first frame sample; no login is attempted.
        self.assertEqual([row[1] for row in self.calls("piano-input")], [
            ["--device", "/fixture/input", "move", "1", "0"], ["--device", "/fixture/input", "move", "-1", "0"],
            ["--device", "/fixture/input", "key", "shift"]])
        self.assertNotIn("Attempting keyboard login", output)

    def test_panel_failure_still_fails_after_console_is_ready(self):
        self.setup_image()
        self.state["panel_stalled"] = True
        rc, output = self.run_panel_fixture()
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-unverified (panel pre-gate", output)
        self.assertNotIn("PASS-PENDING-LOGIN", output)

    def test_panel_pre_gate_holds_the_display_until_the_gate_ends(self):
        self.setup_image()
        rc, output = self.run_panel_fixture()
        self.assertEqual(rc, 0, output)
        commands = [row[1][-1] for row in self.calls("ssh")]
        holds = [i for i, command in enumerate(commands) if "caffeinate -d -u" in command]
        probes = [i for i, command in enumerate(commands) if shlex.split(command)[7:9] == ["pad-gui-alive", "panel"]]
        kills = [i for i, command in enumerate(commands) if command.startswith("/bin/kill 456")]
        self.assertEqual((len(holds), len(kills)), (1, 1))
        self.assertLess(holds[0], probes[0])  # the hold starts before the first frame sample
        self.assertLess(probes[-1], kills[0])  # and is stopped when the gate ends
        log = (self.run_folder() / "boot-01/panel-pre-gate.log").read_text()
        self.assertIn("[panel hold] caffeinate -d -u -t 120 running as PID 456", log)
        self.assertIn("[panel hold] caffeinate 456 released", log)
        self.assertIsNone(json.loads((self.root / "state.json").read_text())["gate_caffeinate"])

    def test_failed_panel_gate_still_releases_the_display_hold(self):
        self.setup_image()
        self.state["panel_stalled"] = True
        rc, output = self.run_panel_fixture()
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: FAIL gui-unverified (panel pre-gate", output)
        commands = [row[1][-1] for row in self.calls("ssh")]
        self.assertIn("/bin/kill 456 2>/dev/null; /bin/true", commands)  # cleanup also on the failure path
        log = (self.run_folder() / "boot-01/panel-pre-gate.log").read_text()
        self.assertIn("[panel hold] caffeinate 456 released", log)
        self.assertIsNone(json.loads((self.root / "state.json").read_text())["gate_caffeinate"])

    def prepare_pad1_deploy_replay(self):
        self.pad = "pad1"
        self.state["serial"] = self.units[self.pad].serial
        self.use_usb_ssh()
        self.setup_image()
        log = (HERE / "fixtures/pad1-deploy-reboot.log").read_text()
        started = int(re.search(r"sec = (\d+)", log)[1])
        crash = re.search(r"(WindowServer-([\d-]+)\.ips)", log)
        crashed_at = int(datetime.strptime(crash[2], "%Y-%m-%d-%H%M%S")
                         .replace(tzinfo=ZoneInfo("Asia/Singapore")).timestamp())
        deployed = re.search(r"^(\d\d:\d\d:\d\d) Userland deployment verified", log, re.M)[1]
        h, m, s = map(int, deployed.split(":"))
        deployed_at = int(datetime.fromtimestamp(crashed_at, tz=ZoneInfo("Asia/Singapore"))
                          .replace(hour=h, minute=m, second=s).timestamp())
        self.assertLess(started, crashed_at)
        self.assertLess(crashed_at, deployed_at)

        boot2 = started + 300
        cryptex = ADRENO_FRAMEWORKS[1] + "NativeAdrenoMetal"
        addon = ADRENO_ADDON + "NativeAdrenoMetal"
        old, new = sha(b"old signed plugin fixture"), sha(b"new signed plugin fixture")
        self.write("userland/" + NATIVE_PATH, "new signed plugin fixture")
        self.write("userland/root" + NATIVE_DEST, "new signed plugin fixture")
        self.write("userland/files/gpu-nativeadrenometal/addon.link", NATIVE_DEST)
        regular = f"gpu\tfile\t1\t0755\troot\twheel\t{new}\t{NATIVE_PATH}\t{NATIVE_DEST}\t-\n"
        link = (f"gpu\tlink\t1\t0755\troot\twheel\t{sha(NATIVE_DEST.encode())}\t"
                f"files/gpu-nativeadrenometal/addon.link\t{addon}\t-\n")
        expected = self.write("userland/manifest.tsv", regular + link)
        record = json.loads((self.esp / "esp.json").read_text())
        record["userland"]["manifest_sha256"] = sha(expected.read_bytes())
        self.write("ESP with spaces/esp.json", json.dumps(record))
        previous = self.write("manifest.tsv", regular.replace(new, old) + link)
        self.write("SHA256SUMS", checksum_text({"manifest.tsv": sha(previous.read_bytes()), "install.sh": "a" * 64,
                                               NATIVE_PATH: old, "files/gpu-nativeadrenometal/addon.link": sha(NATIVE_DEST.encode())}))
        self.write("userland/deployment.tsv",
                   f"tablet_path\tsha256\tmode\towner\n{NATIVE_DEST}\t{new}\t0755\troot:wheel\n")
        self.state.update(boot_epochs={"1": started, "2": boot2}, crash_reports=[[crash[1], crashed_at]],
                          deployment_epoch=deployed_at, deployment_cdhash="arm64e=" + "ab" * 20,
                          live_userland={NATIVE_DEST: ["-", old, "arm64e=unavailable"]},
                          live_by_boot={"1": {addon: [sha(cryptex.encode()), old, "arm64e=unavailable"]},
                                        "2": {addon: [sha(cryptex.encode()), new, "arm64e=unavailable"]}})
        return self.write("pad1.json", json.dumps({"files": {"prior": "a" * 64}})), crash[1], boot2

    def test_replays_pad1_pre_deploy_crash_then_passes_after_cryptex_refresh(self):
        record, crash, boot2 = self.prepare_pad1_deploy_replay()
        with patch("pad_userland_gate.signatures", return_value={"arm64e": "ab" * 20}):
            rc, output = self.run_tool("--userland", self.root / "userland", "--expect-record", record,
                                       "--rollback-on-fail", "--boots", 3)
        self.assertEqual(rc, 0, output)
        self.assertIn(f"Boot 1: expected pre-deploy WindowServer crash report {crash}", output)
        self.assertIn("Boot 1: DEPLOYED", output)
        self.assertIn("Boot 2: PASS", output)
        self.assertIn("CDHash verified using the matching ESP payload SHA-256", output)
        self.assertEqual(output.count("GUI verified:"), 1)
        self.assertFalse((self.run_folder() / "boot-01/gui.log").exists())
        self.assertFalse((self.run_folder() / "boot-01/gui-esp.json").exists())
        self.assertFalse((self.run_folder() / "boot-03").exists())
        receipt = json.loads((self.run_folder() / "boot-02/gui-esp.json").read_text())
        self.assertEqual(receipt["boot"], boot2)
        self.assertTrue(receipt["boot_session"].endswith("000000000002"))
        self.assertEqual(len(self.calls("writer1")), 1)
        self.assertFalse(any("--send" in args for _, args, *_ in self.calls("usb-console")))

    def test_panel_and_agents_wait_for_bindfs_refresh(self):
        record, _, _ = self.prepare_pad1_deploy_replay()
        with patch("pad_userland_gate.signatures", return_value={"arm64e": "ab" * 20}):
            rc, output = self.run_panel_fixture("--userland", self.root / "userland", "--expect-record", record)
        self.assertEqual(rc, 0, output)
        run = self.run_folder()
        self.assertEqual((run / "boot-01/outcome").read_text(), "DEPLOYED\n")
        self.assertFalse((run / "boot-01/panel-pre-gate.log").exists())
        self.assertFalse((run / "boot-01/agents.log").exists())
        self.assertEqual((run / "boot-02/outcome").read_text(), "PASS\n")
        steps = []
        for _, args, *_ in self.calls("ssh"):
            command = args[-1]
            if " deploy " in command and command.endswith("/apply.log"):
                steps.append("deploy")
            elif command.endswith(" /sbin/reboot"):
                steps.append("reboot")
            elif "pad-aqua" in command and shlex.split(command)[8] == "check":
                steps.append("agents")
            elif command == "/bin/sh -s":
                steps.append("panel")
        self.assertEqual(steps, ["deploy", "reboot", "agents", "panel"])

    def check_login_after_bindfs_reboot(self, *, resume):
        import pad_gui_alive
        from pad_userland import login_with_retry

        record, _, _ = self.prepare_pad1_deploy_replay()
        self.state.update(login_window_on_boots=[2], auto_user="?")
        secret = self.write("login.secret", "fixture-panel-password\n")
        payload = ("--userland", self.root / "userland", "--expect-record", record)
        login = ("--login-secret", secret, "--input-device", "/fixture/input")
        verify = pad_gui_alive.verify_gui_alive

        def delayed_login(*args, **kwargs):
            self.gui_sleeps.append(125)  # Account for time spent waiting for HID, Aqua and Finder.
            return login_with_retry(*args, **kwargs)

        def check_deadline(run, boot, cache, log, deadline, **kwargs):
            self.assertEqual(deadline - pad_gui_alive.monotonic(), 180)
            return verify(run, boot, cache, log, deadline, **kwargs)

        with patch("pad_userland_gate.signatures", return_value={"arm64e": "ab" * 20}):
            if resume:
                self.state["gui_by_boot"] = {"2": "flat"}
                rc, output = self.run_panel_fixture(*payload)
                self.assertEqual(rc, 1, output)
                original = self.run_folder()
                self.change_fake_state(gui_by_boot={"2": "healthy"})
                first_retry_call = len(self.calls())
                payload = ()
            else:
                original, first_retry_call = None, 0
            with (patch("pad_install.login_with_retry", side_effect=delayed_login),
                  patch("pad_gui_alive.verify_gui_alive", side_effect=check_deadline)):
                rc, output = self.run_panel_fixture(*payload, *login, continue_run=original)
        self.assertEqual(rc, 0, output)
        calls = self.calls()[first_retry_call:]
        submit = [i for i, (name, args, *_) in enumerate(calls) if name == "piano-input" and "--stdin" in args]
        self.assertEqual(len(submit), 1)
        sample = next(i for i, (name, args, *_) in enumerate(calls)
                      if name == "ssh" and "pad-gui-alive sample" in args[-1])
        self.assertLess(submit[0], sample)
        if resume:
            self.assertFalse(any(args[-1].endswith(" /sbin/reboot") for name, args, *_ in calls if name == "ssh"))
            self.assertEqual((original / "boot-02-retry-1/outcome").read_text(), "PASS\n")
        else:
            reboot = next(i for i, (name, args, *_) in enumerate(calls)
                          if name == "ssh" and args[-1].endswith(" /sbin/reboot"))
            self.assertLess(reboot, submit[0])
        self.assertEqual(output.count("Attempting keyboard login"), 1)
        self.assertNotIn(secret.read_text().strip(), output)

    def test_post_refresh_hid_login_precedes_gui_deadline(self):
        self.check_login_after_bindfs_reboot(resume=False)

    def test_resumed_post_refresh_hid_login_precedes_gui_deadline(self):
        self.check_login_after_bindfs_reboot(resume=True)

    def test_panel_runs_on_deployment_boot_when_bindfs_source_already_matches(self):
        record, _, _ = self.prepare_pad1_deploy_replay()
        self.state["live_userland"][NATIVE_DEST][1] = sha(b"new signed plugin fixture")
        with patch("pad_userland_gate.signatures", return_value={"arm64e": "ab" * 20}):
            rc, output = self.run_panel_fixture("--userland", self.root / "userland", "--expect-record", record)
        self.assertEqual(rc, 0, output)
        calls = [args[-1] for _, args, *_ in self.calls("ssh")]
        panels = [i for i, command in enumerate(calls) if command == "/bin/sh -s"]
        reboots = [i for i, command in enumerate(calls) if command.endswith(" /sbin/reboot")]
        self.assertEqual((len(panels), len(reboots)), (2, 1))
        self.assertLess(panels[0], reboots[0])
        self.assertLess(reboots[0], panels[1])

    def test_resumed_verified_bindfs_deploy_still_reboots_before_panel(self):
        record, _, _ = self.prepare_pad1_deploy_replay()
        with patch("pad_userland_gate.signatures", return_value={"arm64e": "ab" * 20}):
            with patch("pad_gui_alive.pre_deploy_reports", side_effect=KeyboardInterrupt):
                self.run_panel_fixture("--userland", self.root / "userland", "--expect-record", record)
            run = self.run_folder()
            (run / "deployed.json").unlink()  # Recover from the verified apply log as well.
            rc, output = self.run_panel_fixture(continue_run=run)
        self.assertEqual(rc, 0, output)
        self.assertEqual((run / "boot-01-retry-1/outcome").read_text(), "DEPLOYED\n")
        self.assertFalse((run / "boot-01-retry-1/panel-pre-gate.log").exists())
        self.assertEqual((run / "boot-02/outcome").read_text(), "PASS\n")
        calls = [args[-1] for _, args, *_ in self.calls("ssh")]
        self.assertEqual(sum(" deploy " in command and command.endswith("/apply.log") for command in calls), 1)
        self.assertEqual(sum(command.endswith(" /sbin/reboot") for command in calls), 1)

    def test_resume_retries_partial_bindfs_apply_even_when_live_files_now_match(self):
        record, _, _ = self.prepare_pad1_deploy_replay()
        manifest = self.write("manifest.tsv", (self.root / "userland/manifest.tsv").read_text())
        self.write("SHA256SUMS", checksum_text({
            "manifest.tsv": sha(manifest.read_bytes()), "install.sh": "a" * 64,
            NATIVE_PATH: sha(b"new signed plugin fixture"),
            "files/gpu-nativeadrenometal/addon.link": sha(NATIVE_DEST.encode()),
        }))
        self.state["live_by_boot"]["1"] = self.state["live_by_boot"]["2"]
        self.state["deploy_error_after_apply"] = True
        with patch("pad_userland_gate.signatures", return_value={"arm64e": "ab" * 20}):
            rc, output = self.run_panel_fixture("--userland", self.root / "userland", "--expect-record", record)
            self.assertEqual(rc, 1, output)
            self.assertIn("Pre-write userland manifest matches", output)
            self.assertIn("FAIL userland-mismatch", output)
            run = self.run_folder()
            self.change_fake_state(deploy_error_after_apply=False)
            rc, output = self.run_panel_fixture(continue_run=run)
        self.assertEqual(rc, 0, output)
        self.assertEqual((run / "boot-01-retry-1/outcome").read_text(), "DEPLOYED\n")
        self.assertFalse((run / "boot-01-retry-1/panel-pre-gate.log").exists())
        self.assertEqual((run / "boot-02/outcome").read_text(), "PASS\n")

    def test_replays_pad1_real_crash_after_boot_2_and_rolls_back(self):
        record, pre_deploy, boot2 = self.prepare_pad1_deploy_replay()
        new_crash = "WindowServer-2026-12-04-042146.ips"
        old_nam = "old signed plugin fixture"
        addon = ADRENO_ADDON + "NativeAdrenoMetal"
        cryptex = ADRENO_FRAMEWORKS[1] + "NativeAdrenoMetal"
        self.register_rollback_userland(old_nam, NATIVE_DEST, {addon: NATIVE_DEST})
        self.state["crash_reports"].append([new_crash, boot2 + 43])
        self.state["boot_epochs"].update({"3": boot2 + 300, "4": boot2 + 600})
        self.state["live_by_boot"]["4"] = {addon: [sha(cryptex.encode()), sha(old_nam.encode()), "arm64e=unavailable"]}
        with patch("pad_userland_gate.signatures", return_value={"arm64e": "ab" * 20}):
            rc, output = self.run_tool("--userland", self.root / "userland", "--expect-record", record,
                                       "--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn(f"expected pre-deploy WindowServer crash report {pre_deploy}", output)
        self.assertIn(f"Boot 2: FAIL gui-dead (new WindowServer crash report {new_crash})", output)
        self.assertIn("Rollback verified. ESP and userland restored", output)
        self.assertTrue(any("rollback" in row[1] for row in self.calls("writer1")))
        state = json.loads((self.root / "state.json").read_text())
        self.assertEqual(state["mode"], "macos")
        self.assertEqual(state["live_userland"][NATIVE_DEST][1], sha(old_nam.encode()))
        self.assertIn(sha(b"new signed plugin fixture"), (self.run_folder() / "userland/updates.tsv").read_text())
        self.assertIn(sha(old_nam.encode()), (self.run_folder() / "rollback/userland/updates.tsv").read_text())

    def test_deploy_reboot_falls_back_after_sixty_seconds_without_ssh_loss(self):
        self.prepare_userland_overlay()
        self.state["orderly_reboot_stalls"] = True
        self.env["PAD_INSTALL_POLL_SECONDS"] = "5"
        pauses = []
        base = time.monotonic()
        clock = Mock(wraps=time)
        # Frozen virtual clock: real scheduling never enters it, so the SSH-loss
        # deadline is decided by virtual time alone (CI run 47818414934 leaked the
        # real clock in and the poll loop ended 2.4 s short of the 60 s deadline).
        clock.monotonic.side_effect = lambda: base + sum(pauses)
        def pause(seconds):
            pauses.append(seconds)
            if seconds == 0.02:
                time.sleep(seconds)  # Let the real capture subprocess record its start before the orderly reboot.
        clock.sleep.side_effect = pause
        decisions = []
        real_log = Install.log
        def log(self, message):
            if "console reboot fallback" in message:
                decisions.append(clock.monotonic())
            return real_log(self, message)
        with patch("pad_install.time", clock), patch.object(Install, "log", log):
            rc, output = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 0, output)
        self.assertIn("SSH did not disconnect within 60 s. Using the console reboot fallback.", output)
        self.assertEqual(len(decisions), 1)
        # The fallback is decided by the virtual clock crossing the 60 s deadline, not by summed wall time.
        self.assertGreaterEqual(decisions[0], base + 60)
        self.assertIn("Boot 2: PASS", output)
        calls = self.calls()
        orderly = next(i for i, (name, args, *_) in enumerate(calls) if name == "ssh" and args[-1].endswith("/sbin/reboot"))
        reset = self.console_command_index("reset fastboot", calls)
        fastboot = next(i for i, (name, args, *_) in enumerate(calls) if name == "fastboot" and args[2:] == ["reboot"])
        captures = [i for i, (name, args, *_) in enumerate(calls)
                    if name == "usb-console" and "--send" not in args and Path(args[-1]).parent.name == "boot-02"]
        before_orderly, before_fastboot = captures
        self.assertLess(before_orderly, orderly)
        self.assertLess(orderly, reset)
        self.assertLess(reset, before_fastboot)
        self.assertLess(before_fastboot, fastboot)
        self.assertEqual(calls[fastboot][1], ["-s", self.units[self.pad].serial, "reboot"])
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_matching_installed_manifest_and_live_files_skip_supplied_deployment(self):
        self.prepare_userland_overlay()
        self.stage_expected("new contents")
        rc, output = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 0, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertNotIn("Userland deployment verified", output)
        self.assertFalse((self.run_folder() / "boot-02").exists())
        self.assertFalse(any(args[-1].endswith("/sbin/reboot") for _, args, *_ in self.calls("ssh")))

    def test_matching_installed_manifest_with_stale_live_bytes_deploys_and_reboots(self):
        self.prepare_userland_overlay()
        self.stage_expected("new contents")
        self.state["live_userland"][TARGET][1] = sha(b"stale live file")
        manifest_sha = sha((self.root / "manifest.tsv").read_bytes())
        self.write("SHA256SUMS", checksum_text({"manifest.tsv": manifest_sha, "install.sh": "a" * 64,
                                               "files/unit/piano-test": sha(b"new contents")}))
        rc, output = self.run_tool("--userland", self.root / "userland")
        self.assertEqual(rc, 0, output)
        self.assertIn("Pre-write userland manifest matches", output)
        self.assertIn("Boot 1: DEPLOYED", output)
        self.assertIn("Boot 2: PASS", output)

    def test_signed_release_requests_preservation_and_still_reports_apply_failure(self):
        self.prepare_userland_overlay()
        cdhash = "42" * 20
        fixture = self.image.with_suffix(".fixture")
        cfg = json.loads(fixture.read_text())
        fixture.write_text(json.dumps(dict(cfg, cdhash=cdhash)))
        self.state["deploy_error"] = True
        with patch("pad_userland_gate.signatures", return_value={"arm64e": cdhash}):
            rc, output = self.run_tool("--userland", self.root / "userland", "--rollback-on-fail")
        self.assertEqual(rc, 1, output)
        self.assertIn("Userland deploy failed", output)
        self.assertIn("Boot 1: FAIL userland-mismatch", output)
        self.assertFalse((self.run_folder() / "boot-02").exists())
        self.assertIn("Rollback command:", output)
        self.assertEqual(len(self.calls("writer2")), 1)
        commands = (shlex.split(row[1][-1]) for row in self.calls("ssh"))
        apply = next(args for args in commands if "pad-install" in args)
        self.assertEqual(apply[-6:-2], ["deploy", "1", "", "a" * 64])

    def test_windowserver_console_owner_does_not_count_as_a_logged_in_user(self):
        self.setup_image()
        self.state["console_user"] = "_windowserver"
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertIn("no logged-in console user was observed", output)
        self.assertFalse(any("caffeinate" in row[1][-1] for row in self.calls("ssh")))

    def test_no_userland_refuses_stale_manifest_before_writer(self):
        self.setup_image()
        path = self.root / "manifest.tsv"
        path.write_text(path.read_text().replace(sha(b"test contents"), sha(b"stale")))
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("REFUSE userland-mismatch", output)
        self.assertIn(TARGET, output)
        self.assertIn(sha(b"stale"), output)
        self.assertFalse(self.calls("writer2"))
        self.assertFalse(list(self.locks.iterdir()))

    def test_ssh_preflight_refuses_before_maintenance(self):
        self.setup_image()
        self.state.update(mode="macos", boot=1)
        path = self.root / "manifest.tsv"
        path.write_text(path.read_text().replace(sha(b"test contents"), sha(b"stale")))
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("REFUSE userland-mismatch", output)
        self.assertEqual([row[0] for row in self.calls()], ["ssh"])

    def test_ssh_manifest_is_checked_before_console_reset_to_abl(self):
        self.pad = "pad1"
        self.state.update(serial=self.units[self.pad].serial, mode="macos", boot=1)
        self.setup_image()
        record = self.write("prior.json", '{"files":{"prior":"fixture"}}')
        with patch.object(self, "maintenance_fixture", wraps=self.maintenance_fixture) as maintenance:
            rc, output = self.run_tool("--expect-record", record)
        self.assertEqual(rc, 0, output)
        maintenance.assert_not_called()
        self.assertIn("macOS manifest read over SSH.", output)
        self.assertLess(output.index("Pre-write userland manifest matches"), output.index("Sending 'reset fastboot'"))
        calls = self.calls()
        manifest = next(i for i, (name, args, *_) in enumerate(calls) if name == "ssh" and args[-1].endswith("/manifest.tsv"))
        reset = calls.index(self.calls("usb-console")[0])
        self.assertLess(manifest, reset)
        self.assertEqual(calls[reset][1], ["--device", "/dev/cu.usbmodemPIANO0A0B00C31", "--send", "reset fastboot",
                                          "--capture", "8", "--log-dir", str(self.run_folder() / "preflight-console")])
        self.assertEqual(calls[reset + 1][0:2], ["fastboot", ["-s", "0a0b00c3", "devices"]])
        self.assertIn("Boot 1: PASS", output)

    def test_unreachable_ssh_uses_console_then_maintenance_manifest(self):
        self.setup_image()
        self.state.update(mode="macos-no-ssh", boot=1)
        with patch.object(self, "maintenance_fixture", wraps=self.maintenance_fixture) as maintenance:
            rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        maintenance.assert_called_once()
        self.assertIn("macOS manifest unavailable over SSH. Using the maintenance manifest.", output)
        self.assertLess(output.index("Sending 'reset fastboot'"), output.index("Maintenance ready"))
        self.assertIn("Pre-write userland manifest matches", output)
        self.assertEqual(self.calls("usb-console")[0][1][:4],
                         ["--device", "/dev/cu.usbmodemPIANO0C0D00931", "--send", "reset fastboot"])
        self.assertIn("[exit 255]", (self.run_folder() / "preflight-ssh.log").read_text())
        self.assertIn("Boot 1: PASS", output)

    def test_startup_reuses_serial_matched_maintenance(self):
        self.setup_image()
        self.state["mode"] = "maint"
        rc, output = self.run_tool()
        self.assertEqual(rc, 0, output)
        self.assertIn("Continuing from the existing maintenance RAM boot for pad2 (0c0d0093)", output)
        self.assertFalse(any("--send" in row[1] for row in self.calls("usb-console")))
        self.assertFalse(any(row[1][2] in ("boot", "getvar") for row in self.calls("fastboot")))
        self.assertIn("androidboot.serialno=0c0d0093", self.calls("maint-shell")[0][1][0])
        self.assertIn("Boot 1: PASS", output)

    def test_startup_does_not_use_foreign_maintenance(self):
        self.setup_image()
        self.state.update(mode="maint", maintenance_serial="0a0b00c3")
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("not in ABL fastboot", output)
        self.assertFalse(self.calls("writer2"))
        self.assertEqual(len(self.calls("maint-shell")), 1)

    def test_stale_expected_record_refuses_on_live_hash_even_with_a_matching_receipt(self):
        self.setup_image()
        self.state.update(mode="macos", boot=1, live_esp_sha=self.backup_sha)
        expected = self.write("prior.json", json.dumps({"image": {"path": "esp.img", "sha256": self.digest},
                                                        "files": {"prior": "fixture"}}))
        self.write("runs/20261205-234505-pad2-fixture/install-complete.json", json.dumps({"sha": self.digest}))
        rc, output = self.run_tool("--expect-record", expected)
        self.assertEqual(rc, 1, output)
        for value in (str(expected), self.digest, self.backup_sha, "live SSH readback"):
            self.assertIn(value, output)
        self.assertEqual({row[0] for row in self.calls()}, {"ssh"})

    def test_stale_expected_record_uses_last_verified_receipt_for_this_pad(self):
        self.setup_image()
        self.state.update(mode="macos", boot=1, live_esp_sha=None)
        expected = self.write("prior.json", json.dumps({"image": "esp.img", "sha256": self.digest,
                                                        "files": {"prior": "fixture"}}))
        for stamp, stored_pad, stored_sha in (("234503", "pad2", self.digest), ("234505", "pad2", self.backup_sha),
                                              ("234507", "pad1", self.digest)):
            self.write(f"runs/20261205-{stamp}-{stored_pad}-fixture/install-complete.json",
                       json.dumps({"sha": stored_sha}))
        self.write("runs/20261205-234508-pad2-fixture/install-intent.json", json.dumps({"sha": self.digest}))
        rc, output = self.run_tool("--expect-record", expected)
        self.assertEqual(rc, 1, output)
        self.assertIn(self.digest, output)
        self.assertIn(self.backup_sha, output)
        self.assertIn("last verified ESP receipt", output)
        self.assertIn("234505-pad2-fixture", output)
        self.assertEqual({row[0] for row in self.calls()}, {"ssh"})

    def test_matching_live_expected_record_proceeds_to_the_writer(self):
        self.setup_image()
        self.state.update(mode="macos", boot=1, live_esp_sha=self.backup_sha)
        expected = self.write("prior.json", json.dumps({"image": "esp.img", "sha256": self.backup_sha,
                                                        "files": {"prior": "fixture"}}))
        rc, output = self.run_tool("--expect-record", expected)
        self.assertEqual(rc, 0, output)
        self.assertLess(output.index("Installed ESP SHA-256 matches --expect-record"), output.index("Sending 'reset fastboot'"))
        self.assertEqual(self.calls("writer2")[0][1][-2:], ["--expect-record", str(expected)])

    def test_pad1_default_record_gets_the_same_hash_check(self):
        self.pad = "pad1"
        self.setup_image()
        self.state.update(serial=self.units[self.pad].serial, mode="macos", boot=1, live_esp_sha=self.backup_sha)
        expected = self.write("prior.json", json.dumps({"image": "esp.img", "sha256": self.digest,
                                                        "files": {"prior": "fixture"}}))
        with patch("pad_install.PAD1_EXPECT", expected):
            rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn(self.digest, output)
        self.assertIn(self.backup_sha, output)
        self.assertEqual({row[0] for row in self.calls()}, {"ssh"})

    def test_console_reset_without_abl_times_out_before_maintenance(self):
        self.setup_image()
        self.state.update(mode="macos", boot=1, gui_reset_failure=True)
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("not in ABL fastboot after the USB console reset", output)
        self.assertIn("PianoDwc3: reset fastboot", (self.run_folder() / "preflight-console.log").read_text())
        self.assertEqual(len(self.calls("usb-console")), 1)
        fastboot = self.calls("fastboot")
        self.assertGreater(len(fastboot), 1)
        self.assertTrue(all(args == ["-s", "0c0d0093", "devices"] for _, args, *_ in fastboot))
        self.assertFalse(self.calls("writer2"))
        self.assertFalse(list(self.locks.iterdir()))

    def test_override_is_logged_and_stale_bytes_cannot_pass(self):
        self.setup_image()
        path = self.root / "manifest.tsv"
        path.write_text(path.read_text().replace(sha(b"test contents"), sha(b"stale")))
        self.state["live_userland"][TARGET][1] = sha(b"stale")
        rc, output = self.run_tool("--ack-userland-mismatch", "testing an old deployment")
        self.assertEqual(rc, 1, output)
        log = self.run_folder() / "run.log"
        self.assertIn("ACK userland-mismatch: testing an old deployment", log.read_text())
        self.assertIn(f"expected SHA-256 {sha(b'test contents')}, live {sha(b'stale')}", output)
        self.assertIn("Boot 1: FAIL userland-mismatch", output)
        self.assertEqual((self.run_folder() / "boot-01/outcome").read_text(), "FAIL userland-mismatch\n")
        self.assertNotIn("Boot 1: PASS", output)
        self.assertEqual(len(self.calls("writer2")), 1)

    def test_manifest_read_failure_refuses_before_writer(self):
        self.setup_image()
        self.state["maintenance_manifest_unavailable"] = True
        rc, output = self.run_tool()
        self.assertEqual(rc, 1, output)
        self.assertIn("simulated maintenance manifest read failure", output)
        self.assertIn("REFUSE userland-mismatch", output)
        self.assertIn("Installed macOS is back on SSH.", output)
        self.assertFalse(self.calls("writer2"))

    def test_later_boot_verifies_again_before_pass(self):
        self.setup_image()
        self.state["live_by_boot"] = {"2": {TARGET: ["-", sha(b"stale"), "-"]}}
        rc, output = self.run_tool("--boots", "3")
        self.assertEqual(rc, 1, output)
        self.assertIn("Boot 1: PASS", output)
        self.assertIn("Boot 2: FAIL userland-mismatch", output)
        self.assertFalse((self.run_folder() / "boot-03").exists())
        self.assertEqual(sum("pad-userland-live" in row[1][-1] for row in self.calls("ssh")), 2)

    def test_metadata_repair_previews_before_explicit_apply(self):
        source = self.write("userland/root" + TARGET, "new contents")
        self.write("userland/deployment.tsv",
                   f"tablet_path\tsha256\tmode\towner\n{TARGET}\t{sha(source.read_bytes())}\t0755\troot:wheel\n")
        install = self.write("install.sh", "# staged installer\n")
        manifest = self.write("manifest.tsv", "# existing stage\n")
        self.write("SHA256SUMS", f"{'a' * 64}  manifest.tsv\n{sha(install.read_bytes())}  install.sh\n")
        self.env["PAD_INSTALL_FASTBOOT"] = str(self.root / "unused-fastboot")
        self.env["PAD_INSTALL_SUDO_SECRET"] = str(self.root / "not-needed-for-preview")
        self.state["mode"] = "macos"
        rc, output = self.run_tool("--userland", self.root / "userland", repair=True)
        self.assertEqual(rc, 0, output)
        self.assertIn("metadata repair dry run", output)
        self.assertIn(sha(manifest.read_bytes()), output)
        self.assertIn(f"{TARGET}: no installed manifest row", output)
        self.assertEqual([row[0] for row in self.calls()], ["ssh"] * 3)
        self.assertFalse((self.root / "uploaded.tar").exists())

        self.env["PAD_INSTALL_SUDO_SECRET"] = str(self.root / "sudo.secret")
        rc, output = self.run_tool("--userland", self.root / "userland", "--apply-metadata", repair=True)
        self.assertEqual(rc, 0, output)
        self.assertLess(output.index("dry run"), output.index("repair verified"))
        with tarfile.open(self.root / "uploaded.tar") as bundle:
            self.assertEqual(set(bundle.getnames()), {"manifest.tsv", "SHA256SUMS", "updates.tsv", "destinations"})
            self.assertEqual(bundle.extractfile("updates.tsv").read(), b"")
            self.assertEqual(bundle.extractfile("destinations").read(), b"")


class OfflineTests(unittest.TestCase):
    def test_pad1_adapter_verifies_gpt_and_maps_expected_record(self):
        with tempfile.TemporaryDirectory(dir=HERE) as temp:
            root = Path(temp)
            (root / "final-gpt-head.bin").write_bytes(b"head")
            (root / "final-gpt-tail.bin").write_bytes(b"tail")
            writer = root / "writer.py"
            writer.write_text("import json, sys\nfrom pathlib import Path\n"
                              "GPT_DIR = Path(__file__).parent\n"
                              "def main(): print(json.dumps(sys.argv[1:]))\n")
            record = root / "installed record.json"
            record.write_text("{}")
            command = [sys.executable, "-B", str(HERE.parent / "esp-write-pad1.py"),
                       "--legacy-writer", str(writer), "--out", str(root),
                       "--gpt-head", sha(b"head"), "--gpt-tail", sha(b"tail"),
                       "--log", str(root / "writer.log"), "install",
                       "--new", "new.img", "--new-sha", "a" * 64,
                       "--expect-record", str(record), "--backup-dir", str(root / "backup")]
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            args = json.loads(result.stdout)
            self.assertEqual(args[args.index("--expect-files") + 1], str(record))
            (root / "final-gpt-tail.bin").write_bytes(b"wrong")
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("differ from the recorded Pad1 pins", result.stderr)

    def test_trust_cache_offset_and_version(self):
        self.assertEqual(module_count(cache(40)), 40)
        for data in (cache(41), cache(0), cache(1)[:-1], cache(2)[:4], cache(1)[:8] + b"\0" * 24):
            with self.subTest(length=len(data)), self.assertRaises(Stop):
                module_count(data)

    def test_sdam_preserves_adjacent_bytes(self):
        with tempfile.TemporaryDirectory(dir=HERE) as temp:
            nvmem = Path(temp) / "sdam"
            for flag, before, after in ((False, 0xA2, 0xA2), (True, 0, 0xA1)):
                nvmem.write_bytes(b"x" * 72 + bytes((0xFA, before, 0x58)) + b"suffix")
                cmd = sdam_command(flag).replace(NVMEM, str(nvmem))
                result = subprocess.run(["/bin/sh", "-c", cmd], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(nvmem.read_bytes(), b"x" * 72 + bytes((0xFA, after, 0)) + b"suffix")

    def test_merge_preserves_existing_rows_and_launch_settings(self):
        old_sha, new_sha = sha(b"old"), sha(b"new")
        manifest = f"# manifest\nunit\tdaemon\t0\t0644\troot\twheel\t{old_sha}\tfiles/unit/job\t{TARGET}\tcom.test.job\n"
        sums = f"{sha(manifest.encode())}  manifest.tsv\n{old_sha}  files/unit/job\n{old_sha}  install.sh\n"
        update = File(TARGET, new_sha, "0644", "root:wheel", Path("fixture"))
        new_manifest, new_sums, uploads = merge_stage(manifest, sums, {TARGET: update})
        self.assertEqual(new_manifest, manifest.replace(old_sha, new_sha))
        self.assertIn(f"{new_sha}  files/unit/job", new_sums)
        self.assertEqual(uploads, {"files/unit/job": update})

    def test_captured_pad2_failure_and_metadata_repair(self):
        manifest = (CAPTURE / "before-manifest.tsv").read_text()
        sums = (CAPTURE / "before-SHA256SUMS").read_text()
        old = {name: digest for digest, name in (line.split("  ") for line in sums.splitlines())}
        self.assertEqual(old["manifest.tsv"], "945c2940ecd8dd74b1a52dbe6d113ccc6db2d9b25d184a65e1024390906dfb64")
        self.assertEqual(sha(manifest.encode()), "dcadd6f2a411bed777246bdcea008aea8dcddaaecaf7b8b43985f5066d595116")
        with self.assertRaises(ValueError) as error:
            merge_stage(manifest, sums, {})
        self.assertEqual(str(error.exception).splitlines()[1:], [
            f"SHA256SUMS:100 (manifest.tsv): recorded SHA-256 {old['manifest.tsv']}, actual {sha(manifest.encode())}"
        ])

        release = File(NATIVE_DEST, NATIVE_NEW, "0755", "root:wheel", Path("fixture"))
        changes = {NATIVE_DEST.casefold(): release}
        for staged_native in (old[NATIVE_PATH], NATIVE_NEW):
            with self.subTest(staged_native=staged_native):
                # The capture contains metadata only. Model hashes returned for unchanged and hand-updated stages.
                actual = {**old, "manifest.tsv": sha(manifest.encode()), "SHA256SUMS": sha(sums.encode()),
                          NATIVE_PATH: staged_native}
                repaired, rehashed, preview = repair_stage(manifest, sums, changes, lambda _: actual.copy())
                self.assertEqual(repaired, manifest.replace(old[NATIVE_PATH], staged_native))
                self.assertEqual(rehashed, checksum_text({**old, "manifest.tsv": sha(repaired.encode()),
                                                         NATIVE_PATH: staged_native}))
                self.assertEqual(merge_stage(repaired, rehashed, {})[:2], (repaired, rehashed))
                self.assertTrue(any("SHA256SUMS (manifest.tsv)" in line for line in preview))
                if staged_native == NATIVE_NEW:
                    self.assertTrue(any(line.startswith(f"manifest.tsv:84 ({NATIVE_DEST})") for line in preview))
                else:
                    self.assertTrue(any(line.startswith(f"Pending regular deployment for {NATIVE_DEST}") for line in preview))

        with self.assertRaisesRegex(ValueError, "manifest.tsv:84 .*actual SHA-256"):
            repair_stage(manifest, sums, changes, lambda _: {**actual, NATIVE_PATH: "b" * 64})

    def test_verification_reports_each_bad_metadata_row(self):
        digest = sha(b"staged")
        row = f"unit\tfile\t1\t0755\troot\twheel\t{digest}\tfiles/unit/job\t{TARGET}\t-"
        manifest = f"# header\n{row}\n{row}\ninvalid\n"
        sums = f"{digest}  files/unit/job\n{digest}  files/unit/job\nmalformed\n{digest}  manifest.tsv\n"
        with self.assertRaises(ValueError) as error:
            merge_stage(manifest, sums, {})
        for detail in ("SHA256SUMS:2: duplicate path", "SHA256SUMS:3: invalid checksum row",
                       "manifest.tsv:3", "manifest.tsv:4", "SHA256SUMS:4 (manifest.tsv)",
                       "SHA256SUMS: missing install.sh entry"):
            self.assertIn(detail, str(error.exception))
        with self.assertRaisesRegex(ValueError, "manifest.tsv:2 .*SHA256SUMS is missing the staged path"):
            merge_stage(f"# header\n{row}\n", f"{digest}  install.sh\n", {})

    def test_metadata_repair_shell_checks_stage_and_never_runs_installer(self):
        username = pwd.getpwuid(os.getuid()).pw_name
        group = grp.getgrgid(os.getgid()).gr_name
        with tempfile.TemporaryDirectory(dir=HERE) as temp:
            root = Path(temp).resolve()
            stage = root / "userland"
            (stage / "files").mkdir(parents=True)
            payload = stage / "files/live"
            payload.write_bytes(b"installed payload")
            marker = root / "installer-ran"
            installer = stage / "install.sh"
            installer.write_text(f"touch {shlex.quote(str(marker))}\n")
            manifest = stage / "manifest.tsv"
            manifest.write_bytes(b"# installed manifest\n")
            sums = stage / "SHA256SUMS"
            baseline = {"manifest.tsv": sha(b"old manifest"), "install.sh": sha(installer.read_bytes()),
                        "files/live": sha(payload.read_bytes())}
            old_sums = checksum_text(baseline).encode()
            sums.write_bytes(old_sums)
            repaired_sums = checksum_text({**baseline, "manifest.tsv": sha(manifest.read_bytes())}).encode()

            scan = HASH_STAGE.replace("/private/var/piano/userland", str(stage))
            cmd = ["/bin/sh", "-c", scan, "fake-scan", "files/live", "install.sh", "manifest.tsv", "SHA256SUMS"]
            result = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f"{sha(old_sums)}  SHA256SUMS", result.stdout)
            (stage / "files/linked").symlink_to(payload)
            result = subprocess.run([*cmd[:4], "files/linked", "files/missing"], capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("stage file files/linked", result.stderr)
            self.assertIn("stage file files/missing", result.stderr)

            archive = root / "metadata.tar"
            with tarfile.open(archive, "w") as bundle:
                for name, data in (("manifest.tsv", manifest.read_bytes()), ("SHA256SUMS", repaired_sums),
                                   ("updates.tsv", b""), ("destinations", b"")):
                    entry = tarfile.TarInfo(name)
                    entry.size = len(data)
                    bundle.addfile(entry, io.BytesIO(data))
            apply = (APPLY.replace("/private/var/piano/userland", str(stage))
                     .replace("/private/var/db/piano-userland", str(root / "state"))
                     .replace("-o root -g wheel", f"-o {username} -g {group}"))
            cmd = ["/bin/sh", "-c", apply, "fake-apply", str(archive), sha(archive.read_bytes()),
                   sha(manifest.read_bytes()), sha(old_sums), "repair"]
            payload.write_bytes(b"changed since preview")
            result = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertIn("files/live: FAILED", result.stdout)
            self.assertEqual(sums.read_bytes(), old_sums)
            self.assertFalse(marker.exists())

            payload.write_bytes(b"installed payload")
            result = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertEqual(sums.read_bytes(), repaired_sums)
            self.assertEqual(payload.read_bytes(), b"installed payload")
            self.assertFalse(marker.exists())
            backups = root.glob("userland-rollback.*/stage/SHA256SUMS")
            self.assertEqual([backup.read_bytes() for backup in backups], [old_sums])

    def test_tablet_apply_script_parses(self):
        result = subprocess.run(["/bin/sh", "-n"], input=APPLY, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_tablet_apply_and_restore_on_failure_in_scratch_tree(self):
        username = pwd.getpwuid(os.getuid()).pw_name
        group = grp.getgrgid(os.getgid()).gr_name
        for fail in (False, True):
            with self.subTest(fail=fail), tempfile.TemporaryDirectory(dir=HERE) as temp:
                root = Path(temp).resolve()
                stage = root / "userland"
                stage.mkdir()
                dest = root / "piano-test"
                dest.write_bytes(b"before")
                new = b"installed bytes"
                rel = "files/unit/test"
                installer = stage / "install.sh"
                installer.write_text(f"""
set -e
s=$(dirname "$0")
if [ -f "$s/{rel}" ]; then
    cp "$s/{rel}" {shlex.quote(str(dest))}
    chmod 0755 {shlex.quote(str(dest))}
    exit {int(fail)}
fi
""")
                old_manifest = b"# original manifest\n"
                old_sums = f"{sha(old_manifest)}  manifest.tsv\n{sha(installer.read_bytes())}  install.sh\n".encode()
                (stage / "manifest.tsv").write_bytes(old_manifest)
                (stage / "SHA256SUMS").write_bytes(old_sums)
                archive = root / "update.tar"
                new_manifest = b"# updated manifest\n"
                new_sums = (f"{sha(new_manifest)}  manifest.tsv\n{sha(installer.read_bytes())}  install.sh\n"
                            f"{sha(new)}  {rel}\n").encode()
                updates = f"{rel}\t0755\t{username}:{group}\t{dest}\t{sha(new)}\n".encode()
                with tarfile.open(archive, "w") as bundle:
                    for name, data in ((rel, new), ("manifest.tsv", new_manifest), ("SHA256SUMS", new_sums),
                                       ("destinations", f"{dest}\n".encode()), ("updates.tsv", updates)):
                        entry = tarfile.TarInfo(name)
                        entry.size = len(data)
                        bundle.addfile(entry, io.BytesIO(data))
                cmd = (APPLY.replace("/private/var/piano/userland", str(stage))
                       .replace("/private/var/db/piano-userland", str(root / "state"))
                       .replace("-o root -g wheel", f"-o {username} -g {group}"))
                result = subprocess.run(["/bin/sh", "-c", cmd, "fake-apply", str(archive), sha(archive.read_bytes()),
                                         sha(old_manifest), sha(old_sums)], capture_output=True, text=True)
                self.assertEqual(result.returncode, int(fail), result.stdout + result.stderr)
                self.assertEqual(dest.read_bytes(), b"before" if fail else new)
                self.assertEqual((stage / "manifest.tsv").read_bytes(), old_manifest if fail else new_manifest)
                copies = list(root.glob("userland-rollback.*/live" + str(dest)))
                self.assertEqual([copy.read_bytes() for copy in copies], [b"before"])

    def test_userland_refuses_symlink_source(self):
        with tempfile.TemporaryDirectory(dir=HERE) as temp:
            root = Path(temp)
            real = root / "real"
            real.write_bytes(b"test")
            link = root / "root" / TARGET[1:]
            link.parent.mkdir(parents=True)
            link.symlink_to(real)
            (root / "deployment.tsv").write_text(
                f"tablet_path\tsha256\tmode\towner\n{TARGET}\t{sha(b'test')}\t0755\troot:wheel\n")
            with self.assertRaises(ValueError):
                deployment(root)


if __name__ == "__main__":
    unittest.main()
