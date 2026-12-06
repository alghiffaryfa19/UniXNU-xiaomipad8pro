"""Host test: the r5u5 stage, applied over the Round 5 stage with the production install.sh in a fixture root, leaves the
nine per-user jobs as /Library/LaunchAgents plists (RunAtLoad, no BundleProgram, program present and executable),
keeps the sealed Piano Monitor bundle intact, queues a first-login profile of the main app only, and passes --check.

Usage: test_legacy_agents.py ROUND5_STAGE R5U5_STAGE LOG
"""
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from legacy_agents import AGENTS, BUNDLE, LABELS

# A stateful launchctl: services loaded by bootstrap until bootout, disable/enable overrides, no GUI session
# (nobody logged in, as at the login window), the system domain present.
LAUNCHCTL = r"""#!/bin/sh
echo "$*" >> @CALLS@
st=@STATE@; mkdir -p "$st/loaded" "$st/disabled"
key() { printf '%s' "$1" | tr '/' '_'; }
case "$1" in
print)
  case "$2" in system) exit 0 ;; gui/*/*|system/*) [ -e "$st/loaded/$(key "$2")" ] && { echo "path = $(cat "$st/loaded/$(key "$2")")"; exit 0; }; echo "Could not find service" >&2; exit 113 ;;
  *) echo "Could not find domain" >&2; exit 113 ;; esac ;;
print-disabled) for f in "$st/disabled/$(key "$2")"_*; do [ -e "$f" ] || continue; echo "	\"${f##*_}\" => disabled"; done; exit 0 ;;
disable) : > "$st/disabled/$(key "$2")"; exit 0 ;;
enable) rm -f "$st/disabled/$(key "$2")"; exit 0 ;;
bootstrap) label=$(/usr/bin/plutil -extract Label raw -o - "$3" 2>/dev/null || basename "$3" .plist); echo "$3" > "$st/loaded/$(key "$2/$label")"; exit 0 ;;
bootout) if [ $# -ge 3 ]; then label=$(/usr/bin/plutil -extract Label raw -o - "$3" 2>/dev/null || basename "$3" .plist); rm -f "$st/loaded/$(key "$2/$label")"; else rm -f "$st/loaded/$(key "$2")"; fi; exit 0 ;;
*) exit 0 ;;
esac
"""
old_stage, new_stage, log = (Path(p).resolve() for p in sys.argv[1:4])
lines = []
with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR")) as directory:
    root = Path(directory) / "root"
    root.mkdir()
    stubs = Path(directory) / "bin"
    stubs.mkdir()
    calls = Path(directory) / "launchctl.log"
    state = Path(directory) / "launchd"
    (stubs / "launchctl").write_text(LAUNCHCTL.replace("@CALLS@", str(calls)).replace("@STATE@", str(state)))
    (stubs / "logger").write_text("#!/bin/sh\nexit 0\n")
    for stub in stubs.iterdir():
        stub.chmod(0o755)
    env = {**os.environ, "PATH": f"{stubs}:/usr/bin:/bin:/usr/sbin:/sbin", "PIANO_USERLAND_ROOT": str(root),
           "PIANO_USERLAND_NOCHOWN": "1"}

    def run(stage, mode):
        copy = Path(directory) / ("stage-" + stage.parent.name + mode)
        shutil.rmtree(copy, ignore_errors=True)
        shutil.copytree(stage, copy, symlinks=True)
        result = subprocess.run(["/bin/sh", copy / "install.sh", mode], env=env, capture_output=True, text=True)
        lines.append(f"== {stage} {mode}: exit {result.returncode}\n{result.stdout}{result.stderr}")
        return result

    first = run(old_stage, "--live")
    second = run(new_stage, "--live")
    check = run(new_stage, "--check")
    failures = []
    for label in LABELS:
        plist = root / AGENTS.lstrip("/") / f"{label}.plist"
        if not plist.is_file():
            failures.append(f"{label}: no {AGENTS}{label}.plist")
            continue
        job = plistlib.loads(plist.read_bytes())
        program = job["ProgramArguments"][0]
        placed = root / program.lstrip("/") if program.startswith("/usr/local/") else Path(program)
        ok = (job.get("Label") == label and job.get("RunAtLoad") is True and "BundleProgram" not in job
              and placed.is_file() and os.access(placed, os.X_OK))
        lines.append(f"{label}: plist {'OK' if ok else 'BAD'} RunAtLoad={job.get('RunAtLoad')} "
                     f"BundleProgram={'BundleProgram' in job} Disabled={job.get('Disabled', False)} program={program}")
        if not ok:
            failures.append(label)
        if not (root / BUNDLE.lstrip("/") / f"{label}.plist").is_file():
            failures.append(f"{label}: bundled resource missing (seal)")
    seal = subprocess.run(["/usr/bin/codesign", "--verify", "--strict", root / "Applications/PianoMonitor.app"],
                          capture_output=True, text=True)
    lines.append(f"PianoMonitor.app seal: exit {seal.returncode} {seal.stderr.strip()}")
    pending = root / "private/var/db/piano-userland/login-items/pending/501"
    profile = pending.read_text().split() if pending.is_file() else None
    lines.append(f"first-login request for uid 501: {profile}")
    if profile != ["main"]:
        failures.append(f"first-login profile {profile}")
    if seal.returncode or first.returncode or second.returncode or check.returncode:
        failures.append(f"exit codes round5 --live {first.returncode}, r5u5 --live {second.returncode}, "
                        f"--check {check.returncode}, seal {seal.returncode}")
    # Rollback: the Round 5 stage over r5u5 removes the nine plists (no longer in its manifest) and checks clean.
    back = run(old_stage, "--live")
    back_check = run(old_stage, "--check")
    left = [label for label in LABELS if (root / AGENTS.lstrip("/") / f"{label}.plist").exists()]
    lines.append(f"rollback to Round 5: --live {back.returncode}, --check {back_check.returncode}, plists left {left}")
    if back.returncode or back_check.returncode or left:
        failures.append(f"rollback: --live {back.returncode} --check {back_check.returncode} left {left}")
    lines.append("launchctl calls:\n" + (calls.read_text() if calls.exists() else ""))
log.write_text("\n".join(lines) + "\n")
print("FAIL" if failures else "PASS", f"{len(LABELS)} legacy agents", "; ".join(failures))
sys.exit(1 if failures else 0)
