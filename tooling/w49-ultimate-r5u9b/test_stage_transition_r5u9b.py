"""Host test (r5u9b): between the predecessor (pad1 r5u9, pad2 r5u7b) and r5u9b, the deployment picks its own stage in both
directions; round 5 stays selectable; a deployment that names no stage is still refused."""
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
R5U8 = (W.parent / "w49-r5u9" / PAD / "userland-w49-ultimate-r5u9") if PAD == "pad1" else \
    (W.parent / "w49-r5u7b" / PAD / "userland-w49-ultimate-r5u7b")   # the installed predecessor
R5U9 = W / PAD / "userland-w49-ultimate-r5u9b"


def entry(stage):
    return {"directory": str(stage), "installer_sha256": user.sum_file(stage / "install.sh"),
            **{name: user.sum_file(stage / name) for name in ("manifest.tsv", "SHA256SUMS")}}


def metadata(stage):
    return tuple((stage / name).read_text() for name in ("manifest.tsv", "SHA256SUMS"))


class R5u9Selection(unittest.TestCase):
    releases = [entry(p / "stage") for p in (R5U8, R5, R5U9)]

    def target(self, origin, package):
        return transition(self.releases, metadata(origin / "stage"), user.deployment(package))[0]

    def test_shared_installer(self):
        if PAD == "pad1":
            self.assertEqual(user.sum_file(R5U8 / "stage/install.sh"), user.sum_file(R5U9 / "stage/install.sh"))

    def test_forward_r5u8_to_r5u9(self):
        self.assertEqual(self.target(R5U8, R5U9), metadata(R5U9 / "stage")[0])

    def test_rollback_r5u9_to_r5u8(self):
        self.assertEqual(self.target(R5U9, R5U8), metadata(R5U8 / "stage")[0])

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
