"""Host test: piano-osk-setup's set_key against a fake `defaults` that, like macOS, rejects `-bool 1` (usage, exit 255).

The Round 5 script must fail exactly there (the blocker seen on pad1); the r5u6 script must write true/false, pass
--enable/--disable idempotently and reach the watcher from --watch-session.
Usage: test_osk_setup.py OLD_SCRIPT NEW_SCRIPT LOG
"""
import os, subprocess, sys, tempfile
from pathlib import Path

old, new, log = (Path(p).resolve() for p in sys.argv[1:4])
FAKE_DEFAULTS = r'''#!/bin/sh
store=@STORE@; mkdir -p "$store"
case "$1" in
read) [ -f "$store/$2.$3" ] || exit 1; cat "$store/$2.$3"; exit 0 ;;
write) [ "$4" = -bool ] || { echo "fake defaults: only -bool in this test" >&2; exit 2; }
  case "$5" in true|TRUE|yes|YES) printf '1\n' > "$store/$2.$3" ;; false|FALSE|no|NO) printf '0\n' > "$store/$2.$3" ;;
  *) echo "Command line interface to a user's defaults." >&2; echo "Syntax: 'defaults' [-currentHost | -host <hostname>] followed by one of the following:" >&2; exit 255 ;; esac
  echo "write $2 $3 $5" >> @STORE@.log; exit 0 ;;
esac
exit 1
'''
lines, failures = [], []

def env_for(d):
    for name, body in (("defaults", FAKE_DEFAULTS.replace("@STORE@", str(d / "store"))),
                       ("watch", f'#!/bin/sh\necho "watch $*" >> {d}/watch.log\nexit 0\n'),
                       ("launchctl", '#!/bin/sh\n[ "$1" = managername ] && echo Aqua\nexit 0\n'),
                       ("pinyin", "#!/bin/sh\nexit 0\n"), ("activate", "#!/bin/sh\nexit 0\n")):
        (d / name).write_text(body); (d / name).chmod(0o755)
    return {**os.environ, "PIANO_OSK_DEFAULTS_BIN": str(d / "defaults"), "PIANO_OSK_WATCH_BIN": str(d / "watch"),
            "PIANO_OSK_LAUNCHCTL_BIN": str(d / "launchctl"), "PIANO_OSK_PINYIN_BIN": str(d / "pinyin"),
            "PIANO_OSK_ACTIVATE_BIN": str(d / "activate")}

def run(script, args, d, env):
    r = subprocess.run(["/bin/bash", str(script), *args], env=env, capture_output=True, text=True)
    lines.append(f"== {script.name} {' '.join(args)}: exit {r.returncode}\n{r.stdout}{r.stderr}")
    return r

def value(d, domain, key):
    f = d / "store" / f"{domain}.{key}"
    return f.read_text().strip() if f.exists() else None

with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR")) as tmp:
    for label, script in (("round5", old), ("r5u6", new)):
        d = Path(tmp) / label; d.mkdir(); env = env_for(d)
        en = run(script, ["--enable"], d, env)
        ws = run(script, ["--watch-session"], d, env)
        watched = (d / "watch.log").read_text() if (d / "watch.log").exists() else ""
        if label == "round5":
            if not (en.returncode == 255 and ws.returncode == 255 and "watch --run" not in watched):
                failures.append(f"round5 did not reproduce the blocker: enable {en.returncode}, watch-session {ws.returncode}")
            continue
        again = run(script, ["--enable"], d, env)
        ok = (en.returncode == 0 and value(d, "com.apple.universalaccess", "virtualKeyboardOnOff") == "1"
              and value(d, "com.apple.universalaccess", "dwellEnabled") == "0"
              and ws.returncode == 0 and "watch --run" in watched
              and value(d, "com.unixnu.piano", "oskPinyinProvisioned") == "1"
              and again.returncode == 0 and "(already set)" in again.stdout)
        dis = run(script, ["--disable"], d, env)
        ok = ok and dis.returncode == 0 and value(d, "com.apple.universalaccess", "virtualKeyboardOnOff") == "0"
        writes = (d / "store.log").read_text() if (d / "store.log").exists() else ""
        lines.append("writes:\n" + writes)
        if not ok or " 1\n" in writes or " 0\n" in writes:
            failures.append("r5u6 script failed the enable/watch-session/idempotence/disable checks")
log.write_text("\n".join(lines) + "\n")
print("FAIL " + "; ".join(failures) if failures else "PASS round5 reproduces exit 255 before the watcher; r5u6 writes true/false, reaches the watcher, idempotent, disable ok")
sys.exit(1 if failures else 0)
