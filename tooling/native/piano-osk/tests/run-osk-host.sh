#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The piano-osk host tests: the pure policy, the watcher harness (fake preferences, attach bit and activateSettings)
# and piano-osk-setup.sh against the defaults shim (dry-run, enable, idempotence, check, disable). Nothing here touches
# the real preference domains: the shim's state file and the fake activateSettings live in a mktemp directory.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
xcrun clang -std=c11 "${flags[@]}" osk_policy_host.c -o "$out/osk_policy_host"
"$out/osk_policy_host"
xcrun clang "${flags[@]}" -fobjc-arc osk_daemon_host.m -framework Foundation -framework IOKit -o "$out/osk_daemon_host"
"$out/osk_daemon_host"

install -m 0755 ../piano-osk-setup.sh "$out/piano-osk-setup"
install -m 0755 defaults-shim "$out/defaults"
printf '#!/bin/bash\nprintf "%%s\\n" "$*" >> "$PIANO_OSK_ACTIVATE_LOG"\n' > "$out/activateSettings"
chmod +x "$out/activateSettings"
export PIANO_OSK_DEFAULTS_BIN="$out/defaults"
export PIANO_OSK_ACTIVATE_BIN="$out/activateSettings"
export PIANO_OSK_SHIM_STATE="$out/state"
export PIANO_OSK_SHIM_LOG="$out/log"
export PIANO_OSK_ACTIVATE_LOG="$out/activate.log"
: > "$PIANO_OSK_SHIM_LOG"
: > "$PIANO_OSK_ACTIVATE_LOG"
setup="$out/piano-osk-setup"
writes() { grep -c '^write' "$PIANO_OSK_SHIM_LOG" || true; }
expect_fail() { # a command that must exit nonzero, printing its verdict for the assert
  local out_file=$1
  shift
  if "$@" >"$out_file" 2>&1; then
    echo "FAIL: expected nonzero exit: $*" >&2
    exit 1
  fi
}

# 1. A fresh state: --check exits 1 with verdict=disabled and the keys reported unset.
expect_fail "$out/c1" "$setup" --check
grep -q "verdict=disabled" "$out/c1"
grep -q "virtualKeyboardOnOff=unset" "$out/c1"
[ "$(writes)" -eq 0 ]

# 2. --dry-run --enable prints both writes and the activateSettings line, and changes nothing.
"$setup" --enable --dry-run >"$out/dry"
grep -q "would: .*virtualKeyboardOnOff -bool 1" "$out/dry"
grep -q "would: .*dwellEnabled -bool 0" "$out/dry"
grep -q "would: .*activateSettings -u" "$out/dry"
[ ! -e "$PIANO_OSK_SHIM_STATE" ]
[ "$(writes)" -eq 0 ]

# 3. --enable writes exactly the two keys and applies the change once.
"$setup" --enable >"$out/e1"
grep -q "enabled=1" "$out/e1"
grep -q "virtualKeyboardOnOff=1 (was: unset)" "$out/e1"
[ "$(writes)" -eq 2 ]
[ "$(wc -l < "$PIANO_OSK_ACTIVATE_LOG" | tr -d ' ')" -eq 1 ]

# 4. Idempotent: a second --enable reports both keys already set and writes nothing more.
"$setup" --enable >"$out/e2"
[ "$(grep -c 'already set' "$out/e2")" -eq 2 ]
[ "$(writes)" -eq 2 ]
[ "$(wc -l < "$PIANO_OSK_ACTIVATE_LOG" | tr -d ' ')" -eq 2 ]

# 5. --check now exits 0 with verdict=enabled.
"$setup" --check >"$out/c2"
grep -q "verdict=enabled" "$out/c2"

# 6. --disable flips only virtualKeyboardOnOff; --check is disabled again.
"$setup" --disable >"$out/d2"
grep -q "enabled=0" "$out/d2"
[ "$(writes)" -eq 3 ]
expect_fail "$out/c3" "$setup" --check
grep -q "verdict=disabled" "$out/c3"

# 7. The usage line: an unknown mode is 64.
if "$setup" --bogus >/dev/null 2>&1; then
  echo "FAIL: --bogus must exit 64" >&2
  exit 1
fi
rc=0
"$setup" --bogus >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 64 ]

echo "piano-osk-setup: dry-run, enable, idempotence, check and disable passed against the shim (0 real writes)"
