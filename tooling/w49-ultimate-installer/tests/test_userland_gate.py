"""Run the live shell against host files and inject incomplete SSH evidence."""

import hashlib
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

from pad_userland_gate import Expected, expected_userland, signatures, verify_live


ADDON = "/private/var/ngpu/addons/NativeAdrenoMetal.bundle/Contents/MacOS/"
APP_LIBRARY = "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/"
CRYPTEX = "/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/"
# Paths and digests from the Pad1 22:35 boot check.
ADRENO = (
    ("NativeAdrenoMetal",
     "b6df1a49ec342c5c9980be110fc00a63a3f6ce1acfc3510306c632f17c3df9e2",
     "d1bbf66be9e0e457351524c64bd2c2d67b5b5a13",
     "0492f620c333e3b19c8d228347259f7dd1039faede1d950f20967e179b69916c",
     "d1083181e74aad8abd1ef8a74053d230b856ccda3f654b9e38665bc5f402acea"),
    ("libvulkan_freedreno.dylib",
     "121f738113a056ac2c75b2fba8c4cc964fbb922e98b06eec7ea32e9c8e754637",
     "f0ac83f95c3cdffb155548a2f84ff256fd5670dc",
     "75d637379be337901f476ae95b3f1022490b5292f4665389f5e459fca6448005",
     "b411cc6b2fa2fbde2b15d620ce0631f7072188b2b4c19a8e0fcd9b7045f5037b"),
)


class LiveScanTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent)
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.log_messages = []

    def log(self, message):
        self.log_messages.append(message)

    def remote(self, shell, log, timeout):
        return subprocess.run(shlex.split(shell), capture_output=True, text=True, timeout=timeout)

    def test_hashes_and_codesigns_signed_file_and_link_target(self):
        binary = self.root / "real path"
        shutil.copyfile("/bin/echo", binary)
        link = self.root / "Cryptex link"
        link.symlink_to(binary)
        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
        target = str(binary)
        target_digest = hashlib.sha256(target.encode()).hexdigest()
        hashes = signatures(binary)
        self.assertTrue(hashes)
        rows = {
            "regular": Expected(target, digest, "0755", "root:wheel", hashes),
            "link": Expected(str(link), target_digest, "0755", "root:wheel", hashes, target, digest),
        }
        self.assertTrue(verify_live(self, rows, set(hashes.values()), self.root / "ssh.log"), self.log_messages)
        self.assertFalse(verify_live(self, rows, set(), self.root / "ssh.log"))
        self.assertTrue(any("Absent from ESP trust cache" in line for line in self.log_messages))
        binary.unlink()
        self.assertFalse(verify_live(self, rows, set(hashes.values()), self.root / "ssh.log"))
        self.assertTrue(any("live unavailable" in line and str(link) in line for line in self.log_messages))

    def test_missing_or_duplicate_scan_rows_fail_closed(self):
        dest, digest = "/usr/local/bin/probe", "a" * 64
        rows = {"probe": Expected(dest, digest, "0755", "root:wheel", {})}
        good = f"PIANO_LIVE\t{dest}\t-\t{digest}\t-\n"
        for evidence in ("", good + good):
            with self.subTest(evidence=evidence):
                self.remote = lambda *args, **kwargs: subprocess.CompletedProcess([], 0, evidence)
                self.assertFalse(verify_live(self, rows, set(), self.root / "ssh.log"))


class AdrenoLinkTests(unittest.TestCase):
    def setUp(self):
        self.cache = {cd for _, _, cd, _, _ in ADRENO}

    def expected(self, prefix=APP_LIBRARY, *, pad="pad1"):
        files = {}
        links = {}
        cdhashes = {}
        for name, sha, cd, _, _ in ADRENO:
            target = prefix + name
            files[target.casefold()] = (target, sha, name)
            links[ADDON + name] = target
            cdhashes[name] = {"arm64e": cd}
        with patch("pad_userland_gate.build_input", return_value=({}, files, {}, links)), \
                patch("pad_userland_gate.signatures", side_effect=cdhashes.__getitem__):
            return expected_userland(SimpleNamespace(cdhashes=self.cache), pad=pad)

    def verify(self, expected, evidence, *, cache=None, exit_code=0):
        output = "".join(f"PIANO_LIVE\t{dest}\t{link}\t{sha}\t{hashes}\n"
                         for dest, link, sha, hashes in evidence)
        self.log_messages = []
        remote = Mock(return_value=subprocess.CompletedProcess([], exit_code, output))
        run = SimpleNamespace(remote=remote, log=self.log_messages.append)
        result = verify_live(run, expected, self.cache if cache is None else cache, Path("ssh.log"))
        if any(item.alternate_link_sha for item in expected.values()):
            self.assertIs(remote.call_args.kwargs["sudo"], True)
        return result

    def test_accepts_both_link_text_hashes(self):
        for pad in ("pad1", "pad2"):
            for prefix in (APP_LIBRARY, CRYPTEX):
                expected = self.expected(prefix, pad=pad)
                for name, sha, cd, app_link_sha, cryptex_link_sha in ADRENO:
                    dest = ADDON + name
                    item = expected[dest.casefold()]
                    with self.subTest(pad=pad, path=dest, expected_target=item.target):
                        self.assertEqual(item.target, prefix + name)
                        primary, alternate = (app_link_sha, cryptex_link_sha)
                        if prefix == CRYPTEX:
                            primary, alternate = alternate, primary
                        self.assertEqual((item.digest, item.alternate_link_sha), (primary, alternate))
                        for link_sha in (primary, alternate):
                            self.assertTrue(self.verify({dest: item}, [(dest, link_sha, sha, f"arm64e={cd},")]),
                                            self.log_messages)

    def test_replays_pad1_cryptex_links_with_unavailable_cdhashes(self):
        evidence = [(ADDON + name, cryptex_sha, sha, "arm64e=unavailable,")
                    for name, sha, _, _, cryptex_sha in ADRENO]
        self.assertTrue(self.verify(self.expected(), evidence), self.log_messages)

    def test_pad2_cryptex_links_use_verified_payload_cdhashes(self):
        evidence = [(ADDON + name, cryptex_sha, sha, "arm64e=unavailable,")
                    for name, sha, _, _, cryptex_sha in ADRENO]
        self.assertTrue(self.verify(self.expected(pad="pad2"), evidence), self.log_messages)

    def test_fallback_rejects_unverified_evidence(self):
        name, sha, cd, app_link_sha, cryptex_link_sha = ADRENO[0]
        dest = ADDON + name
        unavailable = "arm64e=unavailable,"
        evidence = (dest, cryptex_link_sha, sha, unavailable)
        cases = (
            ("wrong link text", (dest, "0" * 64, sha, unavailable), self.cache, 0),
            ("payload digest as link digest", (dest, sha, sha, unavailable), self.cache, 0),
            ("wrong payload digest", (dest, cryptex_link_sha, ADRENO[1][1], unavailable), self.cache, 0),
            ("changed during scan", (dest, cryptex_link_sha, "changed-during-scan", unavailable), self.cache, 0),
            ("wrong reported CDHash", (dest, cryptex_link_sha, sha, f"arm64e={ADRENO[1][2]},"), self.cache, 0),
            ("missing architecture evidence", (dest, cryptex_link_sha, sha, "-"), self.cache, 0),
            ("CDHash absent from cache", evidence, self.cache - {cd}, 0),
            ("failed scan", evidence, self.cache, 1),
        )
        for pad in ("pad1", "pad2"):
            item = self.expected(pad=pad)[dest.casefold()]
            for reason, row, cache, exit_code in cases:
                with self.subTest(pad=pad, reason=reason):
                    self.assertFalse(self.verify({dest: item}, [row], cache=cache, exit_code=exit_code))

        unspecified = self.expected(pad=None)[dest.casefold()]
        self.assertFalse(self.verify({dest: unspecified}, [(dest, app_link_sha, sha, unavailable)]))


if __name__ == "__main__":
    unittest.main()
