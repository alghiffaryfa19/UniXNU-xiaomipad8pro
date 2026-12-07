"""Exercise the deployed shell with a real BSD lock and a local userland stage."""

from contextlib import contextmanager
import grp
import hashlib
import io
import os
from pathlib import Path
import pwd
import shlex
import subprocess
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from pad_userland import APPLY, checksum_text


def digest(data):
    return hashlib.sha256(data).hexdigest()


class DeployLockTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent)
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.stage = self.root / 'userland'
        self.stage.mkdir()
        self.state = self.root / 'state'
        self.state.mkdir()
        self.lock = self.state / 'install.lock'
        self.live = self.root / 'piano-test'
        self.live.write_bytes(b'previous bytes')
        self.rel = 'files/unit/piano-test'
        owner = pwd.getpwuid(os.getuid()).pw_name
        group = grp.getgrgid(os.getgid()).gr_name
        old_manifest = b'# boot-time manifest\n'
        new_manifest = b'# merged manifest\n'
        staged_install = '\n'.join((
            'set -eu',
            'test "$1" = --live',
            'test "$PIANO_USERLAND_LOCK_HELD" = ' + shlex.quote(str(self.lock)),
            '/usr/bin/lockf -s -t 0 9',
            'here=$(dirname "$0")',
            f'cp "$here/{self.rel}" {shlex.quote(str(self.live))}',
            f'chmod 0755 {shlex.quote(str(self.live))}',
            '''
if [ -n "${TEST_CONSOLE_USER:-}" ]; then
    domain=system
    if [ "${TEST_JOB_KIND:-agent}" = agent ]; then
        uid=$(stat -f %u /dev/console)
        if [ "$uid" = 0 ]; then
            echo 'Agent deferred until login'
            exit 0
        fi
        domain=gui/$uid
    fi
    launchctl bootstrap "$domain" /Library/LaunchAgents/fixture.plist
fi
''',
        )).encode()
        (self.stage / 'install.sh').write_bytes(staged_install)
        self.manifest = self.stage / 'manifest.tsv'
        self.manifest.write_bytes(old_manifest)
        self.new_manifest = new_manifest
        original = {'manifest.tsv': digest(old_manifest), 'install.sh': digest(staged_install)}
        old_sums = checksum_text(original).encode()
        (self.stage / 'SHA256SUMS').write_bytes(old_sums)
        self.payload = b'the release payload'
        updated = {**original, 'manifest.tsv': digest(new_manifest), self.rel: digest(self.payload)}
        updates = f'{self.rel}\t0755\t{owner}:{group}\t{self.live}\t{digest(self.payload)}\n'
        archive = self.root / 'deployment.tar'
        with tarfile.open(archive, 'w') as tar:
            for name, data in ((self.rel, self.payload), ('manifest.tsv', new_manifest),
                               ('SHA256SUMS', checksum_text(updated).encode()),
                               ('updates.tsv', updates.encode()), ('destinations', f'{self.live}\n'.encode())):
                entry = tarfile.TarInfo(name)
                entry.size = len(data)
                tar.addfile(entry, io.BytesIO(data))
        self.script = (APPLY.replace('/private/var/piano/userland', str(self.stage))
                       .replace('/private/var/db/piano-userland', str(self.state))
                       .replace('-o root -g wheel', f'-o {owner} -g {group}'))
        self.apply_args = ['pad-install', str(archive), digest(archive.read_bytes()),
                           digest(old_manifest), digest(old_sums), 'deploy']

    def launch_environment(self, user, kind='agent'):
        bin_dir = self.root / 'bin'
        bin_dir.mkdir()
        stat = bin_dir / 'stat'
        stat.write_text('''#!/bin/sh
if [ "$#" = 3 ] && [ "$1" = -f ] && [ "$3" = /dev/console ]; then
    case "$2" in
        %Su) echo "$TEST_CONSOLE_USER"; exit 0 ;;
        %Su:%u) if [ "$TEST_CONSOLE_USER" = _windowserver ]; then echo _windowserver:88; else echo "$TEST_CONSOLE_USER:501"; fi; exit 0 ;;
        %u) if [ "$TEST_CONSOLE_USER" = _windowserver ]; then echo 88; else echo 501; fi; exit 0 ;;
    esac
fi
exec /usr/bin/stat "$@"
''')
        launchctl = bin_dir / 'launchctl'
        launchctl.write_text('''#!/bin/sh
echo "launchctl bootstrap $2 failed"
exit 1
''')
        stat.chmod(0o700)
        launchctl.chmod(0o700)
        self.script = self.script.replace('/usr/bin/stat', shlex.quote(str(stat)))
        return dict(os.environ, PATH=f'{bin_dir}:{os.environ["PATH"]}', TEST_CONSOLE_USER=user, TEST_JOB_KIND=kind)

    def test_loginwindow_gui_bootstrap_failure_defers_and_keeps_deployment(self):
        env = self.launch_environment('_windowserver')
        old = self.script.replace('PATH="$work/bin:$PATH" ', '')
        original = subprocess.run(['/bin/sh', '-c', old, *self.apply_args], capture_output=True, text=True, env=env)
        self.assertEqual(original.returncode, 1, original.stdout)
        self.assertIn('launchctl bootstrap gui/88 failed', original.stdout)
        self.assertEqual(self.live.read_bytes(), b'previous bytes')

        result = subprocess.run(['/bin/sh', '-c', self.script, *self.apply_args, '1'],
                                capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn('Agent deferred until login', result.stdout)
        self.assertNotIn('launchctl bootstrap', result.stdout)
        self.assertRegex(result.stdout, r'PIANO_DEPLOY_VERIFIED_AT\t[0-9]+')
        self.assertEqual(self.live.read_bytes(), self.payload)
        self.assertEqual(self.manifest.read_bytes(), self.new_manifest)

    def test_system_failure_stays_fatal_and_preserves_verified_release(self):
        env = self.launch_environment('_windowserver', kind='daemon')
        result = subprocess.run(['/bin/sh', '-c', self.script, *self.apply_args, '1'],
                                capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn('launchctl bootstrap system failed', result.stdout)
        self.assertIn('Keeping the verified release stage and live files', result.stdout)
        self.assertEqual(self.live.read_bytes(), self.payload)
        self.assertEqual(self.manifest.read_bytes(), self.new_manifest)
        backups = self.root.glob(f'userland-rollback.*/live{self.live}')
        self.assertEqual([backup.read_bytes() for backup in backups], [b'previous bytes'])

    def test_logged_in_gui_bootstrap_failure_stays_fatal(self):
        env = self.launch_environment('leo')
        result = subprocess.run(['/bin/sh', '-c', self.script, *self.apply_args],
                                capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn('launchctl bootstrap gui/501 failed', result.stdout)
        self.assertEqual(self.live.read_bytes(), b'previous bytes')
        self.assertEqual(self.manifest.read_bytes(), b'# boot-time manifest\n')

    @contextmanager
    def held_lock(self):
        command = ['sh', '-ec', 'exec 9>> "$1"; /usr/bin/lockf -s -t 0 9; echo held; read -r release',
                   'boot-installer', str(self.lock)]
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as holder:
            self.assertEqual(holder.stdout.readline(), 'held\n')
            yield holder
            if holder.poll() is None:
                holder.communicate('release\n', timeout=3)

    def test_waits_for_boot_installer_then_deploys(self):
        with self.held_lock() as holder:
            old = self.script.split('echo "Waiting up to', 1)[0] + '/usr/bin/lockf -s -t 0 9\n'
            original = subprocess.run(['/bin/sh', '-c', old, *self.apply_args], capture_output=True, text=True)
            self.assertEqual((original.returncode, original.stdout), (75, ''))
            with subprocess.Popen(['/bin/sh', '-c', self.script, *self.apply_args], stdout=subprocess.PIPE,
                                  text=True) as attempt:
                self.assertIn('Waiting up to 120 seconds', attempt.stdout.readline())
                self.assertEqual(self.live.read_bytes(), b'previous bytes')
                holder.communicate('release\n', timeout=3)
                output, _ = attempt.communicate(timeout=10)
        self.assertEqual(attempt.returncode, 0, output)
        self.assertIn('Userland rollback folder:', output)
        self.assertEqual(self.live.read_bytes(), self.payload)
        self.assertEqual(self.manifest.read_bytes(), self.new_manifest)

    def test_busy_timeout_logs_lock_and_leaves_stage_intact(self):
        short_wait = self.script.replace('lockf -s -t 120 9', 'lockf -s -t 1 9')
        with self.held_lock():
            attempt = subprocess.run(['/bin/sh', '-c', short_wait, *self.apply_args], capture_output=True,
                                     text=True, timeout=5)
        self.assertEqual(attempt.returncode, 75, attempt.stdout)
        self.assertIn(f'Timed out waiting for the userland installer lock: {self.lock}', attempt.stdout)
        self.assertEqual(self.live.read_bytes(), b'previous bytes')
        self.assertEqual(self.manifest.read_bytes(), b'# boot-time manifest\n')
        self.assertFalse(list(self.root.glob('userland-rollback.*')))

    def test_revalidates_metadata_after_waiting(self):
        with self.held_lock() as holder:
            with subprocess.Popen(['/bin/sh', '-c', self.script, *self.apply_args], stdout=subprocess.PIPE,
                                  text=True) as attempt:
                self.assertIn('Waiting up to 120 seconds', attempt.stdout.readline())
                self.manifest.write_bytes(b'# changed during lock wait\n')
                holder.communicate('release\n', timeout=3)
                output, _ = attempt.communicate(timeout=10)
        self.assertEqual(attempt.returncode, 1, output)
        self.assertIn('changed since it was read', output)
        self.assertEqual(self.manifest.read_bytes(), b'# changed during lock wait\n')
        self.assertEqual(self.live.read_bytes(), b'previous bytes')
        self.assertFalse(list(self.root.glob('userland-rollback.*')))


if __name__ == "__main__":
    unittest.main()
