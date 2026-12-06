"""Exercise an added release path through the production rollback stage shell."""
import getpass
import grp
from hashlib import sha256
import io
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from pad_userland import APPLY, Removal, checksum_text, merge_stage


def digest(data):
    return sha256(data).hexdigest()


class RollbackRemovalTest(unittest.TestCase):
    def replay(self, live_bytes, *, succeeds):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            stage = root / 'userland'
            live = root / 'live/nam-gl-compiler'
            live.parent.mkdir()
            wanted = b'verified release payload'
            live.write_bytes(live_bytes)
            item = Removal('/usr/local/libexec/nam-gl-compiler', digest(wanted))
            packaged = stage / item.staged
            packaged.parent.mkdir(parents=True)
            packaged.write_bytes(wanted)
            install = b'#!/bin/sh\nexit 0\n'
            (stage / 'install.sh').write_bytes(install)
            manifest = f'# stage\npad-install\tfile\t1\t0755\troot\twheel\t{item.sha}\t{item.staged}\t{item.dest}\t-\n'
            sums = checksum_text({'manifest.tsv': digest(manifest.encode()), 'install.sh': digest(install), item.staged: item.sha})
            (stage / 'manifest.tsv').write_text(manifest)
            (stage / 'SHA256SUMS').write_text(sums)
            new_manifest, new_sums, uploads = merge_stage(manifest, sums, {item.dest: item})
            self.assertFalse(uploads)
            self.assertEqual(new_manifest, '# stage\n')
            self.assertEqual(merge_stage(new_manifest, new_sums, {item.dest: item})[:2], (new_manifest, new_sums))
            archive = root / 'rollback.tar'
            with tarfile.open(archive, 'w') as tar:
                for name, body in {
                    'manifest.tsv': new_manifest, 'SHA256SUMS': new_sums, 'updates.tsv': '',
                    'destinations': f'{live}\n', 'removals.tsv': f'{item.staged}\t{item.dest}\t{item.sha}\n',
                }.items():
                    data = body.encode()
                    entry = tarfile.TarInfo(name)
                    entry.size = len(data)
                    tar.addfile(entry, io.BytesIO(data))
            shell = (APPLY.replace('/private/var/piano/userland', str(stage))
                     .replace('/private/var/db/piano-userland', str(root / 'state'))
                                          .replace('retired="$work/staged/$rel"', f'retired="$work/staged/$rel"; dest="{live}"')
                     .replace('            safe_parents "$dest"\n            if', f'            dest="{live}"\n            safe_parents "$dest"\n            if')
                     .replace('-o root -g wheel', f'-o {getpass.getuser()} -g {grp.getgrgid(os.getgid()).gr_name}'))
            result = subprocess.run(['/bin/sh', '-c', shell, 'fixture', archive, digest(archive.read_bytes()),
                                     digest(manifest.encode()), digest(sums.encode()), 'deploy'],
                                    capture_output=True, text=True)
            if succeeds:
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertFalse(live.exists())
                self.assertFalse(packaged.exists())
                self.assertEqual((stage / 'manifest.tsv').read_text(), new_manifest)
                self.assertEqual((stage / 'SHA256SUMS').read_text(), new_sums)
            else:
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertEqual(live.read_bytes(), live_bytes)
                self.assertEqual(packaged.read_bytes(), wanted)
                self.assertEqual((stage / 'manifest.tsv').read_text(), manifest)

    def test_removes_known_candidate_payload(self):
        self.replay(b'verified release payload', succeeds=True)

    def test_refuses_unrelated_live_bytes(self):
        self.replay(b'unrelated changed bytes', succeeds=False)


if __name__ == '__main__':
    unittest.main()
