import json
import os
from pathlib import Path
import sys
import tempfile
from time import monotonic
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from pad_gui_alive import BootIdentity, GuiDead, GuiUnverified, pre_deploy_reports, sample_windowserver, verify_metal
from pad_install import Install


HERE = Path(__file__).resolve().parent
BOOT = 1796325848
SESSION = "BC3D5061-70BF-4F3E-9FCA-E7BB67984D26"
CDHASH = "ab" * 20
DPU = "target=120 frames=15440 content_frames=7600 fail_frames=0/0"
LATCH = "PianoDpu: flips: 37 in the last 60 s (15440 in all: latch mean 4000 us"
COPIES = "NativeGopDisplay: 15452 swaps submitted, 15441 shown, 0 dropped, 0 ticks stalled; 1 copies mean 500 us"
BOOT_OUTPUT = "{ sec = 1796325848, usec = 0 } Fri Dec  4 03:24:08 2026"

# Run the actual remote command through a shell. Redirect absolute paths for
# sudo and tablet resources while keeping the host's shell, sed and date.
FAKE_COMMAND = r'''#!/usr/bin/env python3
import json
import os
from pathlib import Path
import shlex
import struct
import sys

root = Path(sys.argv[0]).resolve().parent
name = Path(sys.argv[0]).name
args = sys.argv[1:]

if name == "ssh":
    assert args[-2] == "leo@fake-tablet"
    command = args[-1]
    if command == "true":
        assert "-n" in args and not sys.stdin.buffer.read()
        sys.exit(0)
    assert "-n" not in args
    executable, rest = command.split(" ", 1)
    assert executable in ("/usr/bin/sudo", "/usr/sbin/sysctl")
    os.execv("/bin/sh", ["/bin/sh", "-c", shlex.quote(str(root / Path(executable).name)) + " " + rest])

if name == "sudo":
    assert args[:5] == ["-S", "-p", "", "/bin/sh", "-c"]
    secret = sys.stdin.buffer.readline()
    if not secret.rstrip(b"\r\n") or (os.getenv("GUI_TEST_FIXTURE_SECRET") and secret != b"fixture-secret\n"):
        sys.exit("fake sudo: missing or invalid stdin credential")
    script = args[5]
    for tool in ("/usr/sbin/sysctl", "/usr/bin/pgrep", "/bin/ps", "/usr/bin/stat", "/usr/bin/codesign", "/usr/bin/log",
                 "/sbin/dmesg"):
        script = script.replace(tool, shlex.quote(str(root / Path(tool).name)))
    for directory in ("/Library/Logs/DiagnosticReports", "/private/var/tmp"):
        script = script.replace(directory, str(root / Path(directory).name))
    os.environ["GUI_TEST_ROOT_PROBE"] = "1"
    os.execv("/bin/sh", ["/bin/sh", "-c", script, *args[6:]])

if name == "sysctl":
    if args == ["-b", "machdep.piano_dpu_flip_ring"]:
        total = os.getenv("GUI_TEST_RING_TOTAL")
        if total is None:
            sys.exit(1)
        total = int(total)
        count = min(total, 8192)
        sys.stdout.buffer.write(struct.pack("<6I2Q", 0x31524650, 1, 56, 32, 8192, count, total - count, total))
        sys.exit(0)
    assert args[0] == "-n"
    for key in args[1:]:
        privileged = os.getenv("GUI_TEST_ROOT_PROBE")
        if key == "kern.boottime":
            print(os.getenv("GUI_TEST_ROOT_BOOTTIME", os.environ["GUI_TEST_BOOTTIME"]) if privileged
                  else os.environ["GUI_TEST_BOOTTIME"])
        elif key == "kern.bootsessionuuid":
            print(os.getenv("GUI_TEST_ROOT_SESSION", os.environ["GUI_TEST_SESSION"]) if privileged
                  else os.environ["GUI_TEST_SESSION"])
        else:
            assert key == "machdep.piano_dpu_idle_state"
            print(os.environ["GUI_TEST_DPU"])
elif name == "dmesg":
    assert not args
    print(os.environ["GUI_TEST_DMESG"])
elif name == "pgrep":
    assert args == ["-x", "WindowServer"]
    if os.getenv("GUI_TEST_WS_ABSENT"):
        sys.exit(1)
    print("172")
elif name == "ps":
    assert args == ["-p", "172", "-o", "state=", "-o", "lstart="]
    print("S   Fri Dec  4 03:24:13 2026")
elif name == "stat":
    assert args[:2] == ["-f", "%B"] and len(args) == 3
    print(json.loads(os.environ["GUI_TEST_REPORT_BIRTH"])[Path(args[2]).name])
elif name == "codesign":
    assert args[:3] == ["-dvvv", "--arch", "arm64e"]
    assert Path(args[3]).read_bytes() == b"test Cryptex binary"
    print("CDHash=" + "ab" * 20, file=sys.stderr)
elif name == "log":
    assert args[:8] == ["show", "--style", "ndjson", "--no-pager", "--info", "--debug", "--start", "@1796325853"]
    assert args[8] == "--predicate" and "processIdentifier == 172" in args[9]
    print('{"count":0,"finished":1}')
else:
    raise AssertionError(name)
'''


class GuiProbeShellTests(unittest.TestCase):
    def setUp(self):
        fixture = tempfile.TemporaryDirectory(prefix="probe-shell-", dir=HERE)
        self.addCleanup(fixture.cleanup)
        self.root = Path(fixture.name).resolve()
        fake = self.root / "fake-command"
        fake.write_text(FAKE_COMMAND)
        fake.chmod(0o700)
        for name in ("ssh", "sudo", "sysctl", "pgrep", "ps", "stat", "codesign", "log", "dmesg"):
            (self.root / name).symlink_to(fake)
        for name in ("DiagnosticReports", "tmp"):
            (self.root / name).mkdir()
        key = self.root / "ssh-key"
        key.touch()
        secret = self.root / "sudo.secret"
        secret.touch(mode=0o600)
        secret.write_bytes(b"fixture-secret\n")
        self.env = dict(os.environ, GUI_TEST_BOOTTIME=BOOT_OUTPUT, GUI_TEST_SESSION=SESSION, GUI_TEST_DPU=DPU,
                        GUI_TEST_DMESG=f"{LATCH}\n{COPIES}",
                        GUI_TEST_FIXTURE_SECRET="1", TZ="Asia/Singapore", GUI_TEST_ROOT_PROBE="",
                        GUI_TEST_ROOT_SESSION=SESSION, GUI_TEST_WS_ABSENT="", PAD_INSTALL_RUNS=str(self.root / "runs"),
                        PAD_INSTALL_PAD2_SSH_TARGET="leo@fake-tablet", PAD_INSTALL_SSH=str(self.root / "ssh"),
                        PAD_INSTALL_SSH_KEY=str(key), PAD_INSTALL_SUDO_SECRET=str(secret))
        with patch.dict(os.environ, self.env, clear=True):
            self.install = Install(SimpleNamespace(pad="pad2"))
            self.install.configure_ssh(needs_sudo=True)
        self.boot = self.install.boot_identity(self.root / "ssh.log", require_valid_response=True)
        self.assertIsInstance(self.boot, BootIdentity)
        self.assertEqual((self.boot.session, self.boot.epoch), (SESSION, BOOT))
        self.log = self.root / "gui.log"

    def test_sample_and_final_use_stable_uuid_through_sudo(self):
        self.install.env["GUI_TEST_ROOT_BOOTTIME"] = "kern.boottime: { sec = 1796325859, usec = 0 }"
        deadline = monotonic() + 15
        ws, scanout = sample_windowserver(self.install, self.log, deadline, self.boot)
        self.assertEqual(ws, (172, 1796325853))
        self.assertEqual(scanout, {"PianoDpu flips": (15440, True), "NativeGopDisplay swaps": (15441, True)})
        metal = self.root / "Cryptex binary"
        metal.write_bytes(b"test Cryptex binary")
        with patch("pad_gui_alive.CRYPTEX_METAL", str(metal)):
            self.assertEqual(verify_metal(self.install, self.log, deadline, self.boot, ws, {CDHASH}), CDHASH)
        output = self.log.read_text()
        self.assertEqual(output.count("[probe exit 0]"), 2)
        self.assertIn(DPU, output)
        self.assertNotIn("fixture-secret", output)

    def test_live_flip_ring_takes_precedence_over_log_in_dynamic_mode(self):
        self.install.env.update(GUI_TEST_RING_TOTAL="15467", GUI_TEST_DPU="state=refused armed=0")
        _, scanout = sample_windowserver(self.install, self.log, monotonic() + 10, self.boot)
        self.assertEqual(scanout, {"PianoDpu flip ring": (15467, True), "NativeGopDisplay swaps": (15441, True)})

    def test_swap_report_requires_copy_and_ignores_the_external_head(self):
        quiet = COPIES.replace("1 copies", "0 copies")
        self.install.env["GUI_TEST_DMESG"] = "\n".join([
            quiet, COPIES.replace("NativeGopDisplay:", "NativeGopDisplay-ext:")])
        _, scanout = sample_windowserver(self.install, self.log, monotonic() + 10, self.boot)
        self.assertEqual(scanout, {"NativeGopDisplay swaps": (15441, False)})
        self.install.env["GUI_TEST_DMESG"] = "NativeGopDisplay: damage: 5 of 6 frames from their dirty regions" + quiet
        _, scanout = sample_windowserver(self.install, self.log, monotonic() + 10, self.boot)
        self.assertEqual(scanout, {"NativeGopDisplay swaps": (15441, True)})

    def test_root_probe_rejects_a_changed_boot_session(self):
        self.install.env["GUI_TEST_ROOT_SESSION"] = "00000000-0000-4000-8000-000000000002"
        with self.assertRaisesRegex(GuiUnverified, r"root SSH \(exit 1\)"):
            sample_windowserver(self.install, self.log, monotonic() + 5, self.boot)
        output = self.log.read_text()
        self.assertIn(f"PIANO_GUI\tERROR\tmacOS SSH boot session changed (expected {SESSION}, observed ", output)
        self.assertNotIn("PIANO_GUI\tWS\t", output)

    def test_pgrep_exit_one_produces_a_missing_windowserver_sample(self):
        self.install.env["GUI_TEST_WS_ABSENT"] = "1"
        sample = sample_windowserver(self.install, self.log, monotonic() + 5, self.boot)
        self.assertEqual(sample, (None, {}))
        self.assertIn("[probe exit 0]", self.log.read_text())

    def test_report_listing_is_bounded_by_boot_and_deploy_then_gate_uses_boot_2_creation_time(self):
        old = "WindowServer-previous.ips"
        pre = "WindowServer-pre-deploy.ips"
        post = "WindowServer_post-deploy.ips"
        current = "WindowServer-current.ips"
        birth = {old: BOOT - 40, pre: BOOT - 20, post: BOOT - 5, current: BOOT + 1}
        self.install.env["GUI_TEST_REPORT_BIRTH"] = json.dumps(birth)
        reports = self.root / "DiagnosticReports"
        for name in (old, pre, post):
            path = reports / name
            path.touch()
            os.utime(path, (BOOT + 10, BOOT + 10))
        boot1 = BootIdentity(SESSION, BOOT - 30)
        self.assertEqual(pre_deploy_reports(self.install, boot1, BOOT - 10, self.log), [pre])
        ws, _ = sample_windowserver(self.install, self.log, monotonic() + 5, self.boot)
        self.assertEqual(ws, (172, 1796325853))
        (reports / current).touch()
        with self.assertRaisesRegex(GuiDead, f"new WindowServer crash report {current}"):
            sample_windowserver(self.install, self.log, monotonic() + 5, self.boot)


if __name__ == "__main__":
    unittest.main()
