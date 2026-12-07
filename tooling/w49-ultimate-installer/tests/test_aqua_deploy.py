"""Run the deployment archive and the captured tablet installer in a private filesystem."""
import gzip
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from pad_userland import (
    BINDFS_SOURCES, AquaSession, STAGE, check_deployed_agents, checksum_text, deploy, finder_ready, keyboard_login,
    parse_checksums, qualify_jobs, sum_file,
)

HERE = Path(__file__).resolve().parent
AGENT = "com.example.agent"
DAEMON = "com.example.daemon"
BOOT = SimpleNamespace(session="00000000-0000-4000-8000-000000000002")

LAUNCHCTL = r'''#!/bin/sh
set -eu
echo "$*" >> "$TABLET/calls"
domain=$2
gui_up() { [ ! -f "$TABLET/logout" ] && [ "$(cat "$TABLET/time")" -ge "$GUI_AT" ]; }
case "$1" in
print-disabled) exit 0;;
print)
    case "$domain" in
        gui/501)
            [ "$GUI_PROBE_ERROR" = 0 ] || { echo 'Permission denied' >&2; exit 1; }
            if ! gui_up; then
                if [ "$ABSENT_CODE" = 112 ]; then
                    printf 'Bad request.\nCould not find domain for user gui: 501\n' >&2
                else echo 'Could not print domain: 125: Domain does not support specified action' >&2; fi
                exit "$ABSENT_CODE"
            fi;;
        */*)
            if [ -f "$TABLET/exiting/$domain" ]; then
                [ "${PRINT_ERROR:-0}" = 0 ] || { echo 'Permission denied' >&2; exit 1; }
                if [ "$(cat "$TABLET/time")" -ge "$(cat "$TABLET/exiting/$domain")" ]; then
                    rm -f "$TABLET/loaded/$domain"
                fi
            fi
            [ -f "$TABLET/loaded/$domain" ] || {
                printf 'Could not find service "%s"\n' "$domain" >&2
                exit 113
            };;
        *) exit 1;;
    esac;;
bootstrap)
    if [ "$domain" = gui/501 ]; then
        [ "$LOGOUT_AT_BOOTSTRAP" = 0 ] || touch "$TABLET/logout"
        gui_up || exit 5
    fi
    [ "$domain" != "$FAIL_DOMAIN" ] || exit 119
    target=$domain/$(basename "$3" .plist)
    [ ! -f "$TABLET/loaded/$target" ] || { echo 'Bootstrap failed: 5: Input/output error' >&2; exit 5; }
    if [ -f "$TABLET/exiting/$target" ]; then
        failures=$TABLET/exiting/$target.failures
        [ -f "$failures" ] || printf '%s\n' "${BOOTSTRAP_FAILURES:-0}" > "$failures"
        remaining=$(cat "$failures")
        if [ "$remaining" -gt 0 ]; then
            echo "$((remaining - 1))" > "$failures"
            echo "${BOOTSTRAP_ERROR:-Bootstrap failed: 5: Input/output error}" >&2
            exit "${BOOTSTRAP_STATUS:-5}"
        fi
        rm -f "$TABLET/exiting/$target" "$failures"
    fi
    mkdir -p "$TABLET/loaded/$domain"
    touch "$TABLET/loaded/$target";;
bootout)
    mkdir -p "$TABLET/exiting/${domain%/*}"
    echo "$(( $(cat "$TABLET/time") + ${BOOTOUT_DELAY:-0} ))" > "$TABLET/exiting/$domain";;
*) exit 2;;
esac
'''


class AquaDeployTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(dir=HERE)
        self.addCleanup(temporary.cleanup)
        self.tablet = Path(temporary.name).resolve()
        self.run = self.tablet / "run"
        self.run.mkdir()
        self.stage = self.tablet / STAGE[1:]
        self.stage.mkdir(parents=True)
        self.upload = "/private/var/tmp/pad-install.abcde"
        (self.tablet / self.upload[1:]).mkdir(parents=True)
        self.logs = []
        self.args = SimpleNamespace(login_secret=None)
        self.repo = HERE.parents[1]
        self.env = dict(os.environ, PIANO_USERLAND_ROOT=str(self.tablet), PIANO_USERLAND_NOCHOWN="1",
                        TABLET=str(self.tablet), AUTO="leo", OWNER_AT="0", GUI_AT="0", GUI_PROBE_ERROR="0",
                        FAIL_DOMAIN="", LOGOUT_AT_BOOTSTRAP="0", ABSENT_CODE="112")
        self.bin = self.tablet / "bin"
        self.bin.mkdir()
        self.env["PATH"] = f"{self.bin}:/usr/bin:/bin:/usr/sbin:/sbin"
        self.tool("launchctl", LAUNCHCTL)
        self.tool("logger", "#!/bin/sh\nexit 0\n")
        self.tool("defaults", '''#!/bin/sh
[ "$3" = autoLoginUser ] || exit 1
if [ -n "$AUTO" ]; then echo "$AUTO"
else echo "The domain/default pair of ($2, autoLoginUser) does not exist" >&2; exit 1; fi
''')
        self.tool("sysctl", f'''#!/bin/sh
case "$2" in
kern.boottime) echo "{{ sec = $(( $(/bin/date +%s) - ${{START_UPTIME:-60}} - $(cat "$TABLET/time") )), usec = 0 }}";;
kern.bootsessionuuid) echo "${{FIXTURE_BOOT_SESSION:-{BOOT.session}}}";;
machdep.piano_dpu_idle_state) echo "content_frames=${{STATIC_FRAMES:-$(cat "$TABLET/time")}} frames=${{STATIC_FRAMES:-$(cat "$TABLET/time")}}";;
*) exit 1;;
esac
''')
        self.tool("pgrep", '''#!/bin/sh
if [ "$*" = '-x -u 0 loginwindow' ]; then echo "${LOGIN_PID:-166}"; exit 0; fi
[ "$1" = -x ] && [ "$2" != "${MISSING_PROCESS:-}" ] || exit 1
case "$2" in WindowServer) echo "${WINDOWSERVER_PID:-166}";; loginwindow|SecurityAgent) echo 166;; *) exit 1;; esac
''')
        self.tool("ps", '#!/bin/sh\n[ "$*" = "-p 166 -o state=" ] && echo "${PROCESS_STATE:-S}"\n')
        self.tool("sleep", '#!/bin/sh\necho "$(( $(cat "$TABLET/time") + $1 ))" > "$TABLET/time"\n')
        self.tool("stat", '''#!/bin/sh
case "$3" in
*/dev/console)
    if [ "${AT_WINDOW:-}" = 1 ] && [ ! -f "$TABLET/login" ]; then user=root; uid=0
    elif [ "$(cat "$TABLET/time")" -ge "$OWNER_AT" ]; then user=leo; uid=501
    else user=other; uid=502; fi
    case "$2" in %Su:%u) echo "$user:$uid";; %Su) echo "$user";; %u) echo "$uid";; *) exit 1;; esac;;
*) exec /usr/bin/stat "$@";;
esac
''')
        (self.tablet / "time").write_text("0\n")
        fixture = HERE / "fixtures/pad2-userland"
        original = self.stage / "install.sh"
        original.write_bytes(gzip.decompress((fixture / "before-install.sh.gz").read_bytes()))
        self.assertIn(sum_file(original) + "  install.sh", (fixture / "before-SHA256SUMS").read_text())
        sums = {"install.sh": sum_file(original)}
        rows = []
        self.dest = {}
        for kind, directory, label in (("agent", "LaunchAgents", AGENT), ("daemon", "LaunchDaemons", DAEMON)):
            rel = f"files/fixture-{kind}/{label}.plist"
            src = self.stage / rel
            src.parent.mkdir(parents=True)
            src.write_text("<plist><dict/></plist>")
            dest = f"/Library/{directory}/{label}.plist"
            self.dest[kind] = self.tablet / dest[1:]
            sums[rel] = sum_file(src)
            rows.append(f"fixture-{kind}\t{kind}\t1\t0644\troot\twheel\t{sums[rel]}\t{rel}\t{dest}\t{label}")
        manifest = self.stage / "manifest.tsv"
        manifest.write_text("\n".join(rows) + "\n")
        sums["manifest.tsv"] = sum_file(manifest)
        (self.stage / "SHA256SUMS").write_text(checksum_text(sums))

    def tool(self, name, body):
        path = self.bin / name
        path.write_text(body)
        path.chmod(0o700)

    def log(self, message):
        self.logs.append(message)

    def remote(self, command, log, timeout=10, source=None, **options):
        if command.startswith("umask 077; /usr/bin/mktemp "):
            (self.tablet / self.upload[1:]).mkdir(exist_ok=True)
            return subprocess.CompletedProcess([], 0, self.upload + "\n")
        # Run the production shell, with tablet paths rooted in the fixture. No transport is opened.
        for path in (STAGE, "/private/var/db/piano-userland", self.upload, "/dev/console"):
            command = command.replace(path, f"{self.tablet}{path}")
        command = command.replace('        safe_parents "$path"',
                                  '        path="$TABLET$path"\n        safe_parents "$path"')
        for path in ("/usr/bin/stat", "/usr/bin/defaults", "/bin/launchctl", "/bin/sleep", "/usr/sbin/sysctl",
                     "/usr/bin/pgrep", "/bin/ps", "/usr/local/libexec/piano-login-readiness"):
            command = command.replace(path, str(self.bin / Path(path).name))
        command = command.replace("-o root -g wheel", "")
        result = subprocess.run(["/bin/sh", "-c", command], env=self.env, stdin=source or subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=15)
        with log.open("a") as handle:
            handle.write(result.stdout)
        return result

    def install(self, *, root=None):
        clock = self.tablet / "time"
        def advance(seconds):
            clock.write_text(f"{int(clock.read_text()) + int(seconds)}\n")
        with patch("pad_userland.time", monotonic=lambda: int(clock.read_text()), sleep=advance):
            return deploy(self, {}, root=root, preserve_on_error=True)

    def stage_bindfs_files(self):
        manifest = self.stage / "manifest.tsv"
        checksums = self.stage / "SHA256SUMS"
        sums, _, _ = parse_checksums(checksums.read_text())
        live_files = []
        with manifest.open("a") as rows:
            for index, root in enumerate(BINDFS_SOURCES):
                dest = root + "fixture-file"
                live = self.tablet / dest[1:]
                live.parent.mkdir(parents=True)
                live.write_bytes(b"old view payload")
                live.chmod(0o644)
                rel = f"files/bindfs/{index}"
                staged = self.stage / rel
                staged.parent.mkdir(parents=True, exist_ok=True)
                staged.write_bytes(b"new view payload")
                sums[rel] = sum_file(staged)
                print("bindfs", "file", 1, "0644", "root", "wheel", sums[rel], rel, dest, "-", sep="\t", file=rows)
                live_files.append(live)
        sums["manifest.tsv"] = sum_file(manifest)
        checksums.write_text(checksum_text(sums))
        return live_files

    def test_bindfs_snapshot_detects_atomic_replacement_on_each_source_tree(self):
        live_files = self.stage_bindfs_files()
        for live in live_files:
            live.write_bytes(b"new view payload")
        for boot, live in enumerate(live_files, 2):
            with self.subTest(source=live.parent):
                self.env["FIXTURE_BOOT_SESSION"] = f"00000000-0000-4000-8000-{boot:012d}"
                live.write_bytes(b"old view payload")
                old_inode = live.stat().st_ino
                with live.open("rb") as old_file:
                    _, refresh = self.install(root=self.run / f"boot-{boot}")
                    self.assertEqual(old_file.read(), b"old view payload")
                self.assertTrue(refresh)
                self.assertEqual(live.read_bytes(), b"new view payload")
                self.assertNotEqual(live.stat().st_ino, old_inode)
        self.env["FIXTURE_BOOT_SESSION"] = "00000000-0000-4000-8000-000000000005"
        _, refresh = self.install(root=self.run / "next-boot")
        self.assertFalse(refresh)

    def test_bindfs_refresh_survives_failed_apply_and_retry_in_same_boot(self):
        live_files = self.stage_bindfs_files()
        self.env["FAIL_DOMAIN"] = "system"
        with self.assertRaisesRegex(ValueError, "Userland deploy failed"):
            self.install()
        self.assertTrue(all(live.read_bytes() == b"new view payload" for live in live_files))
        self.env["FAIL_DOMAIN"] = ""
        _, refresh = self.install(root=self.run / "retry")
        self.assertTrue(refresh)

    def running_job(self, domain, label):
        loaded = self.tablet / "loaded" / domain / label
        loaded.parent.mkdir(parents=True)
        loaded.touch()

    def reload_calls(self, domain, label):
        calls = (self.tablet / "calls").read_text().splitlines()
        return [call for call in calls[calls.index(f"bootout {domain}/{label}") + 1:]
                if call == f"print {domain}/{label}" or
                (call.startswith(f"bootstrap {domain} ") and call.endswith(f"/{label}.plist"))]

    def check_boot2(self):
        return check_deployed_agents(self, self.run / "userland", BOOT, self.run / "agents.log")

    def test_manual_window_qualifies_system_and_lists_only_enabled_agents(self):
        self.env.update(AUTO="", AT_WINDOW="1")
        self.install()
        self.assertEqual(self.check_boot2(), ["gui/UID/" + AGENT])
        self.assertIn(DAEMON + ": loaded in system", (self.run / "agents.log").read_text())
        (self.tablet / "loaded/system" / DAEMON).unlink()
        with self.assertRaisesRegex(ValueError, "Aqua verification failed"):
            self.check_boot2()
        self.assertIn(DAEMON + ": on in the manifest but not loaded in system", (self.run / "agents.log").read_text())

    def test_manual_window_never_defers_a_plist_hash_mismatch(self):
        self.env.update(AUTO="", AT_WINDOW="1")
        self.install()
        self.dest["agent"].write_text("different bytes")
        with self.assertRaisesRegex(ValueError, "Aqua verification failed"):
            self.check_boot2()

    def test_human_login_during_check_requalifies_in_new_session(self):
        self.env.update(AUTO="", AT_WINDOW="1")
        self.install()
        self.tool("sleep", f'''#!/bin/sh
echo "$(( $(cat "$TABLET/time") + $1 ))" > "$TABLET/time"
touch "$TABLET/login"
mkdir -p "$TABLET/loaded/gui/501"; touch "$TABLET/loaded/gui/501/{AGENT}"
''')
        self.assertIsNone(self.check_boot2())
        self.assertTrue(any("Console session changed" in line for line in self.logs))
        self.assertIn(AGENT + ": loaded in gui/501", (self.run / "agents.log").read_text())

    def test_unreadable_login_preferences_do_not_count_as_manual_login(self):
        self.env.update(AUTO="", AT_WINDOW="1")
        self.install()
        self.tool("defaults", '#!/bin/sh\necho "Permission denied" >&2; exit 1\n')
        with self.assertRaisesRegex(ValueError, "Cannot verify the console Aqua session"):
            self.check_boot2()

    def test_first_login_stage_keeps_gui_zero_jobs_in_the_verified_set(self):
        first = "com.unixnu.piano-first-login"
        osk = "com.unixnu.piano-osk-watch-loginwindow"
        bundle = "/Applications/PianoMonitor.app/Contents/Library/LaunchAgents"
        rows = (("agent", osk, f"/Library/LaunchAgents/{osk}.plist"),
                ("daemon", first, f"/Library/LaunchDaemons/{first}.plist"),
                ("file", "-", f"{bundle}/{AGENT}.plist"))
        manifest = "".join(f"unit\t{kind}\t1\t0644\troot\twheel\t{'a' * 64}\tfiles/unit/{i}\t{dest}\t{label}\n"
                           for i, (kind, label, dest) in enumerate(rows))
        output = f"piano-userland: {osk}: loaded in gui/0\npiano-userland: {first}: loaded in system\n"
        self.assertEqual(qualify_jobs(manifest, AquaSession("", None, output)), ["gui/UID/" + AGENT])
        self.assertIsNone(qualify_jobs(manifest, AquaSession("", "gui/501", output)))
        missing = output.replace("loaded in gui/0", "PENDING no console user session; plist loads at next login")
        with self.assertRaisesRegex(ValueError, "Unverified gui/0 job"):
            qualify_jobs(manifest, AquaSession("", None, missing))

    def test_shared_label_still_needs_evidence_for_its_system_job(self):
        manifest = (self.stage / "manifest.tsv").read_text().replace(DAEMON, AGENT)
        agent = f"piano-userland: {AGENT}: PENDING no console user session; plist loads at next login\n"
        system = f"piano-userland: {AGENT}: loaded in system\n"
        self.assertEqual(qualify_jobs(manifest, AquaSession("", None, agent + system)), ["gui/UID/" + AGENT])
        with self.assertRaisesRegex(ValueError, "Missing job evidence"):
            qualify_jobs(manifest, AquaSession("", None, agent))

    def test_keyboard_withholds_secret_if_login_window_changes(self):
        self.env["AT_WINDOW"] = "1"
        self.args.input_device = "/fixture/input"
        self.args.login_secret = self.tablet / "password"
        self.args.login_secret.write_bytes(b"fixture-password\n")
        self.tool("piano-login-readiness", '''#!/bin/sh
[ "$*" = 'prepare 501 166' ] || exit 1
printf 'selected_login_account=yes\nfocused_password_field=yes\n'
''')
        send = Mock()

        def sleep_at_window(seconds):
            if seconds == 1:
                self.env["LOGIN_PID"] = "167"

        with patch("pad_userland.time.sleep", side_effect=sleep_at_window) as sleep, \
                patch("pad_userland.subprocess", SimpleNamespace(run=send, DEVNULL=subprocess.DEVNULL)):
            self.assertFalse(keyboard_login(self, BOOT.session, self.run / "agents.log"))
        self.assertEqual([call.args[0] for call in sleep.call_args_list], [6, 1])
        self.assertEqual([call.args[0][-2:] for call in send.call_args_list],
                         [["key", "shift"], ["key", "cmd+a"], ["key", "delete"]])
        self.assertTrue(all(call.kwargs["input"] is None for call in send.call_args_list))
        self.assertIn("focus_probe=loginwindow-process-changed", (self.run / "agents.log").read_text())

    def test_keyboard_withholds_secret_and_field_clear_when_focus_is_unconfirmed(self):
        self.env["AT_WINDOW"] = "1"
        self.args.input_device = "/fixture/input"
        self.args.login_secret = self.tablet / "password"
        self.args.login_secret.write_bytes(b"fixture-password\n")
        self.tool("piano-login-readiness", '''#!/bin/sh
printf 'focus_probe=focus-text\nfocus_probe=account-or-field-unconfirmed\n'
exit 1
''')
        send = Mock()
        with patch("pad_userland.time.sleep"), \
                patch("pad_userland.subprocess", SimpleNamespace(run=send, DEVNULL=subprocess.DEVNULL)):
            self.assertFalse(keyboard_login(self, BOOT.session, self.run / "agents.log"))
        self.assertEqual([call.args[0][-2:] for call in send.call_args_list], [["key", "shift"]])
        self.assertTrue(all(call.kwargs["input"] is None for call in send.call_args_list))
        self.assertIn("focus_probe=focus-text", (self.run / "agents.log").read_text())

    def test_keyboard_ax_denial_uses_real_login_window_frame_progress(self):
        self.env["AT_WINDOW"] = "1"
        self.args.input_device = "/fixture/input"
        self.args.login_secret = self.tablet / "password"
        self.args.login_secret.write_bytes(b"fixture-password\n")
        self.tool("piano-login-readiness", '''#!/bin/sh
printf 'ax_trusted=no\nfocus_probe=ax-not-trusted\n'
exit 3
''')
        send = Mock()

        def advance(seconds):
            (self.tablet / "time").write_text(f"{int((self.tablet / 'time').read_text()) + seconds}\n")

        with patch("pad_userland.time.sleep", side_effect=advance), \
                patch("pad_userland.subprocess", SimpleNamespace(run=send, DEVNULL=subprocess.DEVNULL)):
            self.assertTrue(keyboard_login(self, BOOT.session, self.run / "agents.log"))
        self.assertEqual([call.args[0][-2:] for call in send.call_args_list],
                         [["key", "shift"], ["key", "cmd+a"], ["key", "delete"],
                          ["--stdin", "--enter"]])
        self.assertTrue(all(call.kwargs["input"] is None for call in send.call_args_list[:3]))
        self.assertEqual(send.call_args_list[-1].kwargs["input"], b"fixture-password\n")
        proof_log = (self.run / "agents.log").read_text()
        self.assertIn("ax_trusted=no", proof_log)
        self.assertIn("PIANO_LOGIN_SNAPSHOT\t166\t166\t6\t6", proof_log)
        self.assertNotIn("fixture-password", proof_log)

    def test_keyboard_ax_denial_withholds_secret_when_frames_do_not_advance(self):
        self.env.update(AT_WINDOW="1", STATIC_FRAMES="9")
        self.args.input_device = "/fixture/input"
        self.args.login_secret = self.tablet / "password"
        self.args.login_secret.write_bytes(b"fixture-password\n")
        self.tool("piano-login-readiness", '''#!/bin/sh
printf 'ax_trusted=no\nfocus_probe=ax-not-trusted\n'
exit 3
''')
        send = Mock()
        with patch("pad_userland.time.sleep"), \
                patch("pad_userland.subprocess", SimpleNamespace(run=send, DEVNULL=subprocess.DEVNULL)):
            self.assertFalse(keyboard_login(self, BOOT.session, self.run / "agents.log"))
        self.assertEqual([call.args[0][-2:] for call in send.call_args_list], [["key", "shift"]])
        self.assertTrue(all(call.kwargs["input"] is None for call in send.call_args_list))

    def test_keyboard_ax_denial_withholds_secret_when_windowserver_changes(self):
        self.env["AT_WINDOW"] = "1"
        self.args.input_device = "/fixture/input"
        self.args.login_secret = self.tablet / "password"
        self.args.login_secret.write_bytes(b"fixture-password\n")
        self.tool("piano-login-readiness", '''#!/bin/sh
printf 'ax_trusted=no\nfocus_probe=ax-not-trusted\n'
exit 3
''')
        send = Mock()

        def restart_windowserver(seconds):
            self.env["WINDOWSERVER_PID"] = "167"
            (self.tablet / "time").write_text(f"{int((self.tablet / 'time').read_text()) + seconds}\n")

        with patch("pad_userland.time.sleep", side_effect=restart_windowserver), \
                patch("pad_userland.subprocess", SimpleNamespace(run=send, DEVNULL=subprocess.DEVNULL)):
            self.assertFalse(keyboard_login(self, BOOT.session, self.run / "agents.log"))
        self.assertEqual([call.args[0][-2:] for call in send.call_args_list], [["key", "shift"]])
        self.assertTrue(all(call.kwargs["input"] is None for call in send.call_args_list))

    def test_login_ready_requires_same_boot_uid_501_and_its_finder(self):
        self.tool("pgrep", '#!/bin/sh\n[ "$*" = "-x -u 501 Finder" ] && [ "$FINDER" = 1 ]\n')
        self.env["FINDER"] = "1"
        log = self.run / "login.log"
        self.assertTrue(finder_ready(self, BOOT.session, log, 5))
        self.assertFalse(finder_ready(self, "another-boot", log, 5))
        self.env["OWNER_AT"] = "999"
        self.assertFalse(finder_ready(self, BOOT.session, log, 5))
        self.env.update(OWNER_AT="0", FINDER="0")
        self.assertFalse(finder_ready(self, BOOT.session, log, 5))

    def test_manual_window_requires_live_processes_advancing_frames_and_root_console(self):
        self.env.update(AUTO="", AT_WINDOW="1", GUI_AT="9999")
        self.install()
        for field, value in (("MISSING_PROCESS", "WindowServer"), ("MISSING_PROCESS", "loginwindow"),
                             ("MISSING_PROCESS", "SecurityAgent"), ("PROCESS_STATE", "Z"),
                             ("STATIC_FRAMES", "790"), ("AT_WINDOW", "0"), ("AUTO", "leo")):
            with self.subTest(field=field, value=value):
                before = self.env.copy()
                self.env[field] = value
                with self.assertRaisesRegex(ValueError, "Aqua verification failed"):
                    self.check_boot2()
                self.env = before

    def test_console_owned_before_aqua_waits_for_domain(self):
        self.env["GUI_AT"] = "15"
        self.install()
        self.assertIn("Aqua READY for console user leo in gui/501 after 15 s.", self.logs)
        self.assertTrue((self.tablet / "loaded/gui/501" / AGENT).is_file())

    def test_late_aqua_waits_for_both_domain_and_correct_owner(self):
        self.env.update(GUI_AT="10", OWNER_AT="15")
        self.install()
        self.assertIn("Aqua READY for console user leo in gui/501 after 15 s.", self.logs)
        self.assertTrue((self.tablet / "loaded/gui/501" / AGENT).is_file())
        self.assertTrue((self.tablet / "loaded/system" / DAEMON).is_file())
        self.check_boot2()

    def test_timeout_deploys_plists_and_system_then_requires_agents_at_next_login(self):
        self.env["GUI_AT"] = "9999"
        sums = (self.stage / "SHA256SUMS").read_bytes()
        original = (self.stage / "install.sh").read_bytes()
        self.install()
        self.assertIn("180", (self.tablet / "time").read_text())
        self.assertTrue(any("Aqua PENDING after 180 s" in row for row in self.logs))
        self.assertTrue(any(AGENT + ": PENDING gui/501 absent" in row for row in self.logs))
        self.assertTrue(all(p.is_file() for p in self.dest.values()))
        self.assertTrue((self.tablet / "loaded/system" / DAEMON).is_file())
        self.assertNotIn("bootstrap gui/", (self.tablet / "calls").read_text())
        self.assertEqual((self.stage / "SHA256SUMS").read_bytes(), sums)
        self.assertEqual((self.stage / "install.sh").read_bytes(), original)
        with self.assertRaisesRegex(ValueError, "Aqua verification failed"):
            self.check_boot2()
        self.env["GUI_AT"] = "0"
        with self.assertRaisesRegex(ValueError, "Aqua verification failed"):
            self.check_boot2()
        self.assertIn(f"{AGENT}: on in the manifest but not loaded in gui/501", (self.run / "agents.log").read_text())
        loaded = self.tablet / "loaded/gui/501" / AGENT
        loaded.parent.mkdir(parents=True)
        loaded.touch()
        self.check_boot2()

    def test_other_console_user_never_receives_auto_login_users_jobs(self):
        self.env["OWNER_AT"] = "9999"
        self.install()
        self.assertFalse((self.tablet / "loaded/gui/502" / AGENT).exists())
        self.assertTrue(any(AGENT + ": PENDING no console user session" in row for row in self.logs))

    def test_manual_login_skips_wait_and_deploys_system_jobs(self):
        self.env.update(AUTO="", GUI_AT="9999", AT_WINDOW="1")
        self.install()
        self.assertEqual((self.tablet / "time").read_text(), "0\n")
        self.assertTrue((self.tablet / "loaded/system" / DAEMON).is_file())

    def test_early_boot_blank_failure_then_manual_window_after_thirty_seconds(self):
        self.env.update(AUTO="", AT_WINDOW="1", START_UPTIME="15")
        self.tool("defaults", """#!/bin/sh
[ "$(cat "$TABLET/time")" -ge 30 ] || exit 1
echo "The domain/default pair of ($2, autoLoginUser) does not exist" >&2; exit 1
""")
        self.install()
        self.assertEqual((self.tablet / "time").read_text(), "30\n")
        self.assertTrue(any("Aqua PENDING after 30 s" in line for line in self.logs))
        self.assertTrue((self.tablet / "loaded/system" / DAEMON).is_file())
        self.assertFalse((self.tablet / "loaded/gui/501" / AGENT).exists())

    def test_uptime_gates_even_ready_console(self):
        self.env["START_UPTIME"] = "10"
        self.install()
        self.assertIn("Aqua READY for console user leo in gui/501 after 35 s.", self.logs)

    def test_deploy_waits_for_both_desktop_processes(self):
        for process in ("loginwindow", "WindowServer"):
            self.env.update(AUTO="", AT_WINDOW="1", MISSING_PROCESS=process)
            with self.subTest(process=process), self.assertRaisesRegex(ValueError, "Cannot verify"):
                self.install()
            self.assertEqual((self.tablet / "time").read_text(), "180\n")
            self.assertFalse(any(dest.exists() for dest in self.dest.values()))
            shutil.rmtree(self.run / "userland")
            (self.tablet / "time").write_text("0\n")

    def test_transient_blank_transport_failure_does_not_stop_deployment(self):
        self.env.update(AUTO="", AT_WINDOW="1")
        remote = self.remote
        def first_failure(command, *args, **kwargs):
            if "pad-aqua" in command and int((self.tablet / "time").read_text()) < 30:
                return subprocess.CompletedProcess([], 1, "", "")
            return remote(command, *args, **kwargs)
        with patch.object(self, "remote", first_failure):
            self.install()
        self.assertTrue(any("Aqua PENDING after 30 s" in line for line in self.logs))
        self.assertTrue((self.tablet / "loaded/system" / DAEMON).is_file())

    def test_settled_login_window_can_deploy_with_unavailable_preferences(self):
        self.env.update(AUTO="", AT_WINDOW="1")
        self.tool("defaults", "#!/bin/sh\nexit 1\n")
        self.install()
        self.assertIn("PIANO_AQUA\tPENDING\t?\t-\t0\n", (self.run / "userland/aqua.log").read_text())
        self.assertTrue(any("PENDING after 180 s (login window, auto-login preference unavailable)" in line
                            for line in self.logs))
        self.assertTrue((self.tablet / "loaded/system" / DAEMON).is_file())
        self.assertFalse((self.tablet / "loaded/gui/501" / AGENT).exists())

    def test_live_console_is_ready_with_unavailable_preferences(self):
        self.tool("defaults", '#!/bin/sh\necho "Permission denied" >&2; exit 1\n')
        self.install()
        self.assertIn("PIANO_AQUA\tREADY\t?\tleo:501\t0\n", (self.run / "userland/aqua.log").read_text())
        self.assertIn("Aqua READY for console user leo in gui/501 after 0 s.", self.logs)
        self.assertTrue((self.tablet / "loaded/gui/501" / AGENT).is_file())

    def test_live_console_is_ready_with_a_different_auto_login_user(self):
        self.env["AUTO"] = "other"
        self.install()
        self.assertIn("PIANO_AQUA\tREADY\tother\tleo:501\t0\n", (self.run / "userland/aqua.log").read_text())
        self.assertIn("Aqua READY for console user leo in gui/501 after 0 s.", self.logs)
        self.assertTrue((self.tablet / "loaded/gui/501" / AGENT).is_file())

    def test_unrecognized_stage_keeps_its_installer_and_defers_absent_domain(self):
        original = self.stage / "install.sh"
        previous = sum_file(original)
        with original.open("a") as handle:
            handle.write("# locally maintained stage version\n")
        sums = self.stage / "SHA256SUMS"
        sums.write_text(sums.read_text().replace(previous, sum_file(original)))
        self.env["GUI_AT"] = "9999"
        self.install()
        self.assertTrue(any(AGENT + ": PENDING" in row for row in self.logs))
        self.assertTrue((self.tablet / "loaded/system" / DAEMON).is_file())
        self.assertTrue(original.read_text().endswith("# locally maintained stage version\n"))

    def test_system_bootstrap_failure_with_absent_aqua_fails_deploy(self):
        self.env.update(FAIL_DOMAIN="system", GUI_AT="9999")
        with self.assertRaisesRegex(ValueError, "Userland deploy failed"):
            self.install()
        log = (self.run / "userland/ssh.log").read_text()
        self.assertIn(AGENT + ": PENDING", log)
        self.assertIn(DAEMON + ": launchctl bootstrap system failed", log)
        self.assertIn("--live done: failed", log)

    def test_bootstrap_failure_in_present_gui_remains_fatal(self):
        self.env["FAIL_DOMAIN"] = "gui/501"
        with self.assertRaisesRegex(ValueError, "Userland deploy failed"):
            self.install()

    def test_boot2_refuses_a_replaced_stage_script(self):
        self.install()
        (self.stage / "install.sh").write_text("echo 'piano-userland: --check done: ok (changed:)'\n")
        with self.assertRaisesRegex(ValueError, "Aqua verification failed"):
            self.check_boot2()

    def test_rebootstrap_failure_in_present_gui_remains_fatal(self):
        self.env["FAIL_DOMAIN"] = "gui/501"
        self.running_job("gui/501", AGENT)
        with self.assertRaisesRegex(ValueError, "Userland deploy failed"):
            self.install()
        log = (self.run / "userland/ssh.log").read_text()
        self.assertIn("bootstrap in gui/501 failed after the bootout: launchctl bootstrap exit 119 after 0 retries", log)
        self.assertEqual(sum(call.startswith("bootstrap ") for call in self.reload_calls("gui/501", AGENT)), 1)

    def test_live_installer_waits_for_the_old_system_job(self):
        self.env["BOOTOUT_DELAY"] = "3"
        self.running_job("system", DAEMON)
        self.install()
        calls = self.reload_calls("system", DAEMON)
        self.assertEqual(calls[:-1], [f"print system/{DAEMON}"] * 4)
        self.assertTrue(calls[-1].startswith("bootstrap system "))
        self.assertIn(f"{DAEMON}: reloaded in system", (self.run / "userland/ssh.log").read_text())

    def test_pinned_round4_stage_runs_the_fixed_release_script(self):
        script = self.stage / "install.sh"
        old = sum_file(script)
        stale = b"exit 77\n"
        script.write_bytes(stale)
        base = sum_file(script)
        sums = self.stage / "SHA256SUMS"
        sums.write_text(sums.read_text().replace(old, base))
        self.env.update(BOOTOUT_DELAY="3", AT_WINDOW="1")
        self.running_job("system", DAEMON)
        with patch("pad_userland.RELEASE_SCRIPT_BASE", base, create=True):
            self.install()
        sha = sum_file(Path(__file__).resolve().parents[1] / "tablet/install-release.sh")
        log = (self.run / "userland/ssh.log").read_text()
        self.assertIn(f"PIANO_DEPLOY_INSTALLER_SHA256\t{sha}", log)
        self.assertIn(f"{DAEMON}: reloaded in system", log)
        self.assertEqual(script.read_bytes(), stale)
        self.assertIn(f"{base}  install.sh", sums.read_text())

    def test_live_installer_retries_gui_bootstrap_in_progress(self):
        self.env.update(BOOTOUT_DELAY="2", BOOTSTRAP_FAILURES="3", BOOTSTRAP_STATUS="1",
                        BOOTSTRAP_ERROR="Bootstrap failed: operation in progress")
        self.running_job("gui/501", AGENT)
        self.install()
        calls = self.reload_calls("gui/501", AGENT)
        self.assertEqual(calls[:3], [f"print gui/501/{AGENT}"] * 3)
        self.assertEqual(calls[3:], [calls[-1]] * 4)
        self.assertTrue(calls[-1].startswith("bootstrap gui/501 "))
        self.assertEqual((self.tablet / "time").read_text().strip(), "5")

    def test_live_installer_times_out_without_bootstrapping_a_still_loaded_job(self):
        self.env["BOOTOUT_DELAY"] = "9999"
        self.running_job("system", DAEMON)
        with self.assertRaisesRegex(ValueError, "Userland deploy failed"):
            self.install()
        self.assertEqual(self.reload_calls("system", DAEMON), [f"print system/{DAEMON}"] * 11)
        self.assertEqual((self.tablet / "time").read_text().strip(), "10")
        self.assertIn(f"{DAEMON}: bootout in system incomplete: previous instance still present after waiting 10 s",
                      (self.run / "userland/ssh.log").read_text())

    def test_live_installer_limits_transient_bootstrap_retries(self):
        self.env["BOOTSTRAP_FAILURES"] = "4"
        self.running_job("system", DAEMON)
        with self.assertRaisesRegex(ValueError, "Userland deploy failed"):
            self.install()
        calls = self.reload_calls("system", DAEMON)
        self.assertEqual(sum(call.startswith("bootstrap ") for call in calls), 4)
        self.assertEqual((self.tablet / "time").read_text().strip(), "3")
        self.assertIn("launchctl bootstrap exit 5 after 3 retries", (self.run / "userland/ssh.log").read_text())

    def test_live_installer_refuses_to_bootstrap_after_a_print_error(self):
        self.env["PRINT_ERROR"] = "1"
        self.running_job("system", DAEMON)
        with self.assertRaisesRegex(ValueError, "Userland deploy failed"):
            self.install()
        self.assertEqual(self.reload_calls("system", DAEMON), [f"print system/{DAEMON}"])
        self.assertIn("could not confirm the previous instance exited (launchctl print exit 1: Permission denied)",
                      (self.run / "userland/ssh.log").read_text())

    def test_unknown_domain_error_cannot_hide_a_bootstrap_failure(self):
        self.env.update(FAIL_DOMAIN="gui/501", GUI_PROBE_ERROR="1")
        with self.assertRaisesRegex(ValueError, "Userland deploy failed"):
            self.install()

    def test_logout_during_initial_bootstrap_is_pending(self):
        self.env["LOGOUT_AT_BOOTSTRAP"] = "1"
        self.env["ABSENT_CODE"] = "125"
        self.install()
        self.assertTrue(any(AGENT + ": PENDING gui/501 absent" in row for row in self.logs))

    def test_logout_between_bootout_and_rebootstrap_is_pending(self):
        self.env["LOGOUT_AT_BOOTSTRAP"] = "1"
        loaded = self.tablet / "loaded/gui/501" / AGENT
        loaded.parent.mkdir(parents=True)
        loaded.touch()
        self.install()
        self.assertIn("bootout gui/501/" + AGENT, (self.tablet / "calls").read_text())
        self.assertTrue(any(AGENT + ": PENDING gui/501 absent" in row for row in self.logs))


if __name__ == "__main__":
    unittest.main()
