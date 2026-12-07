#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run on the Mac. BT_SESSION_SSH must implement the harness tsudo --raw 'command' interface.
set -euo pipefail
umask 077
export LC_ALL=C

usage() {
    cat <<'EOF'
usage: bt-session-capture.sh preflight RESULTS_DIR [--wait-seconds N]
       bt-session-capture.sh start RESULTS_PARENT
       bt-session-capture.sh mark RUN LABEL [NOTE]
       bt-session-capture.sh sample RUN LABEL
       bt-session-capture.sh finish RUN
Set BT_SESSION_SSH and REDACT_WIFI to override the host harness paths.
Preflight waits up to 90 seconds by default. Use 0 to take a snapshot without polling.
EOF
}

die() { echo "bt-session-capture: $*" >&2; exit 1; }
[[ ${1:-} != --help ]] || { usage; exit 0; }
case "${1:-}:$#" in
    preflight:2|start:2|mark:3|mark:4|sample:3|finish:2) ;;
    preflight:4)
        [[ $3 == --wait-seconds && $4 =~ ^[0-9]{1,9}$ ]] || { usage >&2; exit 2; }
        ;;
    *) usage >&2; exit 2 ;;
esac

ssh_helper=${BT_SESSION_SSH:-$HOME/piano-harness/bin/tsudo}
redactor=${REDACT_WIFI:-$HOME/piano-harness/bin/redact-wifi.py}
[[ -x $ssh_helper ]] || die "missing executable SSH helper: $ssh_helper"
[[ -r $redactor ]] || die "missing Wi-Fi redactor: $redactor"
python3 "$redactor" </dev/null >/dev/null || die "Wi-Fi redactor failed"

remote() {
    # Bound the whole SSH process tree, including a stalled relay or a child retaining the pipe.
    python3 -c '
import os, signal, subprocess, sys
child = subprocess.Popen(sys.argv[2:], stdin=subprocess.DEVNULL, start_new_session=True)
try:
    sys.exit(child.wait(timeout=int(sys.argv[1])))
except subprocess.TimeoutExpired:
    print("SSH capture timed out", file=sys.stderr)
    os.killpg(child.pid, signal.SIGKILL)
    child.wait()
    sys.exit(124)
except KeyboardInterrupt:
    os.killpg(child.pid, signal.SIGKILL)
    child.wait()
    sys.exit(130)
' "$1" "$ssh_helper" --raw "$2"
}

redact() {
    # IORegistry represents some addresses as OSData; the harness helper handles textual addresses.
    sed -E '/"(local-mac-address|mac-address-bluetooth0|ControllerAddress|DeviceAddress|BD_ADDR)"[[:space:]]*=/s/= .*/= <redacted>/' |
        python3 "$redactor"
}

preflight_reads=$(cat <<'REMOTE'
export LC_ALL=C
set +e
piano_status() {
    /usr/sbin/ioreg -r -c PianoBluetooth -d 1 -l -w0 |
        /usr/bin/grep -E 'piano-bt-(state|host-ready|h4-le-masks|radio-le-rssi)'
}
launchd_status() {
    # launchctl indents the job fields with one tab and nested fields with more.
    /bin/launchctl print "system/$1" |
        /usr/bin/awk '/^system\/[^ ]+ = \{$/ || /^\t(state|pid|program|last exit code) = /'
}
REMOTE
)

preflight_snapshot=$(cat <<'REMOTE'
printf '%s\n' '@@ sw_vers'
/usr/bin/sw_vers
printf '%s\n' '@@ boot'
/usr/sbin/sysctl kern.bootsessionuuid
printf '%s\n' '@@ bootargs'
/usr/sbin/sysctl -n kern.piano_bootargs | /usr/bin/tr ' ' '\n' |
    /usr/bin/grep -E '^piano-(bt(=|-)|usb-net=|wifi(=|-ps=))'
printf '%s\n' '@@ sysctl'
/usr/sbin/sysctl machdep.piano_bt_boot machdep.piano_bt_firmware machdep.piano_bt_lemask machdep.piano_bt_lerdy
printf '%s\n' '@@ dev'
/bin/ls -l /dev/cu.BLTH
printf '%s\n' '@@ pianobt'
piano_status
printf '%s\n' '@@ hci'
/usr/sbin/ioreg -r -c IOBluetoothHCIController -d 1 -w0
printf '%s\n' '@@ service'
/usr/sbin/ioreg -r -n bluetooth -d 1 -l -w0
printf '%s\n' '@@ adt'
/usr/sbin/ioreg -p IODeviceTree -r -n bluetooth -d 1 -l -w0 |
    /usr/bin/grep -E 'transport-(encoding|speed)'
printf '%s\n' '@@ runtime'
(
    cd /private/var/piano/bluetooth-path1 &&
    /usr/bin/shasum -a 256 -c runtime.sha256 &&
    /usr/bin/cmp bin/bluetoothd /usr/sbin/bluetoothd &&
    /usr/bin/cmp bin/BlueTool /usr/sbin/BlueTool &&
    /usr/bin/cmp bin/PianoBluetooth.runtime /usr/sbin/PianoBluetooth.runtime &&
    /usr/bin/cmp lib/QcaBTType0.dylib /usr/lib/QcaBTType0.dylib &&
    printf '%s\n' 'staged and mounted runtime match'
)
printf '%s\n' '@@ helpers'
/bin/ls -l /usr/local/libexec/piano-bluetooth-start /usr/local/libexec/piano-bt-runtime-mount \
    /usr/local/libexec/piano-bt-probe /Library/LaunchDaemons/com.unixnu.piano-bluetooth-path1.plist
printf '%s\n' '@@ mount'
/sbin/mount | /usr/bin/grep -E 'on /usr/(sbin|lib) '
printf '%s\n' '@@ launchd'
for job in com.unixnu.piano-bluetooth-path1 com.apple.BlueTool com.apple.bluetoothd; do
    launchd_status "$job"
done
printf '%s\n' '@@ probe'
/usr/local/libexec/piano-bt-probe --status
printf '%s\n' '@@ profiler'
/usr/sbin/system_profiler -timeout 12 SPBluetoothDataType
printf '%s\n' '@@ lemask-log'
/usr/bin/log show --last boot --style compact --info --no-pager \
    --predicate 'process == "kernel" AND eventMessage CONTAINS "bt-lemask1: LE event mask"'
printf '%s\n' '@@ trace'
/usr/bin/defaults read com.apple.MobileBluetooth.debug
/bin/ls -lt /private/var/root/Library/Logs/Bluetooth/
printf '%s\n' '@@ end' BT_PREFLIGHT_DONE
REMOTE
)

capture_preflight() {
    local results=$1 wait_seconds=$2 remaining deadline sample elapsed stage
    local settle=skipped
    local -a rc=(0 0)
    mkdir -p -- "$results"

    SECONDS=0
    if (( wait_seconds > 0 )); then
        settle=timeout
        while (( (remaining = wait_seconds - SECONDS) > 0 )); do
            deadline=$(( remaining < 5 ? remaining : 5 ))
            if sample=$(remote "$deadline" "$preflight_reads"$'\n''piano_status && launchd_status com.apple.bluetoothd' 2>/dev/null) &&
                grep -Eq '^[[:blank:]]*"piano-bt-host-ready" = Yes$' <<< "$sample" &&
                grep -Eq '^[[:blank:]]*"piano-bt-h4-le-masks-patched" = [0-9]*[1-9][0-9]*$' <<< "$sample" &&
                grep -Eq $'^\tstate = running$' <<< "$sample" &&
                grep -Eq $'^\tpid = [1-9][0-9]*$' <<< "$sample" &&
                (( SECONDS < wait_seconds )); then
                settle=ready
                break
            fi
            (( SECONDS < wait_seconds )) || break
            sleep 1
        done
    fi
    elapsed=$SECONDS
    stage=$(mktemp "$results/.preflight.XXXXXXXX")
    printf 'BT_PREFLIGHT_SETTLE status=%s elapsed_seconds=%s wait_seconds=%s\n' \
        "$settle" "$elapsed" "$wait_seconds" > "$stage"

    remote 75 "$preflight_reads"$'\n'"$preflight_snapshot" 2>&1 | redact >> "$stage" || rc=( "${PIPESTATUS[@]}" )
    if (( rc[1] != 0 )); then
        printf 'BT_PREFLIGHT_CAPTURE_ERROR redactor_exit=%s\n' "${rc[1]}" > "$stage"
    elif (( rc[0] != 0 )); then
        printf '\nBT_PREFLIGHT_CAPTURE_ERROR remote_exit=%s\n' "${rc[0]}" >> "$stage"
    fi
    mv -f -- "$stage" "$results/preflight.txt"
    (( rc[0] == 0 && rc[1] == 0 )) || die "preflight capture failed (SSH=${rc[0]}, redactor=${rc[1]})"
}

record_status() {
    printf '%s\t%s\n' "$1" "$2" >> "$run/status.tsv"
    [[ $2 == ok ]] || printf 'bt-session-capture: %s %s\n' "$1" "$2" >&2
}

save_text() {
    local name=$1 deadline=$2 command=$3 stage
    local -a rc=(0 0)
    stage=$(mktemp "$run/.text.XXXXXXXX")
    remote "$deadline" "$command" 2>&1 | redact > "$stage" || rc=( "${PIPESTATUS[@]}" )
    if (( rc[1] != 0 )); then
        rm -f -- "$stage"
        record_status "$name" "redactor_error=${rc[1]}"
        return 1
    fi
    mv -f -- "$stage" "$run/$name"
    if (( rc[0] != 0 )); then
        record_status "$name" "remote_error=${rc[0]}"
        return 1
    fi
    record_status "$name" ok
}

clock_read='/bin/date -u "+%s %Y-%m-%d %H:%M:%S+0000"'
marker() {
    local label=$1 note=${2:-} host_time stamp epoch time
    host_time=$(date -u '+%Y-%m-%dT%H:%M:%SZ')
    if stamp=$(remote 15 "$clock_read" 2>/dev/null) &&
        [[ $stamp =~ ^([0-9]{10})\ ([0-9]{4}-[0-9]{2}-[0-9]{2}\ [0-9]{2}:[0-9]{2}:[0-9]{2}\+0000)$ ]]; then
        epoch=${BASH_REMATCH[1]}
        time=${BASH_REMATCH[2]}
    else
        epoch=unavailable
        time=unavailable
        record_status "$label.clock" "tablet_time_unavailable"
    fi
    printf '%s\t%s\t%s\t%s\t%s\n' "$label" "$host_time" "$epoch" "$time" "$note" |
        redact >> "$run/markers.tsv"
    printf '%s %s (tablet %s)\n' "$host_time" "$label" "$time" >&2
    [[ $epoch != unavailable ]]
}

# Explicit reads only. Reading machdep.piano_bt_power_on would ask BlueTool's transport to power on.
counts=$(cat <<'REMOTE'
section() {
    printf '\n== %s ==\n' "$*"
    "$@"
    rc=$?
    if [ "$rc" -ne 0 ]; then printf 'command_exit=%s\n' "$rc"; fi
}
export LC_ALL=C
section /bin/date -u
section /usr/sbin/sysctl kern.bootsessionuuid machdep.piano_bt_firmware machdep.piano_bt_lemask machdep.piano_bt_lerdy
section /usr/sbin/ioreg -r -c PianoBluetooth -d 1 -l -w0
section /usr/bin/pgrep -x bluetoothd
wifi=$(/usr/sbin/networksetup -listallhardwareports | /usr/bin/awk '/^Hardware Port: Wi-Fi$/ { getline; print $2; exit }')
wifi_power=unavailable
if [ -n "$wifi" ]; then
    wifi_power=$(/usr/sbin/networksetup -getairportpower "$wifi" | /usr/bin/awk -F ': ' 'END { print ($NF ~ /^(On|Off)$/ ? $NF : "unavailable") }')
fi
printf 'wifi_power=%s\n' "$wifi_power"
section /usr/sbin/sysctl machdep.piano_wifi_ps
REMOTE
)
snapshot=$(cat <<'REMOTE'
section /usr/bin/sw_vers
args=$(/usr/sbin/sysctl -n kern.piano_bootargs 2>/dev/null || /usr/sbin/sysctl -n kern.bootargs)
printf '\n== Bluetooth and radio boot arguments ==\n'
printf '%s\n' "$args" | /usr/bin/tr ' ' '\n' | /usr/bin/grep -E '^piano-(bt(=|-)|usb-net=|wifi(=|-ps=))'
section /usr/sbin/sysctl machdep.piano_bt_boot
if /usr/sbin/sysctl -N machdep.piano_bt_uptime_ms >/dev/null 2>&1; then
    section /usr/sbin/sysctl machdep.piano_bt_uptime_ms
fi
section /usr/sbin/ioreg -r -c IOBluetoothHCIController -d 1 -l -w0
section /usr/sbin/ioreg -r -n bluetooth -d 1 -l -w0
section /usr/sbin/ioreg -p IODeviceTree -r -n bluetooth -d 1 -l -w0
section /bin/ls -l /dev/cu.BLTH
section /usr/sbin/system_profiler -timeout 12 SPBluetoothDataType
section /usr/bin/hidutil list --matching '{"Transport":"Bluetooth"}'
section /usr/bin/hidutil list --matching '{"Transport":"Bluetooth Low Energy"}'
REMOTE
)

decode_hci() {
    local script_dir
    script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
    python3 "$script_dir/piano-bluetooth/decode-capture.py" --start "$1" --end "$2" --require-events
}

capture_hci() {
    local paths trace index=0 found=0 stage
    local -a rc
    local list_traces
    list_traces=$(cat <<'REMOTE'
        for f in /private/var/root/Library/Logs/Bluetooth/*.pklg; do
            [ -f "$f" ] && [ ! -L "$f" ] || continue
            modified=$(/usr/bin/stat -f %m "$f") || continue
            [ "$modified" -ge "$start" ] && printf "%s\n" "${f##*/}"
        done
        exit 0
REMOTE
)
    paths=$(remote 20 "start=$start_epoch"$'\n'"$list_traces" 2>/dev/null) ||
        { record_status hci "trace_listing_failed"; return 0; }
    : > "$run/hci.txt"
    while IFS= read -r trace; do
        [[ $trace =~ ^[a-zA-Z0-9_.-]+\.pklg$ ]] || continue
        index=$((index + 1))
        stage=$(mktemp "$run/.hci.XXXXXXXX")
        rc=(0 0 0)
        remote 75 "/bin/cat '/private/var/root/Library/Logs/Bluetooth/$trace'" 2>/dev/null |
            decode_hci "$start_epoch" "$end_epoch" | redact > "$stage" || rc=( "${PIPESTATUS[@]}" )
        if (( rc[2] == 0 )); then
            printf '\n== HCI trace %s ==\n' "$index" >> "$run/hci.txt"
            cat "$stage" >> "$run/hci.txt"
        fi
        rm -f -- "$stage"
        if (( rc[0] || rc[2] || (rc[1] != 0 && rc[1] != 4) )); then
            record_status "hci.$index" "remote=${rc[0]} decoder=${rc[1]} redactor=${rc[2]}"
        elif (( rc[1] == 0 )); then
            found=1
            record_status "hci.$index" ok
        fi
    done <<< "$paths"
    if (( ! found )); then
        printf '\ncoverage=no complete HCI trace with events in the marked window\n' >> "$run/hci.txt"
        record_status hci "no_complete_trace_with_events"
    fi
}

case "$1" in
    preflight)
        capture_preflight "$2" "$((10#${4:-90}))"
        ;;
    start)
        mkdir -p -- "$2"
        run=$(mktemp -d "$2/bt-session-$(date -u '+%Y%m%dT%H%M%SZ').XXXXXXXX")
        printf 'label\thost_utc\ttablet_epoch\ttablet_utc\tnote\n' > "$run/markers.tsv"
        printf 'capture\tstatus\n' > "$run/status.tsv"
        echo "$run"
        marker session-start || :
        save_text before.txt 55 "$counts"$'\n'"$snapshot" || :
        ;;
    mark|sample|finish)
        run=$2
        [[ -f $run/markers.tsv && -f $run/status.tsv ]] || die "not a session folder: $run"
        if [[ $1 != finish ]]; then
            [[ $3 =~ ^[a-zA-Z0-9]+(-[a-zA-Z0-9]+)*$ && $3 != session-start && $3 != session-end ]] ||
                die "use a label such as keyboard-on-connect"
            [[ ${4:-} != *[$'\r\n\t']* ]] || die "notes must fit on one line"
            marker "$3" "${4:-}" || :
            if [[ $1 == sample ]]; then
                save_text "$3.counters.txt" 25 "$counts" || :
            fi
            exit 0
        fi
        if ! /usr/bin/awk -F '\t' '$1 == "session-end" && $3 != "unavailable" { found=1 } END { exit !found }' "$run/markers.tsv"; then
            marker session-end || :
        fi
        save_text after.txt 55 "$counts"$'\n'"$snapshot" || :
        start_epoch=$(/usr/bin/awk -F '\t' '$1 != "session-end" && $3 ~ /^[0-9]+$/ { print $3; exit }' "$run/markers.tsv")
        end_epoch=$(/usr/bin/awk -F '\t' '$1 == "session-end" && $3 != "unavailable" { print $3; exit }' "$run/markers.tsv")
        if [[ $start_epoch =~ ^[0-9]{10}$ && $end_epoch =~ ^[0-9]{10}$ && $end_epoch -ge $start_epoch ]]; then
            start_time=$(date -u -r "$start_epoch" '+%Y-%m-%d %H:%M:%S+0000')
            end_time=$(date -u -r "$((end_epoch + 1))" '+%Y-%m-%d %H:%M:%S+0000')
            predicate='process == "bluetoothd" OR process == "BlueTool" OR (process == "kernel" AND eventMessage CONTAINS "PianoBluetooth:")'
            save_text bluetoothd.log 55 "/usr/bin/log show --style compact --info --debug --no-pager --timezone UTC --start '$start_time' --end '$end_time' --predicate '$predicate'" || :
            capture_hci
        else
            record_status bluetoothd.log "tablet_window_unavailable"
            record_status hci "tablet_window_unavailable"
        fi
        ;;
esac
