#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host tests of bootflag.sh: its codec equals bootflag.h's over all 256 values x 10 requests (a C table, the reserved 9/10
# included), the nvmem backend round trip on a fake SDAM file (only byte 0x49 changes), the v2 writes (0xE0 family), the frozen
# legacy 0xA0 family read through the v2 fields, refusals (foreign bytes, reserved requests), the describe() view of every family,
# and the sysctl backend with a fake sysctl.
set -u
H=$(cd "$(dirname "$0")" && pwd); S=$H/bootflag.sh; R=$(cd "$H/../.." && pwd)
SH=${TEST_SH:-/bin/sh}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
unset PIANO_BOOTFLAG_BACKEND
fails=0; n=0
ok() { n=$((n+1)); if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }

cat > "$T/t.c" <<'C'
#include <stdio.h>
#include "bootflag.h"
int main(void){ const char *nm[]={"","once-android","once-macos","once-clear","default-android","default-macos","reset",
 "once-ubuntu","default-ubuntu","once-windows","default-windows"};
 for(unsigned v=0;v<256;v++) for(int r=1;r<=10;r++){unsigned o; if(piano_bootflag_apply(v,r,&o)) printf("%u %s R\n",v,nm[r]); else printf("%u %s %u\n",v,nm[r],o);}
 return 0;}
C
cc -std=c99 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$R/firmware/selector" "$T/t.c" -o "$T/t" && "$T/t" > "$T/c.txt"
for v in $(seq 0 255); do for r in once-android once-macos once-clear default-android default-macos reset once-ubuntu default-ubuntu once-windows default-windows; do
  o=$($SH "$S" __apply "$v" "$r") && echo "$v $r $o" || echo "$v $r R"; done; done > "$T/sh.txt"
cmp -s "$T/c.txt" "$T/sh.txt"; ok $? "sh codec = bootflag.h codec over 256 x 10 ($(wc -l < "$T/c.txt" | tr -d ' ') rows)"
[ "$($SH "$S" __apply 0 bogus; echo "rc$?")" = rc1 ]; ok $? "unknown request refused"

# the reserved 9/10 requests: accepted names with numbers 9/10, refused by apply (piano_bootflag_apply refuses them today)
reqnum_body=$(sed -n '/^reqnum()/,/^}/p' "$S")
[ "$($SH -c "$reqnum_body; reqnum once-ubuntu")" = 7 ] && [ "$($SH -c "$reqnum_body; reqnum default-ubuntu")" = 8 ] &&
  [ "$($SH -c "$reqnum_body; reqnum once-windows")" = 9 ] && [ "$($SH -c "$reqnum_body; reqnum default-windows")" = 10 ] &&
  [ "$($SH -c "$reqnum_body; reqnum bogus; echo rc\$?")" = "rc1" ]
ok $? "reqnum maps once-ubuntu=7, default-ubuntu=8, once-windows=9, default-windows=10"
[ "$($SH "$S" __apply 0 once-windows; echo "rc$?")" = rc1 ]; ok $? "once-windows refused on the baseline"
[ "$($SH "$S" __apply 161 default-windows; echo "rc$?")" = rc1 ]; ok $? "default-windows refused on a legacy ours byte"
[ "$($SH "$S" __apply 232 once-windows; echo "rc$?")" = rc1 ]; ok $? "once-windows refused on a v2 ours byte"

# nvmem backend: a 256-byte fake SDAM with other bytes set
python3 -c "import sys;b=bytearray(range(256));b[0x49]=0;open(sys.argv[1],'wb').write(b)" "$T/sdam"
cp "$T/sdam" "$T/sdam.orig"
export PIANO_BOOTFLAG_NVMEM=$T/sdam
out=$($SH "$S" show); ok $([ "$out" = "flag 0x00: default macOS, next boot once: none" ]; echo $?) "show baseline: $out"
cmp -s "$T/sdam" "$T/sdam.orig"; ok $? "show leaves nvmem untouched"
$SH "$S" once-android > /dev/null; ok $? "once-android rc 0"
b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' '); ok $([ "$b" = 225 ]; echo $?) "once-android stores the v2 byte 0xe1 ($b)"
python3 -c "import sys;a=open(sys.argv[1],'rb').read();b=open(sys.argv[2],'rb').read();sys.exit(0 if len(a)==len(b)==256 and all(x==y for i,(x,y) in enumerate(zip(a,b)) if i!=0x49) else 1)" "$T/sdam" "$T/sdam.orig"
ok $? "no other SDAM byte changed, size kept"
$SH "$S" default-android > /dev/null; $SH "$S" once-macos > /dev/null
b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' '); ok $([ "$b" = 230 ]; echo $?) "default-android + once-macos = 0xe6 ($b)"
out=$($SH "$S" show); ok $([ "$out" = "flag 0xe6: default Android, next boot once: macOS" ]; echo $?) "show: $out"
$SH "$S" once-ubuntu > /dev/null
b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' '); ok $([ "$b" = 231 ]; echo $?) "once-ubuntu on a default-Android byte = 0xe7 ($b)"
out=$($SH "$S" show); ok $([ "$out" = "flag 0xe7: default Android, next boot once: Ubuntu" ]; echo $?) "show: $out"
$SH "$S" once-clear > /dev/null
b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' '); ok $([ "$b" = 228 ]; echo $?) "once-clear keeps the Android default: 0xe4 ($b)"
out=$($SH "$S" show); ok $([ "$out" = "flag 0xe4: default Android, next boot once: none" ]; echo $?) "show: $out"
$SH "$S" default-ubuntu > /dev/null
b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' '); ok $([ "$b" = 232 ]; echo $?) "default-ubuntu sets the Ubuntu default: 0xe8 ($b)"
out=$($SH "$S" show); ok $([ "$out" = "flag 0xe8: default Ubuntu, next boot once: none" ]; echo $?) "show: $out"
$SH "$S" once-ubuntu > /dev/null; $SH "$S" once-clear > /dev/null
b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' '); ok $([ "$b" = 232 ]; echo $?) "once-clear keeps an Ubuntu default: 0xe8 ($b)"
out=$($SH "$S" show); ok $([ "$out" = "flag 0xe8: default Ubuntu, next boot once: none" ]; echo $?) "show: $out"
$SH "$S" default-macos > /dev/null; $SH "$S" reset > /dev/null; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ "$b" = 0 ]; echo $?) "reset back to 0x00"
$SH "$S" once-ubuntu > /dev/null
b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' '); ok $([ "$b" = 227 ]; echo $?) "once-ubuntu from the baseline = 0xe3 ($b)"
$SH "$S" once-clear > /dev/null; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ "$b" = 0 ]; echo $?) "once-clear of a baseline+Ubuntu one-shot returns 0x00"
python3 -c "import sys;b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0xa6;open(sys.argv[1],'wb').write(b)" "$T/sdam"
out=$($SH "$S" show); ok $([ "$out" = "flag 0xa6: default Android, next boot once: macOS" ]; echo $?) "legacy 0xa6 shows as v1: $out"
$SH "$S" once-clear > /dev/null; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ "$b" = 228 ]; echo $?) "legacy 0xa6 + once-clear re-encodes to 0xe4 ($b)"
python3 -c "import sys;b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0xa1;open(sys.argv[1],'wb').write(b)" "$T/sdam"
out=$($SH "$S" show); ok $([ "$out" = "flag 0xa1: default macOS, next boot once: Android" ]; echo $?) "legacy 0xa1 shows as v1: $out"
$SH "$S" once-clear > /dev/null; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ "$b" = 0 ]; echo $?) "legacy 0xa1 + once-clear returns 0x00"
python3 -c "import sys;b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0xa4;open(sys.argv[1],'wb').write(b)" "$T/sdam"
$SH "$S" once-ubuntu > /dev/null; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ "$b" = 231 ]; echo $?) "legacy 0xa4 + once-ubuntu = 0xe7 ($b)"
python3 -c "import sys;b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0xa3;open(sys.argv[1],'wb').write(b)" "$T/sdam"
$SH "$S" once-android > /dev/null 2>&1; rc=$?; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ $rc = 3 ] && [ "$b" = 163 ]; echo $?) "legacy 0xa3 (both ONCE bits) refused (rc $rc), untouched"
python3 -c "import sys;b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0xb1;open(sys.argv[1],'wb').write(b)" "$T/sdam"
$SH "$S" default-ubuntu > /dev/null 2>&1; rc=$?; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ $rc = 3 ] && [ "$b" = 177 ]; echo $?) "foreign byte 0xb1 refused (rc $rc), untouched"
$SH "$S" once-windows > /dev/null 2>&1; rc=$?; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ $rc = 3 ] && [ "$b" = 177 ]; echo $?) "reserved once-windows refused before any write (rc $rc)"
$SH "$S" default-windows > /dev/null 2>&1; rc=$?; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ $rc = 3 ] && [ "$b" = 177 ]; echo $?) "reserved default-windows refused before any write (rc $rc)"
python3 -c "import sys;b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0x5c;open(sys.argv[1],'wb').write(b)" "$T/sdam"
$SH "$S" once-android > /dev/null 2>&1; rc=$?; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ $rc = 3 ] && [ "$b" = 92 ]; echo $?) "foreign byte 0x5c refused (rc $rc), untouched"
$SH "$S" once-windows > /dev/null 2>&1; rc=$?; b=$(od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' ')
ok $([ $rc = 3 ] && [ "$b" = 92 ]; echo $?) "reserved request on a foreign byte refused (rc $rc)"
chmod 444 "$T/sdam"; python3 -c "import sys,os;os.chmod(sys.argv[1],0o644);b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0;open(sys.argv[1],'wb').write(b);os.chmod(sys.argv[1],0o444)" "$T/sdam"
$SH "$S" once-android > /dev/null 2>&1; rc=$?; ok $([ $rc = 4 ] || [ $rc = 5 ]; echo $?) "read-only nvmem: write failure reported (rc $rc)"
chmod 644 "$T/sdam"
PIANO_BOOTFLAG_NVMEM=$T/missing $SH "$S" show > /dev/null 2>&1; ok $([ $? = 2 ]; echo $?) "missing nvmem: rc 2"
head -c 73 "$T/sdam" > "$T/truncated"
PIANO_BOOTFLAG_NVMEM=$T/truncated $SH "$S" reset > /dev/null 2>&1
ok $([ $? = 2 ] && [ "$(wc -c < "$T/truncated")" -eq 73 ]; echo $?) "truncated nvmem refused without extending the file"
unset PIANO_BOOTFLAG_NVMEM

# describe() over every family: baseline, v2 one-shots and defaults, the reserved Windows default, the legacy family, foreign
dshow() { $SH "$S" --dry-run --mock-byte "$1" show; }
ok $([ "$(dshow 0)" = "flag 0x00: default macOS, next boot once: none" ]; echo $?) "describe baseline"
ok $([ "$(dshow 225)" = "flag 0xe1: default macOS, next boot once: Android" ]; echo $?) "describe 0xe1 once Android"
ok $([ "$(dshow 226)" = "flag 0xe2: default macOS, next boot once: macOS" ]; echo $?) "describe 0xe2 once macOS"
ok $([ "$(dshow 227)" = "flag 0xe3: default macOS, next boot once: Ubuntu" ]; echo $?) "describe 0xe3 once Ubuntu"
ok $([ "$(dshow 230)" = "flag 0xe6: default Android, next boot once: macOS" ]; echo $?) "describe 0xe6 Android default + once macOS"
ok $([ "$(dshow 232)" = "flag 0xe8: default Ubuntu, next boot once: none" ]; echo $?) "describe 0xe8 Ubuntu default"
ok $([ "$(dshow 233)" = "flag 0xe9: default Ubuntu, next boot once: Android" ]; echo $?) "describe 0xe9 Ubuntu default + once Android"
ok $([ "$(dshow 234)" = "flag 0xea: default Ubuntu, next boot once: macOS" ]; echo $?) "describe 0xea Ubuntu default + once macOS"
ok $([ "$(dshow 236)" = "flag 0xec: default Windows (reserved, boots macOS), next boot once: none" ]; echo $?) "describe 0xec reserved Windows default"
ok $([ "$(dshow 238)" = "flag 0xee: default Windows (reserved, boots macOS), next boot once: macOS" ]; echo $?) "describe 0xee reserved Windows default + once macOS"
ok $([ "$(dshow 161)" = "flag 0xa1: default macOS, next boot once: Android" ]; echo $?) "describe legacy 0xa1 (v1 wording kept)"
ok $([ "$(dshow 162)" = "flag 0xa2: default macOS, next boot once: macOS" ]; echo $?) "describe legacy 0xa2 (v1 wording kept)"
ok $([ "$(dshow 164)" = "flag 0xa4: default Android, next boot once: none" ]; echo $?) "describe legacy 0xa4 (v1 wording kept)"
ok $([ "$(dshow 165)" = "flag 0xa5: default Android, next boot once: Android" ]; echo $?) "describe legacy 0xa5 (v1 wording kept)"
ok $([ "$(dshow 166)" = "flag 0xa6: default Android, next boot once: macOS" ]; echo $?) "describe legacy 0xa6 (v1 wording kept)"
ok $([ "$(dshow 163)" = "not ours (0xa3): untouched, the selector boots macOS" ]; echo $?) "describe legacy 0xa3 as foreign"
ok $([ "$(dshow 92)" = "not ours (0x5c): untouched, the selector boots macOS" ]; echo $?) "describe foreign 0x5c"
ok $([ "$(dshow 177)" = "not ours (0xb1): untouched, the selector boots macOS" ]; echo $?) "describe foreign 0xb1"

# sysctl backend (macOS, once the kext sysctl exists): a fake sysctl keeps the value in a file
mkdir -p "$T/bin"; echo 0 > "$T/val"
cat > "$T/bin/sysctl" <<F
#!/bin/sh
case "\$1" in
  -n) cat "$T/val" ;;
  -w) r=\${2#*=}; echo "\$r" >> "$T/reqs"; [ -f "$T/deny" ] && exit 1
      [ -f "$T/stale" ] && exit 0
      case \$r in 1) echo 225;; 2) echo 226;; 3) echo 0;; 4) echo 228;; 5) echo 0;; 6) echo 0;; 7) echo 227;; 8) echo 232;; esac > "$T/val" ;;
esac
F
chmod +x "$T/bin/sysctl"
for value in '' 0161 416 9999999999999999999999999999 '161 0' '2+0' $'16\n1'; do
  printf '%s\n' "$value" > "$T/val"
  PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" reset > /dev/null 2>&1
  ok $([ $? = 2 ] && [ ! -e "$T/reqs" ]; echo $?) "malformed or oversized sysctl value refused before writing ($(wc -c < "$T/val") bytes)"
  rm -f "$T/reqs"
done
for value in 163 167 168 177 255; do
  printf '%s\n' "$value" > "$T/val"
  PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" reset > /dev/null 2>&1
  ok $([ $? = 3 ] && [ ! -e "$T/reqs" ] && [ "$(cat "$T/val")" = "$value" ]; echo $?) "foreign or invalid sysctl byte $value refused before writing"
done
echo 0 > "$T/val"
out=$(PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" show)
ok $([ "$out" = "flag 0x00: default macOS, next boot once: none" ] && [ ! -e "$T/reqs" ]; echo $?) "sysctl show only reads"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" once-android > /dev/null; ok $([ "$(cat "$T/val")" = 225 ] && [ "$(tail -1 "$T/reqs")" = 1 ]; echo $?) "sysctl backend: once-android sends request 1, reads 0xe1"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" once-clear > /dev/null; ok $([ "$(cat "$T/val")" = 0 ] && [ "$(tail -1 "$T/reqs")" = 3 ]; echo $?) "sysctl backend: once-clear sends request 3"
rm -f "$T/reqs"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" once-ubuntu > /dev/null; ok $([ "$(cat "$T/val")" = 227 ] && [ "$(tail -1 "$T/reqs")" = 7 ]; echo $?) "sysctl backend: once-ubuntu sends request 7, reads 0xe3"
rm -f "$T/reqs"; echo 0 > "$T/val"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" default-ubuntu > /dev/null; ok $([ "$(cat "$T/val")" = 232 ] && [ "$(tail -1 "$T/reqs")" = 8 ]; echo $?) "sysctl backend: default-ubuntu sends request 8, reads 0xe8"
rm -f "$T/reqs"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" once-windows > /dev/null 2>&1
ok $([ $? = 3 ] && [ ! -e "$T/reqs" ] && [ "$(cat "$T/val")" = 232 ]; echo $?) "sysctl backend: reserved once-windows refused before any sysctl write"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" once-android extra > /dev/null 2>&1
ok $([ $? = 3 ] && [ ! -e "$T/reqs" ]; echo $?) "sysctl backend: extra operands refused before writing"
echo 0 > "$T/val"; touch "$T/stale"; PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" once-android > /dev/null 2>&1
ok $([ $? = 5 ] && [ "$(cat "$T/val")" = 0 ]; echo $?) "sysctl backend: successful write with stale read-back is rc 5"
rm -f "$T/stale"
touch "$T/deny"; PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" once-android > /dev/null 2>&1; ok $([ $? = 4 ]; echo $?) "sysctl backend: a kext refusal is rc 4"

# Make any accidental read or write visible, while keeping both backends file-backed.
cat > "$T/bin/sysctl" <<F
#!/bin/sh
touch "$T/unexpected-sysctl"
exit 1
F
out=$(PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" --dry-run --mock-byte 162 default-android)
ok $([ "$out" = "flag 0xe6: default Android, next boot once: macOS" ] &&
     [ ! -e "$T/unexpected-sysctl" ]; echo $?) "dry-run previews a legacy input re-encoded to the v2 family without reading or writing sysctl"
out=$(PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" --dry-run --mock-byte 232 once-ubuntu)
ok $([ "$out" = "flag 0xeb: default Ubuntu, next boot once: Ubuntu" ] &&
     [ ! -e "$T/unexpected-sysctl" ]; echo $?) "dry-run previews a v2 byte (0xe8 + once-ubuntu = 0xeb) without backend access"
cp "$T/sdam" "$T/sdam.dry-run"
out=$(PIANO_BOOTFLAG_NVMEM=$T/sdam $SH "$S" --dry-run once-android)
ok $([ "$out" = "flag 0xe1: default macOS, next boot once: Android" ] &&
     cmp -s "$T/sdam" "$T/sdam.dry-run"; echo $?) "dry-run ignores the nvmem fixture and uses the synthetic baseline"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" --dry-run --mock-byte 92 once-android > /dev/null 2>&1
ok $([ $? = 3 ] && [ ! -e "$T/unexpected-sysctl" ]; echo $?) "dry-run refuses a foreign synthetic value"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" --dry-run --mock-byte 0 once-windows > /dev/null 2>&1; rc=$?
out=$(PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" --dry-run --mock-byte 0 once-windows 2>&1 >/dev/null)
ok $([ $rc = 3 ] && [ ! -e "$T/unexpected-sysctl" ]; echo $?) "dry-run refuses the reserved once-windows (rc $rc): $out"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" --dry-run --mock-byte 0 default-windows > /dev/null 2>&1
ok $([ $? = 3 ] && [ ! -e "$T/unexpected-sysctl" ]; echo $?) "dry-run refuses the reserved default-windows"
PATH=$T/bin:$PATH PIANO_BOOTFLAG_BACKEND=sysctl $SH "$S" --dry-run --mock-byte > /dev/null 2>&1
ok $([ $? = 2 ] && [ ! -e "$T/unexpected-sysctl" ]; echo $?) "dry-run rejects a missing synthetic value"
echo "$([ $fails = 0 ] && echo PASS || echo FAIL): bootflag.sh tests, $n checks, $fails failures"
[ $fails = 0 ]
