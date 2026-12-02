#!/usr/bin/env python3
"""Host unit tests for piano-spotlight-index.sh (strictly offline, stub launchctl/mdutil/pmset)."""
import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "piano-spotlight-index.sh"
LABELS = ["com.apple.metadata.mds", "com.apple.metadata.mds.index", "com.apple.metadata.mds.scan"]
VOLUMES = ["/", "/System/Volumes/Data"]

# The unit's limits: it may only enable/bootstrap the indexers and mdutil -i on; never a disable, never -i off/-E.
FORBIDDEN = ("disable", "bootout", "mdutil -i off", "mdutil -E", "mdutil -X", "mdutil -a", "mdutil -d", "killall", "pkill")

LAUNCHCTL_STUB = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

db_path = Path(os.environ["STUB_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(" ".join(args))

def save():
    db_path.write_text(json.dumps(db, indent=2, sort_keys=True))

cmd, target = args[0], args[1] if len(args) > 1 else ""
dom, _, lbl = target.partition("/")

if cmd == "enable":
    if dom not in db["domains"]:
        sys.exit(125)
    db["enabled"].setdefault(dom, {})[lbl] = True
    save(); sys.exit(0)
if cmd == "print":
    save()
    if dom not in db["domains"] or (lbl and lbl not in db["loaded"].get(dom, [])):
        sys.exit(113)
    print(f"{target} = {{ state = running }}"); sys.exit(0)
if cmd == "bootstrap":
    plist = Path(args[2])
    lbl = plist.stem
    if dom not in db["domains"] or not plist.is_file():
        sys.exit(5)
    if lbl not in db["loaded"].setdefault(dom, []):
        db["loaded"][dom].append(lbl); save()
    sys.exit(0)
sys.exit(2)
'''

MDUTIL_STUB = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

db_path = Path(os.environ["STUB_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(" ".join(args))

def save():
    db_path.write_text(json.dumps(db, indent=2, sort_keys=True))

if args[:1] == ["-s"]:
    v = args[1]
    print("Indexing enabled." if db["volumes"].get(v, False) else "Indexing disabled.")
    save(); sys.exit(0)
if args[:2] == ["-i", "on"]:
    db["volumes"][args[2]] = True
    save(); sys.exit(0)
if args[:2] == ["-i", "off"]:
    db["volumes"][args[2]] = False
    save(); sys.exit(0)
sys.exit(2)
'''

PMSET_STUB = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path

db_path = Path(os.environ["STUB_DB"])
db = json.loads(db_path.read_text())
db["calls"].append(" ".join(sys.argv[1:]))
if sys.argv[1:] == ["-g", "batt"]:
    print(db["power"]); sys.exit(0)
sys.exit(2)
'''


class Harness:
    def __init__(self, tmp: Path):
        self.root = tmp / "root"
        self.bin = tmp / "bin"
        self.bin.mkdir()
        (self.root / "System/Library/LaunchDaemons").mkdir(parents=True)
        for l in LABELS:
            (self.root / "System/Library/LaunchDaemons" / f"{l}.plist").write_text("<plist/>")
        for name, body in (("launchctl", LAUNCHCTL_STUB), ("mdutil", MDUTIL_STUB), ("pmset", PMSET_STUB),
                           ("logger", "#!/bin/sh\nexit 0\n")):
            p = self.bin / name
            p.write_text(body)
            p.chmod(0o755)
        self.db_path = tmp / "db.json"
        self.reset_db()

    def reset_db(self, *, power="Now drawing from 'AC Power'", volumes=None, loaded=None, domains=("system",), daemons=None):
        data = {
            "domains": list(domains),
            "enabled": {},
            "loaded": {d: list(loaded or []) for d in domains},
            "volumes": volumes if volumes is not None else {v: False for v in VOLUMES},
            "power": power,
            "calls": [],
        }
        self.db_path.write_text(json.dumps(data, indent=2))
        for l in LABELS:
            f = self.root / "System/Library/LaunchDaemons" / f"{l}.plist"
            if daemons is not None and l not in daemons:
                f.unlink()

    def calls(self):
        return json.loads(self.db_path.read_text())["calls"]

    def db(self):
        return json.loads(self.db_path.read_text())

    def run(self, *args):
        env = dict(os.environ)
        env["PATH"] = f"{self.bin}:/usr/bin:/bin"
        env["PIANO_USERLAND_ROOT"] = str(self.root)
        env["STUB_DB"] = str(self.db_path)
        return subprocess.run(["/bin/sh", str(SCRIPT), *args], env=env, capture_output=True, text=True, timeout=45)


def run_tests():
    r = subprocess.run(["/bin/sh", "-n", str(SCRIPT)], capture_output=True, text=True)
    assert r.returncode == 0, f"/bin/sh -n failed: {r.stderr}"
    if shutil.which("dash"):
        r = subprocess.run(["dash", "-n", str(SCRIPT)], capture_output=True, text=True)
        assert r.returncode == 0, f"dash -n failed: {r.stderr}"

    with tempfile.TemporaryDirectory(prefix="test-spotlight-index-") as td:
        h = Harness(Path(td))

        # 1. AC power, fresh (indexing off everywhere, indexers disabled and unloaded): the full run.
        r = h.run()
        assert r.returncode == 0, r.stdout + r.stderr
        db = h.db()
        for l in LABELS:
            assert db["enabled"]["system"].get(l) is True, l
            assert l in db["loaded"]["system"], l
        assert all(db["volumes"][v] is True for v in VOLUMES), db["volumes"]
        # each of the three job files bootstrapped exactly once
        boots = [c for c in h.calls() if c.startswith("bootstrap")]
        assert sorted(c.rsplit("/", 1)[-1][:-6] for c in boots) == sorted(LABELS), boots
        assert sum(1 for c in h.calls() if c.startswith("-i on")) == 2
        # the unit's limits: nothing forbidden ever called
        for c in h.calls():
            for f in FORBIDDEN:
                assert f not in c, (f, c)

        # 2. Idempotent second run: no bootstrap again, no mdutil write again.
        before = list(h.calls())
        r2 = h.run()
        assert r2.returncode == 0, r2.stdout + r2.stderr
        after = h.calls()
        assert not [c for c in after[len(before):] if c.startswith("bootstrap")], after[len(before):]
        assert not [c for c in after[len(before):] if c.startswith("-i on")], after[len(before):]

        # 3. On battery the volume flags are left alone (piano-battery-saver owns them there); jobs still enabled.
        h.reset_db(power="Now drawing from 'Battery Power'")
        r3 = h.run()
        assert r3.returncode == 0, r3.stdout + r3.stderr
        assert not [c for c in h.calls() if "-i on" in c], h.calls()
        assert h.db()["volumes"]["/"] is False

        # 4. Battery-saver's pause in force: no volume change even on AC.
        saver = h.root / "private/var/db/piano-userland/battery-saver"
        saver.mkdir(parents=True)
        (saver / "spotlight.volumes").write_text("/\n")
        h.reset_db(power="Now drawing from 'AC Power'")
        r4 = h.run()
        assert r4.returncode == 0, r4.stdout + r4.stderr
        assert not [c for c in h.calls() if "-i on" in c], h.calls()
        (saver / "spotlight.volumes").unlink()

        # 5. A missing job file is skipped without failing the run.
        h.reset_db(power="Now drawing from 'AC Power'", daemons=[LABELS[1]])
        r5 = h.run()
        assert r5.returncode == 0, r5.stdout + r5.stderr
        assert LABELS[0] not in h.db()["loaded"]["system"]
        assert LABELS[1] in h.db()["loaded"]["system"]
        assert h.db()["enabled"]["system"][LABELS[0]] is True

        # 6. A volume already indexing is left alone (no mdutil -i on for it).
        h.reset_db(power="Now drawing from 'AC Power'", volumes={"/": True, "/System/Volumes/Data": False})
        h.run()
        ons = [c for c in h.calls() if c.startswith("-i on")]
        assert ons == ["-i on /System/Volumes/Data"], ons

        # 7. --status changes nothing.
        h.reset_db(power="Now drawing from 'AC Power'")
        calls_before = len(h.calls())
        r7 = h.run("--status")
        assert r7.returncode == 0 and "com.apple.metadata.mds" in r7.stdout
        assert len(h.calls()) == calls_before + 5  # three prints + two -s reads, no writes

        # 8. The kill switch changes nothing.
        state = h.root / "private/var/db/piano-userland/spotlight-index"
        state.mkdir(parents=True, exist_ok=True)
        (state / "off").touch()
        h.reset_db(power="Now drawing from 'AC Power'")
        r8 = h.run()
        assert r8.returncode == 0, r8.stdout + r8.stderr
        assert "kill switch" in (state / "log").read_text(), (state / "log").read_text()
        assert h.calls() == [], h.calls()

    print("ALL 8 HOST UNIT TESTS PASSED (piano-spotlight-index.sh)")


if __name__ == "__main__":
    run_tests()
