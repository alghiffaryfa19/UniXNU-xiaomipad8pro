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

R6B = W.parent / "w49-r6b" / "pad2"
STAGES = {
    "r6b-daily": R6B / "userland-w49-ultimate-r6b/stage",
    "r6b-fallback": R6B / "userland-w49-ultimate-r6b-fallback/stage",
    "r6c3": W / "pad2/userland-w49-ultimate-r5u/stage",
}


def entry(stage):
    return {"directory": str(stage), "installer_sha256": user.sum_file(stage / "install.sh"),
            **{name: user.sum_file(stage / name) for name in ("manifest.tsv", "SHA256SUMS")}}


def metadata(stage):
    return tuple((stage / name).read_text() for name in ("manifest.tsv", "SHA256SUMS"))


def changes_for(package):
    return user.deployment(package)


class TargetSelection(unittest.TestCase):
    releases = [entry(STAGES[name]) for name in ("r6b-daily", "r6b-fallback", "r6c3")]

    def target_manifest(self, origin, package):
        result = transition(self.releases, metadata(STAGES[origin]), changes_for(package))
        return result[0]

    def test_shared_installer_selects_the_matching_stage(self):
        self.assertEqual(self.target_manifest("r6c3", R6B / "userland-w49-ultimate-r6b"),
                         metadata(STAGES["r6b-daily"])[0])
        self.assertEqual(self.target_manifest("r6c3", R6B / "userland-w49-ultimate-r6b-fallback"),
                         metadata(STAGES["r6b-fallback"])[0])
        self.assertEqual(self.target_manifest("r6b-daily", R6B / "userland-w49-ultimate-r6b-fallback"),
                         metadata(STAGES["r6b-fallback"])[0])

    def test_unique_installer_still_moves_forward(self):
        self.assertEqual(self.target_manifest("r6b-daily", W / "pad2/userland-w49-ultimate-r5u"),
                         metadata(STAGES["r6c3"])[0])

    def test_deployment_matching_no_stage_is_refused(self):
        rows = dict(changes_for(R6B / "userland-w49-ultimate-r6b-fallback"))
        key = next(k for k in rows if k.endswith("/nativeadrenometal"))
        rows[key] = user.File(rows[key].dest, "0" * 64, rows[key].mode, rows[key].owner, rows[key].source)
        with self.assertRaisesRegex(ValueError, "disagrees with deployment or is ambiguous"):
            transition(self.releases, metadata(STAGES["r6c3"]), rows)

    def test_unknown_origin_is_refused(self):
        with self.assertRaisesRegex(ValueError, "Installed stage differs"):
            transition(self.releases[1:], metadata(STAGES["r6b-daily"]),
                       changes_for(W / "pad2/userland-w49-ultimate-r5u"))


if __name__ == "__main__":
    unittest.main()
