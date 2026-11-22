#!/bin/sh
# Host test of piano-micmode (no tablet): symbols resolve, set/readback on a throw-away bundle id, restore, usage errors.
set -u
T=${1:?path to piano-micmode}
B=com.unixnu.piano-micmode.selftest
fail() { echo "FAIL: $*"; exit 1; }
out=$("$T" env) || fail "env exit $? ($out)"
echo "$out" | grep -q '^micmode: libs avfcapture=ok mobilegestalt=ok$' || fail "libraries: $out"
echo "$out" | grep -q '^micmode: env mg_advanced_chat_flavor=[01] ' || fail "env line: $out"
echo "$out" | grep -q '^micmode: done missing=0$' || fail "a symbol is missing: $out"
out=$("$T" status "$B") || fail "status exit $? ($out)"
echo "$out" | grep -qE '^micmode: status bundle=com.unixnu.piano-micmode.selftest supported=\[[0-9,]*\] ' || fail "status line: $out"
# An app that is not recording has no supported list: VI must be refused cleanly (rc=-2, no crash), and the mode stay standard.
out=$("$T" set "$B" vi) || fail "set vi exit $? ($out)"
echo "$out" | grep -qE '^micmode: set bundle=com.unixnu.piano-micmode.selftest want=2\(vi\) rc=(-2|0|1) readback=[0-9-]+\([a-z]+\) ' || fail "set vi line: $out"
echo "$out" | grep -m1 '^micmode: set '
case "$out" in *"supported=[]"*) echo "$out" | grep -q 'rc=-2 .*refused=NSInvalidArgumentException' || fail "an empty supported list must refuse VI: $out";; esac
out=$("$T" set "$B" standard) || fail "restore exit $?"
echo "$out" | grep -qE '^micmode: set bundle=com.unixnu.piano-micmode.selftest want=0\(standard\) rc=[01] readback=0\(standard\) MATCH$' || fail "restore did not read back standard: $out"
"$T" set "$B" loud > /dev/null 2>&1; [ $? = 2 ] || fail "a bad mode must exit 2"
"$T" > /dev/null 2>&1; [ $? = 2 ] || fail "no arguments must exit 2"
echo "PASS piano-micmode host test"
