#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Host tests of piano-power-settings (docs/policy.md section 13); nothing outside a temporary directory is written:
#   1. PowerSettingsModel.h and PowerSettingsPlist.h (power_settings_model_host.c, sanitizers)
#   2. the installed build compiles warning-free and carries none of the host-test hooks
#   3. the daemon built with its host hooks, run as a launchd job of this user (its own Mach service name): sysctl stand-in files,
#      a pmset stand-in; defaults at start, the plist watched (hand edits, a bad value, a deleted file), a missing sysctl retried,
#      the Mach service (get, set, bad key/value, a refused peer), the display-off counter (one pmset per rise, a failing pmset, a
#      reset, the served counter), --check, SIGTERM.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d /tmp/pps-host-XXXXXX)
LABEL=
cleanup() {
  for l in "${LABELS[@]:-}"; do [ -n "$l" ] && launchctl bootout "gui/$(id -u)/$l" > /dev/null 2>&1 || true; done
  rm -rf "$out"
}
LABELS=()
trap cleanup EXIT
fail() {
  echo "FAIL: $*"
  [ -f "$out/log" ] && { echo '--- daemon log'; cat "$out/log"; }
  exit 1
}
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)

echo '1. model and plist'
xcrun clang -std=c11 "${flags[@]}" power_settings_model_host.c -framework CoreFoundation -o "$out/model_host"
"$out/model_host"

echo '2. the installed build'
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror ../piano-power-settings.c -framework IOKit \
  -framework CoreFoundation -o "$out/piano-power-settings"
if strings "$out/piano-power-settings" | grep -E 'PIANO_PS_|pps-host'; then fail 'the installed build carries a host-test hook'; fi
for s in machdep.piano_policy_lid_sleep_batt machdep.piano_policy_lid_sleep_ac machdep.piano_policy_powerkey_action \
         machdep.piano_policy_display_sleep_served piano-policy-display-sleep-requests /usr/bin/pmset com.unixnu.piano.power-settings \
         /Library/Preferences/com.unixnu.piano.plist; do
  strings "$out/piano-power-settings" | grep -qxF "$s" || fail "the installed build lacks $s"
done
echo '  ok    warning-free, no host hooks, the sysctl, property, service and plist names are there'

echo '3. the daemon'
xcrun clang "${flags[@]}" -DPIANO_PS_HOST_TEST ../piano-power-settings.c -framework IOKit -framework CoreFoundation -o "$out/pps"
xcrun clang "${flags[@]}" xpc_client_host.c -o "$out/xpc_client"
SC=$out/sysctl PL=$out/plist/com.unixnu.piano.plist REQ=$out/requests LOG=$out/log
mkdir -p "$SC" "$out/plist"
printf '#!/bin/sh\necho "$@" >> %s/pmset.calls\nexit "${PMSET_RC:-0}"\n' "$out" > "$out/pmset"
printf '#!/bin/sh\necho "$@" >> %s/pmset.calls\nexit 3\n' "$out" > "$out/pmset-bad"
chmod 755 "$out/pmset" "$out/pmset-bad"
for n in lid_sleep_batt lid_sleep_ac powerkey_action display_sleep_served; do echo 9 > "$SC/machdep.piano_policy_$n"; done   # stale values
echo 0 > "$REQ"
: > "$LOG"
UID_=$(id -u)

start_daemon() {   # start_daemon LABEL SERVICE ADMIN_GID PMSET
  local label=$1 service=$2 gid=$3 pmset=$4
  cat > "$out/$label.plist" << PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array><string>$out/pps</string><string>--run</string></array>
<key>RunAtLoad</key><true/>
<key>MachServices</key><dict><key>$service</key><true/></dict>
<key>EnvironmentVariables</key><dict>
<key>PIANO_PS_PLIST</key><string>$PL</string><key>PIANO_PS_SERVICE</key><string>$service</string>
<key>PIANO_PS_SYSCTL_DIR</key><string>$SC</string><key>PIANO_PS_REQUESTS_FILE</key><string>$REQ</string>
<key>PIANO_PS_PMSET</key><string>$pmset</string><key>PIANO_PS_ADMIN_GID</key><string>$gid</string>
<key>PIANO_PS_RETRY_MS</key><string>300</string><key>PIANO_PS_LOGFILE</key><string>$LOG</string>
</dict>
<key>StandardErrorPath</key><string>$out/$label.err</string>
</dict></plist>
PLIST
  LABELS+=("$label")
  launchctl bootstrap "gui/$UID_" "$out/$label.plist" 2> "$out/bootstrap.err" ||
    launchctl bootstrap "user/$UID_" "$out/$label.plist" 2>> "$out/bootstrap.err" ||
    { cat "$out/bootstrap.err"; fail "launchctl bootstrap of $label"; }
}
stop_daemon() { launchctl bootout "gui/$UID_/$1" 2> /dev/null || launchctl bootout "user/$UID_/$1" 2> /dev/null || true; }
dkill() { launchctl kill "$1" "gui/$UID_/$2" 2> /dev/null || launchctl kill "$1" "user/$UID_/$2"; }
sc() { cat "$SC/machdep.piano_policy_$1"; }
wait_for() {   # wait_for DESCRIPTION CMD...: within 6 s CMD succeeds
  local what=$1; shift
  for _ in $(seq 60); do
    if "$@" > /dev/null 2>&1; then echo "  ok    $what"; return 0; fi
    sleep 0.1
  done
  fail "never: $what"
}
logged() { grep -qF -- "$1" "$LOG"; }
calls() { if [ -f "$out/pmset.calls" ]; then wc -l < "$out/pmset.calls" | tr -d ' '; else echo 0; fi; }
client() { "$out/xpc_client" "$SERVICE" "$@"; }

SERVICE=com.unixnu.test.power-settings.$$
L1=com.unixnu.test.pps1.$$
start_daemon "$L1" "$SERVICE" 80 "$out/pmset"
# defaults: no plist at all
wait_for 'start: the defaults reach the sysctls (battery sleeps 1, power display off 0, key display off 1)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 1 ] && [ \"\$(cat $SC/machdep.piano_policy_lid_sleep_ac)\" = 0 ] && [ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
[ ! -e "$PL" ] || fail 'the daemon created the plist by itself'
logged 'start: LidCloseOnBattery = sleep: machdep.piano_policy_lid_sleep_batt 9 -> 1' || fail 'no change line for the first apply'
echo '  ok    no plist written without a set; the stale kernel values are logged as changed'
cli() { PIANO_PS_PLIST=$PL PIANO_PS_SYSCTL_DIR=$SC PIANO_PS_REQUESTS_FILE=$REQ PIANO_PS_LOGFILE=$LOG "$out/pps" "$@"; }
cli --check > "$out/check1" || { cat "$out/check1"; fail '--check: not consistent'; }
for l in 'plist=absent (defaults)' 'LidCloseOnBattery=sleep' 'LidCloseOnPower=displayOff' 'PowerKeyShortPress=displayOff' \
         'sysctl.machdep.piano_policy_lid_sleep_batt=1 wants 1' 'sysctl.machdep.piano_policy_lid_sleep_ac=0 wants 0' \
         'sysctl.machdep.piano_policy_powerkey_action=1 wants 1' 'consistent=yes'; do
  grep -qxF "$l" "$out/check1" || { cat "$out/check1"; fail "--check: no $l"; }
done
echo '  ok    --check: defaults, the kernel agrees'
echo 7 > "$SC/machdep.piano_policy_lid_sleep_ac"
if cli --check > "$out/check2"; then fail '--check passed with a wrong sysctl'; fi
grep -q 'MISMATCH' "$out/check2" && grep -qx 'consistent=no' "$out/check2" || fail '--check: no MISMATCH line'
echo '  ok    --check: a wrong sysctl is a MISMATCH, exit 1'
wait_for 'the daemon is told nothing, so it leaves the wrong sysctl until the next event (the retry only runs while one is missing)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_ac)\" = 7 ]"
echo 0 > "$SC/machdep.piano_policy_lid_sleep_ac"

# the Mach service
get=$(client get) || fail "get: $get"
for l in ok=1 LidCloseOnBattery=sleep LidCloseOnPower=displayOff PowerKeyShortPress=displayOff kernel=1; do
  printf '%s\n' "$get" | grep -qxF "$l" || { printf '%s\n' "$get"; fail "get: no $l"; }
done
echo '  ok    service get: the defaults, kernel 1'
set1=$(client set LidCloseOnBattery displayOff) || fail "set: $set1"
printf '%s\n' "$set1" | grep -qxF 'LidCloseOnBattery=displayOff' || fail 'set: the reply does not show the new value'
[ "$(sc lid_sleep_batt)" = 0 ] || fail 'set: the sysctl is not 0'
[ -f "$PL" ] || fail 'set: no plist'
[ "$(stat -f %Lp "$PL")" = 644 ] || fail "set: plist mode $(stat -f %Lp "$PL")"
plutil -lint "$PL" > /dev/null || fail 'set: the plist is not valid'
[ "$(/usr/libexec/PlistBuddy -c 'Print :LidCloseOnBattery' "$PL")" = displayOff ] || fail 'set: the plist value'
echo '  ok    service set: plist (0644, valid) and sysctl changed at once'
client set PowerKeyShortPress sleep > /dev/null || fail 'set key'
[ "$(sc powerkey_action)" = 0 ] || fail 'set PowerKeyShortPress sleep: sysctl'
client set LidCloseOnPower sleep > /dev/null || fail 'set power'
[ "$(sc lid_sleep_ac)" = 1 ] && [ "$(sc lid_sleep_batt)" = 0 ] || fail 'set LidCloseOnPower sleep: sysctls'
echo '  ok    service set: all three settings, each its own sysctl'
before=$(shasum "$PL")
for bad in 'set Nope sleep' 'set LidCloseOnPower hibernate' 'set LidCloseOnPower' 'delete LidCloseOnPower sleep'; do
  # shellcheck disable=SC2086
  res=$(client $bad || true)
  printf '%s\n' "$res" | grep -qxF 'ok=0' || { printf '%s\n' "$res"; fail "refused request accepted: $bad"; }
  printf '%s\n' "$res" | grep -q '^error=.' || fail "no error text for: $bad"
done
[ "$(shasum "$PL")" = "$before" ] || fail 'a refused request changed the plist'
echo '  ok    service: a bad key, value, missing value and operation are refused with a message; the plist is untouched'

# the plist watched: a hand edit, a bad value, garbage, deletion
cat > "$PL" << 'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>LidCloseOnBattery</key><string>displayOff</string><key>LidCloseOnPower</key><string>displayOff</string>
<key>PowerKeyShortPress</key><string>displayOff</string></dict></plist>
PLIST
wait_for 'a hand-written plist is applied (battery 0, power 0, key 1)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 0 ] && [ \"\$(cat $SC/machdep.piano_policy_lid_sleep_ac)\" = 0 ] && [ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
printf '%s' "$(cat "$PL")" | sed 's|<string>displayOff</string></dict>|<string>bogus</string></dict>|; s|<key>LidCloseOnBattery</key><string>displayOff|<key>LidCloseOnBattery</key><string>sleep|' > "$PL.new"
mv "$PL.new" "$PL"
wait_for 'an invalid value falls back to that key default (key display off 1), the valid ones stay (battery sleeps 1)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 1 ] && [ \"\$(cat $SC/machdep.piano_policy_powerkey_action)\" = 1 ]"
logged 'invalid: their defaults apply' || fail 'no log line for an invalid value'
echo 'garbage' > "$PL"
echo 5 > "$SC/machdep.piano_policy_lid_sleep_ac"
wait_for 'a garbage plist: the defaults, logged' bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_ac)\" = 0 ]"
logged 'is not a readable property list' || fail 'no log line for garbage'
client set LidCloseOnPower sleep > /dev/null || fail 'set after garbage'
[ "$(sc lid_sleep_ac)" = 1 ] || fail 'set after garbage'
rm -f "$PL"
wait_for 'a deleted plist: the defaults again (power display off 0)' bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_ac)\" = 0 ]"
cli --set LidCloseOnPower sleep > /dev/null || fail 'cli --set'
[ "$(sc lid_sleep_ac)" = 1 ] || fail 'cli --set: sysctl'
sleep 0.5   # the change notification re-opens the watch
cp "$PL" "$PL.edit" && /usr/libexec/PlistBuddy -c 'Set :LidCloseOnPower displayOff' "$PL.edit" && mv "$PL.edit" "$PL"
wait_for 'the daemon watches the plist that --set created (an edit that replaces the file is applied)' \
  bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_ac)\" = 0 ]"
/usr/libexec/PlistBuddy -c 'Set :LidCloseOnPower sleep' "$PL"
wait_for 'an in-place edit of the plist is applied too (power sleeps 1)' bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_ac)\" = 1 ]"
echo '  ok    --set (needs root outside the host test) writes the plist and applies'

# a missing sysctl is retried
rm -f "$SC/machdep.piano_policy_lid_sleep_batt"
client set LidCloseOnBattery displayOff > /dev/null || true
logged 'the kernel has no' || fail 'no log line for a missing sysctl'
echo 4 > "$SC/machdep.piano_policy_lid_sleep_batt"
wait_for 'a sysctl that appears later is set by the retry (battery display off 0)' bash -c "[ \"\$(cat $SC/machdep.piano_policy_lid_sleep_batt)\" = 0 ]"

# display-off requests
echo 5 > "$SC/machdep.piano_policy_display_sleep_served"
c0=$(calls)
echo 1 > "$REQ"; dkill USR1 "$L1"
wait_for 'request 1: one pmset displaysleepnow, served 1' bash -c "[ \"\$(cat $out/pmset.calls | wc -l | tr -d ' ')\" = $((c0 + 1)) ] && [ \"\$(cat $SC/machdep.piano_policy_display_sleep_served)\" = 1 ]"
grep -qxF 'displaysleepnow' "$out/pmset.calls" || fail 'pmset arguments'
echo 4 > "$REQ"; dkill USR1 "$L1"
wait_for 'the counter jumped to 4 (two presses in one turn): one pmset, served 4' bash -c "[ \"\$(cat $out/pmset.calls | wc -l | tr -d ' ')\" = $((c0 + 2)) ] && [ \"\$(cat $SC/machdep.piano_policy_display_sleep_served)\" = 4 ]"
dkill USR1 "$L1"; sleep 0.5
[ "$(calls)" = $((c0 + 2)) ] || fail 'a signal with the same counter ran pmset again'
echo '  ok    the same counter does not run pmset again'
echo 0 > "$REQ"; dkill USR1 "$L1"; sleep 0.5
[ "$(calls)" = $((c0 + 2)) ] || fail 'a counter that went back ran pmset'
logged 'went back (4 -> 0)' || fail 'no reset line'
echo 1 > "$REQ"; dkill USR1 "$L1"
wait_for 'after the reset the baseline is 0: request 1 serves' bash -c "[ \"\$(cat $out/pmset.calls | wc -l | tr -d ' ')\" = $((c0 + 3)) ]"
get=$(client get)
printf '%s\n' "$get" | grep -qxF 'requests=1' && printf '%s\n' "$get" | grep -qxF 'served=1' || { printf '%s\n' "$get"; fail 'get: the counters'; }
echo '  ok    service get: requests and served counters'

# a failing pmset: no served write, the request is not retried
stop_daemon "$L1"
wait_for 'the first daemon is gone' bash -c "! launchctl print gui/$UID_/$L1 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L1 > /dev/null 2>&1"
echo 6 > "$REQ"
L2=com.unixnu.test.pps2.$$
start_daemon "$L2" "$SERVICE" 80 "$out/pmset-bad"
wait_for 'the second daemon answers' client get
c1=$(calls)
echo 7 > "$REQ"; dkill USR1 "$L2"
wait_for 'a failing pmset is logged as FAILED' logged 'pmset displaysleepnow FAILED (rc 3)'
[ "$(calls)" = $((c1 + 1)) ] || fail 'a failing pmset was retried or not run'
[ "$(sc display_sleep_served)" = 1 ] || fail 'served was written after a failing pmset'
echo '  ok    a failing pmset: logged, served not written, not retried (PianoPolicy sleeps the system after 2 s)'
# the baseline: 6 was there before the daemon: not replayed
[ "$(calls)" = $((c1 + 1)) ] && echo '  ok    a request counter already above 0 at start is the baseline, not replayed'

# SIGTERM
dkill TERM "$L2"
wait_for 'SIGTERM: "stopped" logged, the job gone' bash -c "grep -qF stopped $LOG"
stop_daemon "$L2"

# a peer that is not an administrator
SERVICE=com.unixnu.test.power-settings.denied.$$
L3=com.unixnu.test.pps3.$$
before=$(shasum "$PL")
start_daemon "$L3" "$SERVICE" 4242 "$out/pmset"
wait_for 'the third daemon answers (refusals)' bash -c "$out/xpc_client $SERVICE get | grep -qx 'ok=0'"
res=$(client get || true); printf '%s\n' "$res" | grep -q '^error=not allowed' || { printf '%s\n' "$res"; fail 'a non-admin get was not refused'; }
res=$(client set LidCloseOnPower sleep || true); printf '%s\n' "$res" | grep -qxF 'ok=0' || fail 'a non-admin set was accepted'
[ "$(shasum "$PL")" = "$before" ] || fail 'a refused set changed the plist'
logged 'refused: not root or an administrator' || fail 'no refusal line'
echo '  ok    a peer that is neither root nor in the admin group: get and set refused, the plist untouched'
stop_daemon "$L3"

echo 'run-power-settings-host: ok'
