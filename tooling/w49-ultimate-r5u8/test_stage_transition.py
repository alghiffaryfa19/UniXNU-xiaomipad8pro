"""Host test: the release-local stage_transition picks, among released stages that share one
stage installer, the stage whose rows the deployment names, and refuses ambiguity."""
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
W = HERE.parents[2]
sys.path[:0] = [str(W / "installer"), str(HERE)]
import pad_userland as user
from stage_transition import transition

R5 = W / "pad2" / "round5-userland-base"   # the Round 5 stage/root/deployment
R5U = W.parent / "w49-r6c-local" / "pad2" / "userland-w49-ultimate-r5u"       # Piano Monitor fold (installer 3b74dafe)
R5U6 = W / "pad2" / "userland-w49-ultimate-r5u6"                              # Round 5 stage + NAM (installer 4c3c1dba)
STAGES = {"round5": R5 / "stage", "r5u": R5U / "stage", "r5u6": R5U6 / "stage"}


def entry(stage):
    return {"directory": str(stage), "installer_sha256": user.sum_file(stage / "install.sh"),
            **{name: user.sum_file(stage / name) for name in ("manifest.tsv", "SHA256SUMS")}}


def metadata(stage):
    return tuple((stage / name).read_text() for name in ("manifest.tsv", "SHA256SUMS"))


def changes_for(package):
    return user.deployment(package)


class TargetSelection(unittest.TestCase):
    releases = [entry(STAGES[name]) for name in ("round5", "r5u", "r5u6")]

    def target_manifest(self, origin, package):
        return transition(self.releases, metadata(STAGES[origin]), changes_for(package))[0]

    def test_r5u6_has_its_own_installer(self):
        # r5u6's install.sh carries the legacy-agent retirement guard: three distinct stage installers.
        self.assertEqual(len({entry["installer_sha256"] for entry in self.releases}), 3)

    def test_shared_installer_selects_the_matching_stage(self):
        self.assertEqual(self.target_manifest("r5u", R5U6), metadata(STAGES["r5u6"])[0])
        self.assertEqual(self.target_manifest("r5u", R5), metadata(STAGES["round5"])[0])
        self.assertEqual(self.target_manifest("r5u6", R5), metadata(STAGES["round5"])[0])

    def test_unique_installer_still_moves_forward(self):
        # pad2 rollback from r5u6 to the Monitor stage it runs today.
        self.assertEqual(self.target_manifest("r5u6", R5U), metadata(STAGES["r5u"])[0])

    def test_deployment_matching_no_stage_is_refused(self):
        rows = dict(changes_for(R5U6))
        key = next(k for k in rows if k.endswith("/nativeadrenometal"))
        rows[key] = user.File(rows[key].dest, "0" * 64, rows[key].mode, rows[key].owner, rows[key].source)
        with self.assertRaisesRegex(ValueError, "disagrees with deployment"):
            transition(self.releases, metadata(STAGES["r5u"]), rows)

    def test_unknown_origin_is_refused(self):
        with self.assertRaisesRegex(ValueError, "Installed stage differs"):
            transition(self.releases[:1] + self.releases[2:], metadata(STAGES["r5u"]), changes_for(R5U6))


if __name__ == "__main__":
    unittest.main()
