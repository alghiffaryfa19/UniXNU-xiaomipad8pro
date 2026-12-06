"""Host test (r5u9c): between the installed predecessor (pad1 r5u9 or r5u9b-nokeys, pad2 r5u7b; release.INSTALLED) and
r5u9c, the deployment picks its own stage in both directions; round 5 stays selectable; r5u9b-nokeys and r5u9c (one
installer, they differ in the en0 job file only) are told apart; a deployment that names no stage is still refused."""
import os
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
W = HERE.parents[2]
sys.path[:0] = [str(W / "installer"), str(HERE)]
import pad_userland as user
from stage_transition import transition

PAD = os.environ.get("SYSOPT_PAD", "pad1")
R5 = W / PAD / "round5-userland-base"
os.environ.setdefault("SYSOPT_PAD", PAD)
from release import INSTALLED
R5U8 = INSTALLED[1]   # the installed predecessor's package
R5U9B = W.parent / "w49-r5u9b-nokeys" / PAD / "userland-w49-ultimate-r5u9b"
R5U9 = W / PAD / "userland-w49-ultimate-r5u9c"


def entry(stage):
    return {"directory": str(stage), "installer_sha256": user.sum_file(stage / "install.sh"),
            **{name: user.sum_file(stage / name) for name in ("manifest.tsv", "SHA256SUMS")}}


def metadata(stage):
    return tuple((stage / name).read_text() for name in ("manifest.tsv", "SHA256SUMS"))


class R5u9Selection(unittest.TestCase):
    releases = [entry(p / "stage") for p in dict.fromkeys((R5U8, R5, R5U9B, R5U9))]

    def target(self, origin, package):
        return transition(self.releases, metadata(origin / "stage"), user.deployment(package))[0]

    def test_shared_installer(self):
        if PAD == "pad1":
            self.assertEqual(user.sum_file(R5U8 / "stage/install.sh"), user.sum_file(R5U9 / "stage/install.sh"))

    def test_forward_r5u8_to_r5u9(self):
        self.assertEqual(self.target(R5U8, R5U9), metadata(R5U9 / "stage")[0])

    def test_rollback_r5u9_to_r5u8(self):
        self.assertEqual(self.target(R5U9, R5U8), metadata(R5U8 / "stage")[0])

    def test_r5u9b_and_r5u9c_told_apart(self):
        self.assertEqual(user.sum_file(R5U9B / "stage/install.sh"), user.sum_file(R5U9 / "stage/install.sh"))
        self.assertEqual(self.target(R5U9B, R5U9), metadata(R5U9 / "stage")[0])
        self.assertEqual(self.target(R5U9, R5U9B), metadata(R5U9B / "stage")[0])

    def test_round5_target(self):
        self.assertEqual(self.target(R5U9, R5), metadata(R5 / "stage")[0])

    def test_deployment_matching_no_stage_is_refused(self):
        rows = dict(user.deployment(R5U9))
        key = next(k for k in rows if k.endswith("/piano-desktop-ux"))
        rows[key] = user.File(rows[key].dest, "0" * 64, rows[key].mode, rows[key].owner, rows[key].source)
        with self.assertRaisesRegex(ValueError, "disagrees with deployment|ambiguous"):
            transition(self.releases, metadata(R5U8 / "stage"), rows)


if __name__ == "__main__":
    unittest.main()
