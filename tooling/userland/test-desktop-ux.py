#!/usr/bin/env python3
"""Host unit tests for piano-desktop-ux.sh (strictly offline, stub launchctl).

The entry table under test (2026-12-02 Codex P1 fix): each entry names its launchd label and its plist file stem
separately — GamePolicyAgent is a gui LaunchAgent, not a system daemon, and WindowManager's live label
(com.apple.WindowManager.agent) differs from its plist file name (com.apple.WindowManager.plist).
"""
import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "piano-desktop-ux.sh"
SYS = [("com.apple.GameController.gamecontrollerd", "com.apple.GameController.gamecontrollerd")]
GUI = [("com.apple.GamePolicyAgent", "com.apple.GamePolicyAgent"),
       ("com.apple.WindowManager.agent", "com.apple.WindowManager"),
       ("com.apple.usernoted", "com.apple.usernoted"),
       ("com.apple.chronod", "com.apple.chronod")]

# The unit's limits: enable + bootstrap only; it must never disable, boot out or unload anything.
FORBIDDEN = ("disable", "bootout", "killall", "pkill", "launchctl remove", "SIGSTOP")

LAUNCHCTL_STUB = r'''#!/usr/bin/env python3
import json, os, re, sys
from pathlib import Path

db_path = Path(os.environ["STUB_DB"])
db = json.loads(db_path.read_text())
args = sys.argv[1:]
db["calls"].append(" ".join(args))

def save():
    db_path.write_text(json.dumps(db, indent=2, sort_keys=True))

def split(target):
    parts = target.split("/")
    if parts[0] in ("gui", "user"):
        if len(parts) >= 3:
            return f"{parts[0]}/{parts[1]}", "/".join(parts[2:])
        return target, None
    dom, _, lbl = target.partition("/")
    return dom, lbl

cmd = args[0]
if cmd == "enable":
    dom, lbl = split(args[1])
    if dom not in db["domains"]:
        sys.exit(125)
    db["enabled"].setdefault(dom, {})[lbl] = True
    save(); sys.exit(0)
if cmd == "print":
    save()
    dom, lbl = split(args[1])
    if dom not in db["domains"] or (lbl and lbl not in db["loaded"].get(dom, [])):
        sys.exit(113)
    print(f"{args[1]} = {{ state = running }}"); sys.exit(0)
if cmd == "bootstrap":
    dom, _ = split(args[1])
    plist = Path(args[2])
    text = plist.read_text()
    m = re.search(r"<key>Label</key>\s*<string>([^<]+)</string>", text)   # launchd takes the label from the plist
    lbl = m.group(1) if m else plist.stem
    if dom not in db["domains"] or not plist.is_file():
        sys.exit(5)
    if lbl not in db["loaded"].setdefault(dom, []):
        db["loaded"][dom].append(lbl); save()
    sys.exit(0)
sys.exit(2)
'''


def plist_body(label):
    return (f'<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0">'
            f'<dict><key>Label</key><string>{label}</string></dict></plist>\n')


class Harness:
    def __init__(self, tmp: Path):
        self.root = tmp / "root"
        self.bin = tmp / "bin"
        self.bin.mkdir()
        (self.root / "System/Library/LaunchDaemons").mkdir(parents=True)
        (self.root / "System/Library/LaunchAgents").mkdir(parents=True)
        for label, stem in SYS:
            (self.root / "System/Library/LaunchDaemons" / f"{stem}.plist").write_text(plist_body(label))
        for label, stem in GUI:
            (self.root / "System/Library/LaunchAgents" / f"{stem}.plist").write_text(plist_body(label))
        p = self.bin / "launchctl"
        p.write_text(LAUNCHCTL_STUB)
        p.chmod(0o755)
        lg = self.bin / "logger"
        lg.write_text("#!/bin/sh\nexit 0\n")
        lg.chmod(0o755)
        self.db_path = tmp / "db.json"
        self.reset_db()

    def reset_db(self, *, domains=("system", "gui/501"), loaded=None):
        data = {
            "domains": list(domains),
            "enabled": {},
            "loaded": {d: list(loaded or []) for d in domains},
            "calls": [],
        }
        self.db_path.write_text(json.dumps(data, indent=2))

    def calls(self):
        return json.loads(self.db_path.read_text())["calls"]

    def db(self):
        return json.loads(self.db_path.read_text())

    def run(self, *args, uid=None):
        env = dict(os.environ)
        env["PATH"] = f"{self.bin}:/usr/bin:/bin"
        env["PIANO_USERLAND_ROOT"] = str(self.root)
        env["STUB_DB"] = str(self.db_path)
        if uid:
            env["PIANO_DESKTOP_UX_UID"] = str(uid)
        return subprocess.run(["/bin/sh", str(SCRIPT), *args], env=env, capture_output=True, text=True, timeout=45)


def run_tests():
    r = subprocess.run(["/bin/sh", "-n", str(SCRIPT)], capture_output=True, text=True)
    assert r.returncode == 0, f"/bin/sh -n failed: {r.stderr}"
    if shutil.which("dash"):
        r = subprocess.run(["dash", "-n", str(SCRIPT)], capture_output=True, text=True)
        assert r.returncode == 0, f"dash -n failed: {r.stderr}"

    with tempfile.TemporaryDirectory(prefix="test-desktop-ux-") as td:
        h = Harness(Path(td))

        # 1. Fresh system with a live gui/501 session: every label enabled, every job file bootstrapped,
        #    the label used for enable/print and the exact plist path for bootstrap.
        r = h.run()
        assert r.returncode == 0, r.stdout + r.stderr
        db = h.db()
        for label, stem in SYS:
            assert db["enabled"]["system"].get(label) is True, label
            assert label in db["loaded"]["system"], label
        for label, stem in GUI:
            assert db["enabled"]["gui/501"].get(label) is True, label
            assert label in db["loaded"]["gui/501"], label
        calls = h.calls()
        assert "enable gui/501/com.apple.WindowManager.agent" in calls, calls
        assert "print gui/501/com.apple.WindowManager.agent" in calls, calls
        assert f"bootstrap gui/501 {h.root}/System/Library/LaunchAgents/com.apple.WindowManager.plist" in calls, calls
        assert "enable system/com.apple.GameController.gamecontrollerd" in calls, calls
        assert f"bootstrap system {h.root}/System/Library/LaunchDaemons/com.apple.GameController.gamecontrollerd.plist" in calls, calls
        # GamePolicyAgent went to the gui domain, never to system
        assert not [c for c in calls if c.startswith("enable system/com.apple.GamePolicyAgent")], calls
        assert not [c for c in calls if "GamePolicyAgent" in c and "LaunchDaemons" in c], calls
        assert not [c for c in calls if c.startswith("bootstrap system") and "GamePolicyAgent" in c], calls
        for c in calls:
            for f in FORBIDDEN:
                assert f not in c, (f, c)

        # 2. Idempotent second run: nothing bootstrapped again.
        before = list(h.calls())
        r2 = h.run()
        assert r2.returncode == 0, r2.stdout + r2.stderr
        assert not [c for c in h.calls()[len(before):] if c.startswith("bootstrap")], h.calls()[len(before):]

        # 3. No GUI session: the gui enables fail best-effort (the override DB belongs to the
        #    login; the labels have no disable anyway, so launchd loads them at the next login).
        h.reset_db(domains=("system",))
        r3 = h.run()
        assert r3.returncode == 0, r3.stdout + r3.stderr
        db = h.db()
        assert "gui/501" not in db["enabled"] or not db["enabled"]["gui/501"]
        assert not [c for c in h.calls() if c.startswith("bootstrap gui")], h.calls()

        # 4. A missing job file is skipped without failing the run (system and gui alike).
        h.reset_db()
        (h.root / "System/Library/LaunchAgents/com.apple.GamePolicyAgent.plist").unlink()
        (h.root / "System/Library/LaunchAgents/com.apple.WindowManager.plist").unlink()
        r4 = h.run()
        assert r4.returncode == 0, r4.stdout + r4.stderr
        db = h.db()
        assert "com.apple.GameController.gamecontrollerd" in db["loaded"]["system"]
        assert "com.apple.GamePolicyAgent" not in db["loaded"]["gui/501"]
        assert db["enabled"]["gui/501"]["com.apple.GamePolicyAgent"] is True
        assert "com.apple.WindowManager.agent" not in db["loaded"]["gui/501"]
        assert "com.apple.usernoted" in db["loaded"]["gui/501"]
        (h.root / "System/Library/LaunchAgents/com.apple.GamePolicyAgent.plist").write_text(plist_body("com.apple.GamePolicyAgent"))
        (h.root / "System/Library/LaunchAgents/com.apple.WindowManager.plist").write_text(plist_body("com.apple.WindowManager.agent"))

        # 5. Another uid: PIANO_DESKTOP_UX_UID moves the gui domain.
        h.reset_db(domains=("system", "gui/502"))
        r5 = h.run(uid=502)
        assert r5.returncode == 0, r5.stdout + r5.stderr
        db = h.db()
        assert db["enabled"]["gui/502"]["com.apple.chronod"] is True
        assert db["enabled"]["gui/502"]["com.apple.GamePolicyAgent"] is True
        assert db["enabled"].get("gui/501", {}) == {}

        # 6. --status changes nothing beyond prints.
        h.reset_db()
        h.run()
        n = len(h.calls())
        r6 = h.run("--status")
        assert r6.returncode == 0 and "GamePolicyAgent" in r6.stdout and "gui/501" in r6.stdout
        assert "WindowManager.agent" in r6.stdout
        assert len(h.calls()) == n + 5  # one system print + four gui prints

        # 7. The kill switch changes nothing.
        state = h.root / "private/var/db/piano-userland/desktop-ux"
        state.mkdir(parents=True, exist_ok=True)
        (state / "off").touch()
        h.reset_db()
        r7 = h.run()
        assert r7.returncode == 0, r7.stdout + r7.stderr
        assert h.calls() == [], h.calls()
        assert "kill switch" in (state / "log").read_text()

    print("ALL 7 HOST UNIT TESTS PASSED (piano-desktop-ux.sh)")


if __name__ == "__main__":
    run_tests()
