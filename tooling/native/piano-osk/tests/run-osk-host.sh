#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The piano-osk host tests: the pure policy, the watcher harness (fake preferences, attach bit, HID enumeration and
# activateSettings) and piano-osk-setup.sh against the defaults shim and a piano-osk-watch shim (dry-run, enable, the
# login-window feature attempt and its degrade, idempotence, check, disable). Nothing here touches the real preference
# domains: the shims' state and logs live in a mktemp directory.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
xcrun clang -std=c11 "${flags[@]}" osk_policy_host.c -o "$out/osk_policy_host"
"$out/osk_policy_host"
xcrun clang "${flags[@]}" -fobjc-arc osk_daemon_host.m -framework Foundation -framework IOKit -framework AppKit -o "$out/osk_daemon_host"
"$out/osk_daemon_host"

# Feed the real keyboard decoder's published bit into the watcher's read-only CLI.
kbd=../../../../package/PianoKeyboard
xcrun clang++ -std=c++20 -I "$kbd" "$kbd/tests/keyboard_host.cpp" -o "$out/keyboard_host"
"$out/keyboard_host" --osk-trace > "$out/attach-trace"
observations=0
while read -r link attached decision; do
  for session in aqua loginwindow; do
    "$out/osk_daemon_host" --check "$attached" "$session" > "$out/check"
    grep -qx "session=$session" "$out/check"
    grep -qx "physical=$( [ "$attached" = 1 ] && echo yes || echo no )" "$out/check"
    grep -qx "decision_on_first_edge=$decision" "$out/check"
    observations=$((observations + 1))
  done
done < "$out/attach-trace"
echo "$observations watcher --check observations passed (Aqua and LoginWindow)"

install -m 0755 ../piano-osk-setup.sh "$out/piano-osk-setup"
install -m 0755 defaults-shim "$out/defaults"
printf '#!/bin/bash\nprintf "%%s\\n" "$*" >> "$PIANO_OSK_ACTIVATE_LOG"\n' > "$out/activateSettings"
cat > "$out/piano-osk-watch" <<'SHIM'
#!/bin/bash
# a piano-osk-watch stand-in: the subcommand into PIANO_OSK_WATCH_LOG, an overridable verdict
printf '%s\n' "$*" >> "$PIANO_OSK_WATCH_LOG"
[ "$1" != --run ] || exec "$(dirname "$0")/osk_daemon_host" --run
case "${PIANO_OSK_WATCH_VERDICT:-ok}" in
  ok) [ "$2" = status ] && { echo "uac_dlopen=ok"; echo "loginwindow_features=(virtualKeyboard)"; } || echo "loginwindow_feature=$2 (UANVRAM accepted)"
      exit 0 ;;
  writable)
    if [ "$2" = on ]; then
      touch "$PIANO_OSK_STORE"
    elif [ -f "$PIANO_OSK_STORE" ]; then
      echo "loginwindow_features=(virtualKeyboard)"
    else
      echo "loginwindow_features=()"
    fi ;;
  empty) if [ "$2" = status ]; then echo "loginwindow_features=()"; else echo "loginwindow_feature=on (UANVRAM accepted)"; fi ;;
  broken) exit 70 ;;
  absent) echo "loginwindow_feature=unavailable (UniversalAccessCore or UANVRAM absent on this build)"; exit 69 ;;
esac
SHIM
cat > "$out/launchctl" <<'SHIM'
#!/bin/sh
[ "$1" = managername ] || exit 64
[ "${PIANO_OSK_SHIM_SESSION:-}" != FAIL ] || exit 1
echo "${PIANO_OSK_SHIM_SESSION:-Aqua}"
SHIM
chmod +x "$out/piano-osk-watch" "$out/activateSettings" "$out/launchctl"
export PIANO_OSK_LAUNCHCTL_BIN="$out/launchctl"
export PIANO_OSK_LOGGER_BIN=/bin/echo
export PIANO_OSK_STORE="$out/feature-store"
export PIANO_OSK_DEFAULTS_BIN="$out/defaults"
export PIANO_OSK_ACTIVATE_BIN="$out/activateSettings"
export PIANO_OSK_WATCH_BIN="$out/piano-osk-watch"
export PIANO_OSK_SHIM_STATE="$out/state"
export PIANO_OSK_SHIM_LOG="$out/log"
export PIANO_OSK_ACTIVATE_LOG="$out/activate.log"
export PIANO_OSK_WATCH_LOG="$out/watch.log"
: > "$PIANO_OSK_SHIM_LOG"
: > "$PIANO_OSK_ACTIVATE_LOG"
: > "$PIANO_OSK_WATCH_LOG"
setup="$out/piano-osk-setup"
writes() { grep -c '^write' "$PIANO_OSK_SHIM_LOG" || true; }
watchcalls() { grep -c -- '--loginwindow' "$PIANO_OSK_WATCH_LOG" || true; }
expect_fail() { # a command that must exit nonzero, printing its verdict for the assert
  local out_file=$1
  shift
  if "$@" >"$out_file" 2>&1; then
    echo "FAIL: expected nonzero exit: $*" >&2
    exit 1
  fi
}

# 1. A fresh state: --check exits 1 with verdict=disabled, the keys reported unset, and the login-window feature read.
expect_fail "$out/c1" "$setup" --check
grep -q "verdict=disabled" "$out/c1"
grep -q "virtualKeyboardOnOff=unset" "$out/c1"
grep -q "loginwindow_features=(virtualKeyboard)" "$out/c1"
[ "$(writes)" -eq 0 ]
[ "$(watchcalls)" -eq 1 ]

# 2. --dry-run --enable prints both writes, the activateSettings and the loginwindow lines, and changes nothing.
"$setup" --enable --dry-run >"$out/dry"
grep -q "would: .*virtualKeyboardOnOff -bool true" "$out/dry"
grep -q "would: .*dwellEnabled -bool false" "$out/dry"
grep -q "would: .*activateSettings -u" "$out/dry"
grep -q "would: .*--loginwindow on" "$out/dry"
[ ! -e "$PIANO_OSK_SHIM_STATE" ]
[ "$(writes)" -eq 0 ]
[ "$(watchcalls)" -eq 1 ]

# 3. --enable writes exactly the two keys, applies the change once, and enables the login-window feature.
"$setup" --enable >"$out/e1"
grep -q "enabled=1" "$out/e1"
grep -q "virtualKeyboardOnOff=1 (was: unset)" "$out/e1"
grep -q "loginwindow_feature=on (UANVRAM accepted)" "$out/e1"
[ "$(writes)" -eq 2 ]
[ "$(wc -l < "$PIANO_OSK_ACTIVATE_LOG" | tr -d ' ')" -eq 1 ]
[ "$(watchcalls)" -eq 2 ]

# 4. Idempotent: a second --enable reports both keys already set and writes nothing more (the feature attempt repeats).
"$setup" --enable >"$out/e2"
[ "$(grep -c 'already set' "$out/e2")" -eq 2 ]
[ "$(writes)" -eq 2 ]
[ "$(wc -l < "$PIANO_OSK_ACTIVATE_LOG" | tr -d ' ')" -eq 1 ]
[ "$(watchcalls)" -eq 3 ]

# 5. --check now exits 0 with verdict=enabled.
"$setup" --check >"$out/c2"
grep -q "verdict=enabled" "$out/c2"

# 6. --disable flips only virtualKeyboardOnOff and turns the login-window feature off; --check is disabled again.
"$setup" --disable >"$out/d2"
grep -q "enabled=0" "$out/d2"
grep -q "loginwindow_feature=off (UANVRAM accepted)" "$out/d2"
[ "$(writes)" -eq 3 ]
[ "$(watchcalls)" -eq 5 ]
expect_fail "$out/c3" "$setup" --check
grep -q "verdict=disabled" "$out/c3"

# 7. The watcher's degrade never fails provisioning: an absent UniversalAccessCore only prints the skip line.
export PIANO_OSK_WATCH_VERDICT=absent
"$setup" --enable >"$out/e3"
grep -q "enabled=1" "$out/e3"
grep -q "loginwindow_feature=skipped (see the watcher's status above)" "$out/e3"
[ "$(writes)" -eq 4 ]
unset PIANO_OSK_WATCH_VERDICT

# 8. Without the watcher binary at all the setup still enables, printing where to do it by hand.
export PIANO_OSK_WATCH_BIN="$out/no-such-binary"
"$setup" --enable >"$out/e4"
grep -q "enabled=1" "$out/e4"
grep -q "loginwindow_feature=skipped (.*not executable" "$out/e4"
[ "$(writes)" -eq 4 ]
unset PIANO_OSK_WATCH_BIN

# 9. The usage line: an unknown mode is 64.
if "$setup" --bogus >/dev/null 2>&1; then
  echo "FAIL: --bogus must exit 64" >&2
  exit 1
fi
rc=0
"$setup" --bogus >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 64 ]

export PIANO_OSK_WATCH_BIN="$out/piano-osk-watch"
boot() { /bin/sh ../piano-osk-first-boot.sh; }
pref() { "$out/defaults" read "$1" "$2"; }
seed() { printf '%s %s=%s\n' "$1" "$2" "$3" >> "$PIANO_OSK_SHIM_STATE"; }
activations() { grep -cx -- '-u' "$PIANO_OSK_ACTIVATE_LOG" || true; }
own=com.unixnu.piano
ua=com.apple.universalaccess

for verdict in ok writable empty absent; do
  : > "$PIANO_OSK_SHIM_STATE"
  : > "$PIANO_OSK_WATCH_LOG"
  export PIANO_OSK_WATCH_VERDICT=$verdict
  boot >"$out/first"
  case "$verdict" in
    ok|writable) result=reached; stamp=oskLoginWindowProvisioned ;;
    empty|absent) result=unreachable; stamp=oskLoginWindowUnavailable ;;
  esac
  [ "$(wc -l < "$out/first")" -eq 1 ]
  grep -q "loginwindow_feature=$result" "$out/first"
  [ "$(pref "$own" "$stamp")" = 1 ]
  calls=$(watchcalls)
  before=$(writes)
  boot >"$out/second"
  [ ! -s "$out/second" ] && [ "$calls" -eq "$(watchcalls)" ] && [ "$before" -eq "$(writes)" ] || exit 1
done
echo "First boot: already present, accepted, rejected at readback and unavailable API each logged once; 4 second starts silent"

# A broken helper defers to the next boot. It cannot permanently mark the feature unavailable.
: > "$PIANO_OSK_SHIM_STATE"
PIANO_OSK_WATCH_VERDICT=broken boot >"$out/broken"
grep -q 'deferred until next boot (helper exit 70)' "$out/broken"
[ ! -s "$PIANO_OSK_SHIM_STATE" ]

# Legacy ignores a previous unreachable verdict and returns the original readback failure on each start.
seed "$own" oskLoginWindowUnavailable 1
seed "$own" oskLegacyRestart 1
export PIANO_OSK_WATCH_VERDICT=empty
for attempt in 1 2; do
  rc=0; boot >"$out/legacy-boot" || rc=$?
  [ "$rc" = 1 ]
  grep -q 'UANVRAM accepted' "$out/legacy-boot"
done
unset PIANO_OSK_WATCH_VERDICT

printf '#!/bin/sh\necho pinyin >> "$PIANO_OSK_PINYIN_LOG"\n' > "$out/pinyin"
chmod +x "$out/pinyin"
export PIANO_OSK_PINYIN_BIN="$out/pinyin" PIANO_OSK_PINYIN_LOG="$out/pinyin.log"
export PIANO_OSK_LIVE_LOG="$out/live.log"

# Exercise the staged entry all the way into the native run loop. A cover can
# already be attached on first provisioning, including with an empty stamp.
session_state() {
  : > "$PIANO_OSK_SHIM_STATE"
  : > "$PIANO_OSK_ACTIVATE_LOG"
  : > "$PIANO_OSK_PINYIN_LOG"
  : > "$PIANO_OSK_LIVE_LOG"
  seed "$own" oskFloatingButton 0
  seed "$ua" virtualKeyboardOnOff "$1"
  seed "$ua" dwellEnabled "$2"
}
for cover in 1 -1; do
  export PIANO_OSK_SHIM_COVER=$cover
  want=1; [ "$cover" != 1 ] || want=0
  session_state "$want" 0
  for ((i=0; i<100; i++)); do "$setup" --watch-session > "$out/session"; done
  [ "$(activations)" -eq 0 ]
  # r5u9c: every start pushes the decided state to the live panel once (the pref already matched: no write, no activate)
  [ "$(grep -cx "$want" "$PIANO_OSK_LIVE_LOG")" -eq 100 ] && [ "$(wc -l < "$PIANO_OSK_LIVE_LOG")" -eq 100 ] || exit 1
  [ "$(pref "$own" oskSessionProvisioned)" = 1 ]
  [ "$(grep -cx "$own oskSessionProvisioned=1" "$PIANO_OSK_SHIM_STATE")" = 1 ]
  if [ "$EUID" != 0 ]; then [ "$(wc -l < "$PIANO_OSK_PINYIN_LOG")" -eq 1 ]; fi
  echo "Aqua cover=$cover: 100/100 starts reached event loop, exited 0 on request, 0 activations, 100 live re-applies, 1 session stamp"

  session_state "$((1-want))" 1
  "$setup" --watch-session > "$out/session"
  [ "$(activations)" -eq 1 ] && [ "$(pref "$ua" virtualKeyboardOnOff)" = "$want" ] || exit 1
  [ "$(cat "$PIANO_OSK_LIVE_LOG")" = "$want" ]
  [ "$(pref "$ua" dwellEnabled)" = 0 ] && [ "$(pref "$own" oskSessionProvisioned)" = 1 ] || exit 1
done
session_state 1 0
PIANO_OSK_SHIM_COVER=0 PIANO_OSK_SHIM_EDGES=1 "$setup" --watch-session > "$out/edges"
[ "$(activations)" -eq 2 ]
[ "$(cat "$PIANO_OSK_LIVE_LOG")" = $'1\n0\n1' ]   # r5u9c: the start re-applies the shown panel live, then the edges
echo "Changed first start: 1 activation in each cover state; attach and detach: 1 each; cover driver re-matched in the same loop"

session_state 1 1
"$setup" --watch-session > "$out/dwell"
[ "$(pref "$ua" dwellEnabled)" = 0 ] && [ "$(pref "$own" oskSessionProvisioned)" = 1 ] || exit 1
[ "$(activations)" = 0 ] && [ "$(cat "$PIANO_OSK_LIVE_LOG")" = 1 ] || exit 1

session_state 0 1
before=$(writes)
export PIANO_OSK_SHIM_SESSION=Background
"$setup" --watch-session
"$out/osk_daemon_host" --run
[ "$(writes)" = "$before" ] && [ "$(activations)" = 0 ] && [ ! -s "$PIANO_OSK_PINYIN_LOG" ] || exit 1
echo "Background: wrapper and direct --run exited 0 before provisioning or event loop"

# FIXLIST 63: the LoginWindow instance (normal mode, no feature store) reaches the event loop as the login window:
# no keyboard -> the OSK shows; the cover attached -> it stays hidden. Never the Aqua provisioning stamp, dwell or
# the per-user input method.
export PIANO_OSK_SHIM_SESSION=LoginWindow
for cover in -1 1; do
  for entry in wrapper direct; do
    session_state 0 1
    if [ "$entry" = wrapper ]; then
      PIANO_OSK_SHIM_COVER=$cover "$setup" --watch-session > "$out/lw"
    else
      PIANO_OSK_SHIM_COVER=$cover "$out/osk_daemon_host" --run > "$out/lw"
    fi
    if [ "$cover" = 1 ]; then
      [ "$(activations)" = 0 ] && [ "$(cat "$PIANO_OSK_LIVE_LOG")" = 0 ] && [ "$(pref "$ua" virtualKeyboardOnOff)" = 0 ] || exit 1
    else
      [ "$(activations)" = 1 ] && [ "$(cat "$PIANO_OSK_LIVE_LOG")" = 1 ] && [ "$(pref "$ua" virtualKeyboardOnOff)" = 1 ] || exit 1
    fi
    [ "$(pref "$ua" dwellEnabled)" = 1 ] && ! pref "$own" oskSessionProvisioned && [ ! -s "$PIANO_OSK_PINYIN_LOG" ] || exit 1
  done
done
echo "LoginWindow: wrapper and direct --run reached the event loop; no keyboard -> shown, cover -> hidden (live panel hidden at start); no provisioning"

# An unanswered session query is transient: nonzero (launchd retries), never 0, and nothing is written.
export PIANO_OSK_SHIM_SESSION=FAIL
session_state 0 1
before=$(writes)
rc=0; "$out/osk_daemon_host" --run || rc=$?
[ "$rc" = 69 ] || exit 1
want=69; [ "$EUID" = 0 ] || want=75   # non-root: the wrapper's own query; root: the watcher's
rc=0; "$setup" --watch-session || rc=$?
[ "$rc" = "$want" ] || exit 1
[ "$(writes)" = "$before" ] && [ "$(activations)" = 0 ] || exit 1
unset PIANO_OSK_SHIM_SESSION
echo "Session query failure: direct --run exit 69, wrapper exit 75, nothing written"

# Respect opt-out and a later user change to dwell once the stamp exists.
session_state 0 1
seed "$own" oskAutoToggle 0
"$setup" --watch-session > "$out/optout"
[ "$(activations)" = 0 ] && ! pref "$own" oskSessionProvisioned || exit 1
seed "$own" oskAutoToggle 1
seed "$own" oskSessionProvisioned 1
"$setup" --watch-session > "$out/stamped"
[ "$(activations)" = 1 ] && [ "$(pref "$ua" dwellEnabled)" = 1 ] || exit 1

# Direct session setup with both keys already correct must also record completion.
session_state 1 0
"$setup" --enable --session-prefs > "$out/direct"
[ "$(activations)" = 0 ] && [ "$(pref "$own" oskSessionProvisioned)" = 1 ] || exit 1

# With legacy enabled the original first setup activates even when both keys match,
# then the watcher applies its first observation. A stamped restart repeats that observation.
session_state 1 0
seed "$own" oskLegacyRestart 1
"$setup" --watch-session > "$out/legacy-start"
[ "$(activations)" = 2 ]
"$setup" --watch-session > "$out/legacy-restart"
[ "$(activations)" = 3 ]
echo "Legacy restored: first-boot readback exit 1 twice; unchanged Aqua setup + initial observation activated twice, stamped restart once"

echo "piano-osk host suite passed"
