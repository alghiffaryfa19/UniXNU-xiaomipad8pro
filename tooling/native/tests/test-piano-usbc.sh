#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of tooling/native/piano-usbc against a fake sysctl: every arm writes the dead-man timer first and renews last, names only
# switches the arbiter knows (package/include/PianoUsbcArbiter.h switchName) with values in their ranges, and every arm that enables a
# function carries a timer.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tool=$here/../piano-usbc
log=$(mktemp); fake=$(mktemp)
trap 'rm -f "$log" "$fake"' EXIT
cat > "$fake" <<FAKE
#!/bin/sh
echo "\$*" >> "$log"
case "\$1" in -n) echo "plan v4 (fake)";; esac
FAKE
chmod +x "$fake"
export PIANO_USBC_SYSCTL=$fake
known="host host_deadline_s strict sinkhost repeater source drswap dp lanes dio_usb lease_s renew reset"
valid() {   # switch value
    case $1 in
        host) [ "$2" -ge 0 ] && [ "$2" -le 2 ] ;;
        host_deadline_s|lease_s) [ "$2" -ge 0 ] && [ "$2" -le 3600 ] ;;
        dp) [ "$2" -ge 0 ] && [ "$2" -le 3 ] ;;
        lanes) [ "$2" = 0 ] || [ "$2" = 2 ] || [ "$2" = 4 ] ;;
        *) [ "$2" = 0 ] || [ "$2" = 1 ] ;;
    esac
}
fail=0
for arm in $("$tool" arms | awk '{print $1}'); do
    : > "$log"
    "$tool" arm "$arm" 90 > /dev/null
    first=$(head -1 "$log"); last=$(grep -- '-w' "$log" | tail -1)
    [ "$first" = "-w machdep.piano_usbc.lease_s=90" ] || { echo "FAIL $arm: first write '$first'"; fail=1; }
    [ "$last" = "-w machdep.piano_usbc.renew=1" ] || { echo "FAIL $arm: last write '$last'"; fail=1; }
    for w in $(grep -- '-w' "$log" | sed 's/^-w machdep\.piano_usbc\.//'); do
        name=${w%%=*}; value=${w#*=}
        case " $known " in *" $name "*) ;; *) echo "FAIL $arm: unknown switch $name"; fail=1; continue ;; esac
        [ "$name" = renew ] || valid "$name" "$value" || { echo "FAIL $arm: $name=$value out of range"; fail=1; }
    done
done
: > "$log"
"$tool" arm no-such-arm 2>/dev/null && { echo "FAIL: unknown arm accepted"; fail=1; }
[ ! -s "$log" ] || { echo "FAIL: unknown arm wrote"; fail=1; }
"$tool" off; grep -q 'host=0' "$log" && grep -q 'dp=0' "$log" && grep -q 'source=0' "$log" || { echo "FAIL: off"; fail=1; }
: > "$log"; "$tool" reset; [ "$(cat "$log")" = "-w machdep.piano_usbc.reset=1" ] || { echo "FAIL: reset"; fail=1; }
: > "$log"; "$tool" set dp 2; [ "$(head -1 "$log")" = "-w machdep.piano_usbc.dp=2" ] || { echo "FAIL: set"; fail=1; }
[ "$("$tool" state)" = "plan v4 (fake)" ] || { echo "FAIL: state"; fail=1; }
[ $fail = 0 ] && echo "piano-usbc: all arms pass"
exit $fail
