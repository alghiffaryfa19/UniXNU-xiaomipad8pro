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

install -m 0755 ../piano-osk-setup.sh "$out/piano-osk-setup"
install -m 0755 defaults-shim "$out/defaults"
printf '#!/bin/bash\nprintf "%%s\\n" "$*" >> "$PIANO_OSK_ACTIVATE_LOG"\n' > "$out/activateSettings"
cat > "$out/piano-osk-watch" <<'SHIM'
#!/bin/bash
# a piano-osk-watch stand-in: the subcommand into PIANO_OSK_WATCH_LOG, an overridable verdict
printf '%s\n' "$*" >> "$PIANO_OSK_WATCH_LOG"
case "${PIANO_OSK_WATCH_VERDICT:-ok}" in
  ok) [ "$2" = status ] && { echo "uac_dlopen=ok"; echo "loginwindow_features=(virtualKeyboard)"; } || echo "loginwindow_feature=$2 (UANVRAM accepted)"
      exit 0 ;;
  absent) echo "loginwindow_feature=unavailable (UniversalAccessCore or UANVRAM absent on this build)"; exit 69 ;;
esac
SHIM
chmod +x "$out/piano-osk-watch" "$out/activateSettings"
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
grep -q "would: .*virtualKeyboardOnOff -bool 1" "$out/dry"
grep -q "would: .*dwellEnabled -bool 0" "$out/dry"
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
[ "$(wc -l < "$PIANO_OSK_ACTIVATE_LOG" | tr -d ' ')" -eq 2 ]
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

echo "piano-osk host suite: policy, daemon harness, setup dry-run/enable/idempotence/check/disable with the login-window attempt and its degrades passed (0 real writes)"
