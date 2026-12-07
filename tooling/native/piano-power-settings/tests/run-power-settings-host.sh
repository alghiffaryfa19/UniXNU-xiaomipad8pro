#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Host tests of piano-power-settings (docs/policy.md section 13); nothing outside a temporary directory is written:
#   1. PowerSettingsModel.h and PowerSettingsPlist.h (power_settings_model_host.c, sanitizers)
#   2. the installed build compiles warning-free and carries none of the host-test hooks
#   3. the daemon built with its host hooks, run as a launchd job of this user (its own Mach service name): sysctl stand-in files,
#      a pmset stand-in; defaults at start, the plist watched (hand edits, a bad value, a deleted file), a missing sysctl retried,
#      the Mach service (get, set, bad key/value, a refused peer), the display-off counter (one pmset per rise, a failing pmset, a
#      reset, the served counter), --check, SIGTERM
#   4. the screen lock (a defaults stand-in): with PowerKeyShortPress=displayOff the console user's askForPassword = 1 and
#      askForPasswordDelay = 0 are written (only where they differ; not before somebody is logged in; again after a failed write;
#      before the display-off request when nobody was there at the last apply); with PowerKeyShortPress=sleep nothing is read or written.
#   5. automatic brightness (a PianoBacklight stand-in file for piano-backlight-auto-requested): "on" against requested 1 writes nothing;
#      "off" is written at once, again after a "boot" (the driver back at 1), waits and retries while the driver has no automatic mode,
#      "on" again restores it; --check and the service show it.
#   6. the charge limit (a PianoPower stand-in file for the PianoCharge state "enabled stop resume revision"): off (the default) writes
#      nothing, even against a boot default with other thresholds; "on" sends the 6-key transaction once (the revision read, the stub
#      stores revision+1 as applied), waits while PianoPower is absent, is brought back by the retry and by a new daemon (a boot);
#      "off" sends enabled=0 once; a diverged kext is a --check MISMATCH.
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
         /Library/Preferences/com.unixnu.piano.plist com.apple.screensaver askForPassword askForPasswordDelay /usr/bin/defaults \
         /bin/launchctl /usr/bin/sudo AppleARMBacklight piano-backlight-auto piano-backlight-auto-requested AutomaticBrightness \
         ChargeLimit PianoPower PianoCharge ChargeLimitEnabled ChargeConfigRevision ChargeTestInhibitSeconds HealthEnabled ConfigRevision \
         machdep.piano_bootflag piano-bootflag-write=1 bootflag-set "reserved for the Windows tile (once-/default-Windows), not offered yet"; do
  strings "$out/piano-power-settings" | grep -qxF "$s" || fail "the installed build lacks $s"
done
echo '  ok    warning-free, no host hooks, the sysctl, property, service, plist and boot-flag names are there'

echo '3. the daemon'
xcrun clang "${flags[@]}" -DPIANO_PS_HOST_TEST ../piano-power-settings.c -framework IOKit -framework CoreFoundation -o "$out/pps"
xcrun clang "${flags[@]}" xpc_client_host.c -o "$out/xpc_client"
SC=$out/sysctl PL=$out/plist/com.unixnu.piano.plist REQ=$out/requests LOG=$out/log
mkdir -p "$SC" "$out/plist"
printf '#!/bin/sh\necho "$@" >> %s/pmset.calls\necho "pmset $@" >> %s/order.log\nexit "${PMSET_RC:-0}"\n' "$out" "$out" > "$out/pmset"
printf '#!/bin/sh\necho "$@" >> %s/pmset.calls\necho "pmset $@" >> %s/order.log\nexit 3\n' "$out" "$out" > "$out/pmset-bad"
# the console user's defaults: UID read|write DOMAIN KEY [-int V]; state = files under defaults/, a file defaults.fail makes writes fail
cat > "$out/defaults-stub" << STUB
#!/bin/sh
O=$out
echo "\$@" >> \$O/defaults.calls
echo "defaults \$@" >> \$O/order.log
[ "\$3" = com.apple.screensaver ] || exit 2
mkdir -p \$O/defaults
case "\$2" in
  read) [ -f \$O/defaults/\$4 ] && { cat \$O/defaults/\$4; exit 0; }; exit 1 ;;
  write) [ -e \$O/defaults.fail ] && exit 1; [ "\$5" = -int ] || exit 2; echo "\$6" > \$O/defaults/\$4; exit 0 ;;
esac
exit 2
STUB
chmod 755 "$out/pmset" "$out/pmset-bad" "$out/defaults-stub"
UIDF=$out/console.uid; echo 0 > "$UIDF"
for n in lid_sleep_batt lid_sleep_ac powerkey_action display_sleep_served; do echo 9 > "$SC/machdep.piano_policy_$n"; done   # stale values
echo 0 > "$REQ"
: > "$LOG"
UID_=$(id -u)

start_daemon() {   # start_daemon LABEL SERVICE ADMIN_GID PMSET [RETRY_MS]
  local label=$1 service=$2 gid=$3 pmset=$4 retry=${5:-300}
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
<key>PIANO_PS_RETRY_MS</key><string>$retry</string><key>PIANO_PS_LOGFILE</key><string>$LOG</string>
<key>PIANO_PS_DEFAULTS</key><string>$out/defaults-stub</string><key>PIANO_PS_CONSOLE_UID_FILE</key><string>$UIDF</string>
${EXTRA_ENV:-}</dict>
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
cli() { PIANO_PS_PLIST=$PL PIANO_PS_SYSCTL_DIR=$SC PIANO_PS_REQUESTS_FILE=$REQ PIANO_PS_LOGFILE=$LOG PIANO_PS_DEFAULTS=$out/defaults-stub PIANO_PS_CONSOLE_UID_FILE=$UIDF "$out/pps" "$@"; }
cli --check > "$out/check1" || { cat "$out/check1"; fail '--check: not consistent'; }
for l in 'plist=absent (defaults)' 'LidCloseOnBattery=sleep' 'LidCloseOnPower=displayOff' 'PowerKeyShortPress=displayOff' 'AutomaticBrightness=on' \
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
for l in ok=1 LidCloseOnBattery=sleep LidCloseOnPower=displayOff PowerKeyShortPress=displayOff AutomaticBrightness=on kernel=1; do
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
for bad in 'set Nope sleep' 'set LidCloseOnPower hibernate' 'set LidCloseOnPower' 'delete LidCloseOnPower sleep' 'set AutomaticBrightness sleep' 'set LidCloseOnPower off'; do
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

# the screen lock ------------------------------------------------------------------------------------------------------------------
echo '4. the screen lock (PowerKeyShortPress=displayOff -> askForPassword 1, askForPasswordDelay 0 for the console user)'
[ ! -e "$out/defaults.calls" ] || fail 'the defaults stand-in was called while nobody was logged in (sections 3)'
logged 'waits for a login' || fail 'no "waits for a login" line in the earlier sections (the key defaults to displayOff, uid 0)'
echo '  ok    sections 3 ran with the key on displayOff and nobody logged in: the setting waited, defaults was never called'
wlines() { if [ -f "$out/defaults.calls" ]; then grep -c ' write ' "$out/defaults.calls" || true; else echo 0; fi; }
dcalls() { if [ -f "$out/defaults.calls" ]; then wc -l < "$out/defaults.calls" | tr -d ' '; else echo 0; fi; }
dval() { cat "$out/defaults/$1" 2> /dev/null || echo none; }
mkdir -p "$out/defaults"
cat > "$PL" << 'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>LidCloseOnBattery</key><string>sleep</string><key>LidCloseOnPower</key><string>displayOff</string>
<key>PowerKeyShortPress</key><string>displayOff</string></dict></plist>
PLIST
echo 0 > "$out/defaults/askForPassword"; echo 300 > "$out/defaults/askForPasswordDelay"   # the factory state: ask off, 5 minutes
: > "$LOG"
L4=com.unixnu.test.pps4.$$
start_daemon "$L4" "$SERVICE.l4" 80 "$out/pmset"
SERVICE=$SERVICE.l4
wait_for 'a daemon that starts with nobody logged in: the setting waits, nothing written' logged 'waits for a login'
[ "$(dcalls)" = 0 ] || fail 'defaults was called with nobody logged in'
echo 501 > "$UIDF"
wait_for 'somebody logs in: the slow retry writes askForPassword 1 and askForPasswordDelay 0' \
  bash -c "[ \"\$(cat $out/defaults/askForPassword)\" = 1 ] && [ \"\$(cat $out/defaults/askForPasswordDelay)\" = 0 ]"
grep -qxF '501 write com.apple.screensaver askForPassword -int 1' "$out/defaults.calls" || { cat "$out/defaults.calls"; fail 'no askForPassword write for uid 501'; }
grep -qxF '501 write com.apple.screensaver askForPasswordDelay -int 0' "$out/defaults.calls" || fail 'no askForPasswordDelay write for uid 501'
grep -qxF '501 read com.apple.screensaver askForPassword' "$out/defaults.calls" || fail 'the value was not read first'
wait_for 'the daemon logs the old and new values' logged 'askForPassword 0 -> 1, askForPasswordDelay 300 -> 0'
[ "$(wlines)" = 2 ] || fail "writes: $(wlines)"
echo '  ok    both written for uid 501 (read first), logged old -> new'
sleep 0.8
[ "$(wlines)" = 2 ] || fail 'the retry kept writing after the setting was in place'
w0=$(wlines)
client set LidCloseOnPower sleep > /dev/null || fail 'set'
client set LidCloseOnPower displayOff > /dev/null || fail 'set'
sleep 0.5
[ "$(wlines)" = "$w0" ] || fail 'a plist apply wrote values that were already right'
echo '  ok    already in place: reads only, no further write (idempotent)'
echo 0 > "$out/defaults/askForPassword"   # the user turned it off in System Settings
client set LidCloseOnBattery displayOff > /dev/null || fail 'set'
wait_for 'applied again with the key on displayOff: askForPassword back to 1 (delay untouched: 1 write more)' \
  bash -c "[ \"\$(cat $out/defaults/askForPassword)\" = 1 ] && [ \"\$(grep -c ' write ' $out/defaults.calls)\" = $((w0 + 1)) ]"
cli --check > "$out/check4" || { cat "$out/check4"; fail '--check (lock)'; }
for l in screen_lock_wanted=yes console_uid=501 screen_lock.askForPassword=1 screen_lock.askForPasswordDelay=0; do
  grep -qxF "$l" "$out/check4" || { cat "$out/check4"; fail "--check: no $l"; }
done
echo '  ok    --check shows the wish, the console uid and both values'
# the key set to sleep: nothing of the lock setting is read or written, and the retry is gone
client set PowerKeyShortPress sleep > /dev/null || fail 'set key sleep'
echo 0 > "$out/defaults/askForPassword"; echo 300 > "$out/defaults/askForPasswordDelay"
d0=$(dcalls)
client set LidCloseOnPower sleep > /dev/null || fail 'set'
echo 0 > "$UIDF"; sleep 0.8; echo 501 > "$UIDF"; sleep 0.8
[ "$(dcalls)" = "$d0" ] || { tail -5 "$out/defaults.calls"; fail 'defaults was called with PowerKeyShortPress=sleep'; }
[ "$(dval askForPassword)" = 0 ] && [ "$(dval askForPasswordDelay)" = 300 ] || fail 'the lock setting changed with PowerKeyShortPress=sleep'
cli --check > "$out/check5" || true
grep -qxF 'screen_lock_wanted=no' "$out/check5" && ! grep -q '^screen_lock\.' "$out/check5" || { cat "$out/check5"; fail '--check read the lock values with the key on sleep'; }
echo '  ok    PowerKeyShortPress=sleep: the user'"'"'s setting is left alone (no read, no write, no timer) however often the plist is applied'
client set PowerKeyShortPress displayOff > /dev/null || fail 'set key displayOff'
wait_for 'the key back on displayOff: written again (ask 1, delay 0)' \
  bash -c "[ \"\$(cat $out/defaults/askForPassword)\" = 1 ] && [ \"\$(cat $out/defaults/askForPasswordDelay)\" = 0 ]"
# a failing write is logged and retried
touch "$out/defaults.fail"; echo 0 > "$out/defaults/askForPassword"
client set LidCloseOnPower displayOff > /dev/null || fail 'set'
wait_for 'a failing defaults write is logged' logged 'the write FAILED'
rm -f "$out/defaults.fail"
wait_for 'and retried by the slow timer until it works' bash -c "[ \"\$(cat $out/defaults/askForPassword)\" = 1 ]"
echo '  ok    a failing write: logged, retried, then in place'
stop_daemon "$L4"
wait_for 'the lock daemon is gone' bash -c "! launchctl print gui/$UID_/$L4 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L4 > /dev/null 2>&1"
# the display-off request with nobody there at the last apply: the setting goes in BEFORE pmset (retry 60 s: only the request can do it)
echo 0 > "$UIDF"; echo 0 > "$out/defaults/askForPassword"; echo 300 > "$out/defaults/askForPasswordDelay"
: > "$LOG"; : > "$out/order.log"
L5=com.unixnu.test.pps5.$$
start_daemon "$L5" "$SERVICE.l5" 80 "$out/pmset" 60000
wait_for 'the L5 daemon waits for a login' logged 'waits for a login'
base=$(cat "$REQ"); echo 501 > "$UIDF"; echo $((base + 1)) > "$REQ"; dkill USR1 "$L5"
wait_for 'a display-off request with the setting pending: lock written, then pmset' \
  bash -c "[ \"\$(cat $out/defaults/askForPassword)\" = 1 ] && [ \"\$(cat $out/defaults/askForPasswordDelay)\" = 0 ] && grep -q '^pmset ' $out/order.log"
grep -n . "$out/order.log" > "$out/order.num"
lastw=$(grep ' write ' "$out/order.num" | tail -1 | cut -d: -f1); pm=$(grep '^[0-9]*:pmset' "$out/order.num" | head -1 | cut -d: -f1)
[ -n "$lastw" ] && [ -n "$pm" ] && [ "$lastw" -lt "$pm" ] || { cat "$out/order.log"; fail 'the pmset call came before the lock setting was written'; }
echo '  ok    the request path: both values written before pmset displaysleepnow ran'
stop_daemon "$L5"
wait_for 'the L5 daemon is gone' bash -c "! launchctl print gui/$UID_/$L5 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L5 > /dev/null 2>&1"

# automatic brightness ------------------------------------------------------------------------------------------------------------
echo '5. automatic brightness (AutomaticBrightness on|off -> PianoBacklight piano-backlight-auto, only where it differs)'
BL=$out/backlight; BLC=$BL.calls
blcalls() { if [ -f "$BLC" ]; then wc -l < "$BLC" | tr -d ' '; else echo 0; fi; }
rm -f "$PL"; echo 1 > "$BL"; : > "$LOG"; echo 0 > "$UIDF"
EXTRA_ENV="<key>PIANO_PS_BACKLIGHT_FILE</key><string>$BL</string>"
L6=com.unixnu.test.pps6.$$
start_daemon "$L6" "$SERVICE.l6" 80 "$out/pmset"
SERVICE=$SERVICE.l6
wait_for 'the L6 daemon answers' client get
sleep 0.5
[ "$(blcalls)" = 0 ] && [ "$(cat "$BL")" = 1 ] || fail 'the default (on) against requested 1 wrote piano-backlight-auto'
get=$(client get)
printf '%s\n' "$get" | grep -qxF 'AutomaticBrightness=on' || { printf '%s\n' "$get"; fail 'get: AutomaticBrightness=on'; }
echo '  ok    no plist, the driver in automatic mode: nothing written (the daily default costs no write)'
client set AutomaticBrightness off > "$out/set6" || { cat "$out/set6"; fail 'set AutomaticBrightness off'; }
grep -qxF 'AutomaticBrightness=off' "$out/set6" || fail 'set: the reply does not show off'
[ "$(cat "$BL")" = 0 ] && [ "$(blcalls)" = 1 ] && grep -qxF 'piano-backlight-auto=0' "$BLC" || fail 'off: piano-backlight-auto=0 not written once'
[ "$(/usr/libexec/PlistBuddy -c 'Print :AutomaticBrightness' "$PL")" = off ] || fail 'off: the plist value'
logged 'set: AutomaticBrightness = off: piano-backlight-auto-requested 1 -> 0' || fail 'no change line for off'
for k in LidCloseOnBattery LidCloseOnPower PowerKeyShortPress; do /usr/libexec/PlistBuddy -c "Print :$k" "$PL" > /dev/null || fail "the plist lost $k"; done
echo '  ok    set off: the plist (all four keys), piano-backlight-auto=0 once, logged old -> new'
client set LidCloseOnPower sleep > /dev/null || fail 'set'
sleep 0.5
[ "$(blcalls)" = 1 ] || fail 'another setting rewrote piano-backlight-auto although the driver already agreed'
echo '  ok    other settings applied: the driver already manual, no second write'
PIANO_PS_BACKLIGHT_FILE=$BL cli --check > "$out/check6" || { cat "$out/check6"; fail '--check (backlight agrees)'; }
grep -qxF 'backlight.piano-backlight-auto-requested=0 wants 0' "$out/check6" || { cat "$out/check6"; fail '--check: no backlight line'; }
echo 1 > "$BL"   # the driver's automatic mode came back (the next boot; or piano-brightness-control --auto 1)
if PIANO_PS_BACKLIGHT_FILE=$BL cli --check > "$out/check7"; then fail '--check passed with the driver in automatic mode and the choice off'; fi
grep -qxF 'backlight.piano-backlight-auto-requested=1 wants 0 MISMATCH' "$out/check7" || { cat "$out/check7"; fail '--check: no backlight MISMATCH'; }
echo '  ok    --check: the driver state against the choice, a MISMATCH exits 1'
stop_daemon "$L6"
wait_for 'the L6 daemon is gone' bash -c "! launchctl print gui/$UID_/$L6 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L6 > /dev/null 2>&1"
: > "$LOG"
L7=com.unixnu.test.pps7.$$
start_daemon "$L7" "$SERVICE.l7" 80 "$out/pmset"
SERVICE=$SERVICE.l7
wait_for 'a new boot (driver requested 1, plist off): the daemon writes off at start' bash -c "[ \"\$(cat $BL)\" = 0 ]"
logged 'start: AutomaticBrightness = off: piano-backlight-auto-requested 1 -> 0' || fail 'no start line for off'
client set AutomaticBrightness on > /dev/null || fail 'set on'
[ "$(cat "$BL")" = 1 ] && [ "$(tail -1 "$BLC")" = 'piano-backlight-auto=1' ] || fail 'on: piano-backlight-auto=1 not written'
echo '  ok    off is brought back after a boot; on writes piano-backlight-auto=1'
client set AutomaticBrightness off > /dev/null || fail 'set off'
rm -f "$BL"; : > "$LOG"   # a boot whose PianoBacklight has no automatic mode (or is not there yet)
client set LidCloseOnBattery displayOff > /dev/null || fail 'set'
wait_for 'off without automatic mode: logged, waits' logged 'PianoBacklight has no automatic mode'
n=$(blcalls)
echo 1 > "$BL"
wait_for 'the driver appears with automatic mode: the slow retry writes off' bash -c "[ \"\$(cat $BL)\" = 0 ]"
[ "$(blcalls)" = $((n + 1)) ] || fail 'the retry wrote more than once'
sleep 1
[ "$(blcalls)" = $((n + 1)) ] || fail 'the retry kept writing after the driver agreed'
echo '  ok    without automatic mode "off" waits; once the driver is there the retry writes it once and stops'
client set AutomaticBrightness on > /dev/null || fail 'set on (restore)'
rm -f "$BL"; n=$(blcalls)
client set LidCloseOnBattery sleep > /dev/null || fail 'set'
sleep 0.5
[ "$(blcalls)" = "$n" ] && ! [ -e "$BL" ] || fail '"on" without automatic mode wrote something'
echo '  ok    "on" without automatic mode: nothing to do, no retry, no write'
stop_daemon "$L7"

# the OS switch's boot flag ---------------------------------------------------------------------------------------------------------
echo "6. the OS switch's boot flag (machdep.piano_bootflag: the root-only read, the kext's piano-bootflag-write gate, the 1..8 / 9-10 whitelist)"
BLF=$SC/machdep.piano_bootflag            # the raw byte the daemon reads and writes (the host stand-in for the SDAM byte)
BWR=$SC/piano-bootflag-write              # the piano-bootflag-write boot argument as the kext holds it (1 = writes allowed)
bval() { cat "$BLF" 2> /dev/null || echo absent; }
rm -f "$BLF" "$BWR"; : > "$LOG"
L8=com.unixnu.test.pps8.$$
start_daemon "$L8" "$SERVICE.bf" 80 "$out/pmset"
SERVICE=$SERVICE.bf
wait_for 'the boot-flag daemon answers' client get
# the flag sysctl is absent (PianoDwc3 not loaded): the read is -1, a write says it could not be read
get=$(client bootflag) || true
printf '%s\n' "$get" | grep -qxF 'bootflag=-1' || { printf '%s\n' "$get"; fail 'bootflag: absent byte is not -1'; }
printf '%s\n' "$(client get)" | grep -qxF 'bootflag=-1' || fail 'get: the boot flag is not reported'
res=$(client bootflag-set 1 || true)
printf '%s\n' "$res" | grep -qxF 'ok=0' && printf '%s\n' "$res" | grep -qF 'could not be read' || { printf '%s\n' "$res"; fail 'write with the flag absent is not READ_FAILED'; }
printf '%s\n' "$res" | grep -qxF 'bfstatus=6' || fail 'READ_FAILED status'
echo '  ok    the flag sysctl absent: the read is -1, a write reports the flag could not be read (PianoDwc3 absent)'
# the byte is ours, writes allowed: the read reports it, a valid request reaches it (the host writes the request number as the byte)
echo 0 > "$BLF"; echo 1 > "$BWR"
get=$(client bootflag) || fail 'read the byte'
printf '%s\n' "$get" | grep -qxF 'bootflag=0' || fail 'read: default macOS (0x00) not reported'
echo 0 > "$BLF"; res=$(client bootflag-set 2) || { printf '%s\n' "$res"; fail 'once-macos refused'; }
printf '%s\n' "$res" | grep -qxF 'ok=1' && printf '%s\n' "$res" | grep -qxF 'bfstatus=0' || { printf '%s\n' "$res"; fail 'once-macos: not ok'; }
[ "$(bval)" = 2 ] || fail 'once-macos: the request did not reach the byte'; logged 'bootflag request 2 from uid' || fail 'no log line for the write'
echo 0 > "$BLF"; client bootflag-set 7 > /dev/null || fail 'once-ubuntu refused'
[ "$(bval)" = 7 ] || fail 'once-ubuntu: the byte'; echo 0 > "$BLF"; client bootflag-set 4 > /dev/null || fail 'default-android refused'
[ "$(bval)" = 4 ] || fail 'default-android: the byte'; echo 0 > "$BLF"; client bootflag-set 8 > /dev/null || fail 'default-ubuntu refused'
[ "$(bval)" = 8 ] || fail 'default-ubuntu: the byte'; echo 0 > "$BLF"; client bootflag-set 3 > /dev/null || fail 'once-clear refused'
[ "$(bval)" = 3 ] || fail 'once-clear: the byte'; echo 0 > "$BLF"; client bootflag-set 6 > /dev/null || fail 'reset refused'
[ "$(bval)" = 6 ] || fail 'reset: the byte'
echo '  ok    the byte is ours and piano-bootflag-write=1: every request 1..8 reaches it (once, clear, default, reset)'
# 9/10 reserved with the reserved note, the byte untouched; anything outside 1..10 refused
before=$(cat "$BLF")
for r in 9 10; do
  res=$(client bootflag-set $r || true)
  printf '%s\n' "$res" | grep -qxF 'ok=0' && printf '%s\n' "$res" | grep -qF 'reserved for the Windows tile' || { printf '%s\n' "$res"; fail "$r: not the reserved note"; }
  printf '%s\n' "$res" | grep -qxF 'bfstatus=1' || fail "$r: not the RESERVED status"
done
[ "$(cat "$BLF")" = "$before" ] || fail 'a reserved request changed the byte'
logged 'reserved for the Windows tile' || fail 'no log line for a reserved request'
echo '  ok    9 and 10 (once-/default-Windows) refused with the reserved note, the byte untouched'
before=$(cat "$BLF")
for bad in 'bootflag-set' 'bootflag-set junk' 'bootflag-set 0' 'bootflag-set 11' 'bootflag-set -1' 'bootflag-set 1x'; do
  # shellcheck disable=SC2086
  res=$(client $bad || true)
  printf '%s\n' "$res" | grep -qxF 'ok=0' || { printf '%s\n' "$res"; fail "accepted: $bad"; }
  printf '%s\n' "$res" | grep -q '^error=.' || fail "no error text: $bad"
done
[ "$(cat "$BLF")" = "$before" ] || fail 'a refused request changed the byte'
echo '  ok    no request, a non-number, 0, 11, -1 and a trailing-junk number all refused; the byte untouched'
# the kext refuses every write when piano-bootflag-write=1 is not set: the exact hint
echo 0 > "$BLF"; echo 0 > "$BWR"
res=$(client bootflag-set 1 || true)
printf '%s\n' "$res" | grep -qxF 'ok=0' && printf '%s\n' "$res" | grep -qF 'piano-bootflag-write=1' || { printf '%s\n' "$res"; fail 'write-disabled hint missing'; }
printf '%s\n' "$res" | grep -qxF 'bfstatus=3' || fail 'not the WRITE_REFUSED status'
[ "$(bval)" = 0 ] || fail 'write-disabled: the byte changed'
rm -f "$BWR"
res=$(client bootflag-set 4 || true); printf '%s\n' "$res" | grep -qF 'piano-bootflag-write=1' || fail 'the hint is missing when the boot argument is absent'
echo '  ok    piano-bootflag-write=0 (or absent): the write refused with the exact piano-bootflag-write=1 hint, the byte untouched'
# a byte another writer owns: not ours to change
printf '85\n' > "$BLF"   # 0x55: neither the v2 0xE0 nor the v1 0xA0 family, and not the 0x00 baseline
echo 1 > "$BWR"
res=$(client bootflag-set 1 || true)
printf '%s\n' "$res" | grep -qxF 'ok=0' && printf '%s\n' "$res" | grep -qF 'another writer owns the boot flag' || { printf '%s\n' "$res"; fail 'foreign byte not refused'; }
printf '%s\n' "$res" | grep -qxF 'bfstatus=4' || fail 'not the FOREIGN status'
printf '%s\n' "$(client bootflag)" | grep -qxF 'bootflag=85' || fail 'the foreign byte is not reported'
echo '  ok    a byte another writer owns (0x55): FOREIGN, the byte is not ours to change (reported as 85)'
stop_daemon "$L8"
# a peer that is neither root nor an administrator cannot read or write the boot flag
SERVICE=com.unixnu.test.power-settings.bfdenied.$$
L9=com.unixnu.test.pps9.$$
echo 0 > "$BLF"; echo 1 > "$BWR"
start_daemon "$L9" "$SERVICE" 4242 "$out/pmset"
res=$(client bootflag || true); printf '%s\n' "$res" | grep -q '^error=not allowed' || { printf '%s\n' "$res"; fail 'a non-admin boot-flag read was not refused'; }
res=$(client bootflag-set 1 || true); printf '%s\n' "$res" | grep -qxF 'ok=0' && printf '%s\n' "$res" | grep -q '^error=not allowed' || fail 'a non-admin boot-flag write was accepted'
[ "$(bval)" = 0 ] || fail 'a refused boot-flag write changed the byte'
stop_daemon "$L9"
echo '  ok    a peer that is neither root nor admin: the boot-flag read and write both refused, the byte untouched'

# the charge limit -------------------------------------------------------------------------------------------------------------------
echo '7. the charge limit (ChargeLimit on|off -> PianoPower'"'"'s 6-key setProperties transaction, only where the published state differs)'
CH=$out/charge; CHC=$CH.calls
chcalls() { if [ -f "$CHC" ]; then wc -l < "$CHC" | tr -d ' '; else echo 0; fi; }
rm -f "$CH" "$CHC" "$PL"; : > "$LOG"
EXTRA_ENV="<key>PIANO_PS_CHARGE_FILE</key><string>$CH</string>"
L10=com.unixnu.test.pps10.$$
start_daemon "$L10" "$SERVICE.cl" 80 "$out/pmset"
SERVICE=$SERVICE.cl
wait_for 'the charge-limit daemon answers' client get
sleep 0.5
[ "$(chcalls)" = 0 ] && ! [ -e "$CH" ] || fail 'the default (off) without PianoPower wrote a transaction'
printf '%s\n' "$(client get)" | grep -qxF 'ChargeLimit=off' || fail 'get: ChargeLimit is not off'
PIANO_PS_CHARGE_FILE=$CH cli --check > "$out/check8" || { cat "$out/check8"; fail '--check: off without PianoPower must be consistent'; }
grep -qxF 'chargelimit.PianoCharge=absent wants off' "$out/check8" || { cat "$out/check8"; fail '--check: no chargelimit line'; }
echo '  ok    the default off without PianoPower: nothing written, no retry, --check consistent'
client set ChargeLimit on > "$out/set10" || { cat "$out/set10"; fail 'set ChargeLimit on'; }
grep -qxF 'ChargeLimit=on' "$out/set10" || fail 'set: the reply does not show on'
wait_for 'on without PianoPower: logged, waits' logged 'ChargeLimit = on, but PianoPower has no PianoCharge state yet'
n=$(chcalls)
printf '0 80 75 3\n' > "$CH"   # PianoPower appears (the kext's boot default: limit off, rev 3)
wait_for 'PianoPower appears: the retry sends the transaction once (rev 3, the stub stores revision+1)' \
  bash -c "[ \"\$(cat $CH)\" = '1 80 75 4' ]"
[ "$(chcalls)" = $((n + 1)) ] && grep -qxF 'enabled=1 stop=80 resume=75 mode=0 inhibit=0 rev=3' "$CHC" || { cat "$CHC"; fail 'the on transaction'; }
[ "$(/usr/libexec/PlistBuddy -c 'Print :ChargeLimit' "$PL")" = on ] || fail 'on: the plist value'
logged 'retry: ChargeLimit = on: PianoCharge enabled 0 -> 1 (stop 80, resume 75, rev 3)' || fail 'no change line for on'
sleep 0.6
[ "$(chcalls)" = $((n + 1)) ] || fail 'the retry kept writing after PianoPower agreed'
client set LidCloseOnBattery displayOff > /dev/null || fail 'set another key'
sleep 0.5
[ "$(chcalls)" = $((n + 1)) ] || fail 'another setting re-sent the charge transaction although PianoPower agreed'
echo '  ok    on: one transaction (enabled=1 stop=80 resume=75 mode=0 inhibit=0), idempotent afterwards'
client set ChargeLimit off > /dev/null || fail 'set ChargeLimit off'
wait_for 'off: the enabled=0 transaction once' bash -c "[ \"\$(cat $CH)\" = '0 80 75 5' ]"
[ "$(chcalls)" = $((n + 2)) ] && grep -qxF 'enabled=0 stop=80 resume=75 mode=0 inhibit=0 rev=4' "$CHC" || { cat "$CHC"; fail 'the off transaction'; }
echo '  ok    off: enabled=0 with the same full configuration (the thresholds stay usable), revision bumped'
# a kext boot default with other thresholds still matches off: no transaction for it
printf '0 55 50 6\n' > "$CH"; n=$(chcalls); sleep 0.6
[ "$(chcalls)" = "$n" ] || fail 'a boot default with other thresholds cost a transaction for off'
PIANO_PS_CHARGE_FILE=$CH cli --check > "$out/check9" || { cat "$out/check9"; fail '--check: off against a foreign boot default'; }
grep -qxF 'chargelimit.PianoCharge=enabled=0 stop=55 resume=50 rev=6 wants off' "$out/check9" || { cat "$out/check9"; fail '--check: the chargelimit state line'; }
echo '  ok    off matches enabled=0 whatever the thresholds are (a boot default never costs a transaction)'
# the kext loses the limit (a PianoPower reload or reboot) while the choice is on: --check says MISMATCH, a new daemon re-applies
client set ChargeLimit on > /dev/null || fail 'set on again'
# the live daemon debounces the set (its apply lands about 300 ms later): let it settle against the
# foreign boot default first, then it is quiet (PianoPower agreed), so nothing rewrites the file while
# --check runs. Without this the daemon's own transaction (the revision bump) can land after the
# overwrite below and --check sees the state it already applied: a race, not a --check bug.
wait_for 'the on choice is re-applied against the boot default rev 6' \
  bash -c "[ \"\$(cat $CH)\" = '1 80 75 7' ]"
sleep 0.6
printf '0 80 75 9\n' > "$CH"   # the kext back at its boot default, rev 9
if PIANO_PS_CHARGE_FILE=$CH cli --check > "$out/check10"; then fail '--check passed with the kext off and the choice on'; fi
grep -qxF 'chargelimit.PianoCharge=enabled=0 stop=80 resume=75 rev=9 wants on MISMATCH' "$out/check10" || { cat "$out/check10"; fail '--check: no charge MISMATCH'; }
stop_daemon "$L10"
wait_for 'the L10 daemon is gone' bash -c "! launchctl print gui/$UID_/$L10 > /dev/null 2>&1 && ! launchctl print user/$UID_/$L10 > /dev/null 2>&1"
: > "$LOG"; n=$(chcalls)
L11=com.unixnu.test.pps11.$$
start_daemon "$L11" "$SERVICE.cl2" 80 "$out/pmset"
SERVICE=$SERVICE.cl2
wait_for 'a new daemon (a boot): the start apply sends the transaction against rev 9' bash -c "[ \"\$(cat $CH)\" = '1 80 75 10' ]"
[ "$(chcalls)" = $((n + 1)) ] && grep -qxF 'enabled=1 stop=80 resume=75 mode=0 inhibit=0 rev=9' "$CHC" || { cat "$CHC"; fail 'the boot transaction'; }
logged 'start: ChargeLimit = on: PianoCharge enabled 0 -> 1 (stop 80, resume 75, rev 9)' || fail 'no start line'
sleep 0.6
[ "$(chcalls)" = $((n + 1)) ] || fail 'the new daemon kept writing after PianoPower agreed'
echo '  ok    a boot with the kext back at its default: the choice is applied once at start, then quiet'
stop_daemon "$L11"

echo 'run-power-settings-host: ok'
