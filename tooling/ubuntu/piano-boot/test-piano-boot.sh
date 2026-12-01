#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host tests of the Ubuntu piano-boot wrapper: the friendly-name mapping to bootflag.sh over the nvmem fixture, the
# sudo/pkexec advisory when not root (mock id), pass-through (--dry-run, the refused reserved once-windows, an unknown
# request, a foreign byte), a missing bootflag.sh, the desktop entries (keys, bilingual names, pkexec Exec per OS) and
# the byte-identical copy rule against tooling/switch/bootflag.sh.
set -u
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../../.." && pwd)
PB=$H/piano-boot
SH=${TEST_SH:-/bin/sh}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
unset PIANO_BOOTFLAG_BACKEND
fails=0; n=0
ok() { n=$((n+1)); if [ "$1" = 0 ]; then echo "PASS $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }

# the copy rule: this staged bootflag.sh must equal the source of truth byte for byte
cmp -s "$H/bootflag.sh" "$R/tooling/switch/bootflag.sh"; ok $? "bootflag.sh copy is byte-identical to tooling/switch/bootflag.sh"

# fake SDAM: 256 bytes with byte 0x49 (offset 73) at the 0x00 baseline; the wrapper's nvmem backend
python3 -c "import sys;b=bytearray(range(256));b[0x49]=0;open(sys.argv[1],'wb').write(b)" "$T/sdam"
export PIANO_BOOTFLAG_NVMEM=$T/sdam
byte() { od -An -tu1 -j73 -N1 "$T/sdam" | tr -d ' '; }

# mock id reporting non-root: the wrapper must advise sudo/pkexec but still run (the fixture is user-writable)
mkdir -p "$T/bin"
cat > "$T/bin/id" <<F
#!/bin/sh
case "\$1" in -u) echo 1000; exit 0 ;; esac
exit 0
F
chmod +x "$T/bin/id"
export PATH=$T/bin:$PATH

out=$($SH "$PB" show 2>"$T/err"); rc=$?; rc2=$({ $SH "$PB" status > /dev/null 2>&1; echo "rc$?"; })
ok $([ $rc = 0 ] && [ "$out" = "flag 0x00: default macOS, next boot once: none" ] && [ "$rc2" = "rc0" ] &&
     grep -q "sudo piano-boot" "$T/err"; echo $?) "show/status print the describe() line and advise sudo/pkexec: $out"
$SH "$PB" macos > /dev/null 2>&1;   ok $([ "$(byte)" = 226 ]; echo $?) "macos -> once-macos stores 0xe2"
$SH "$PB" android > /dev/null 2>&1; ok $([ "$(byte)" = 225 ]; echo $?) "android -> once-android stores 0xe1"
$SH "$PB" ubuntu > /dev/null 2>&1;  ok $([ "$(byte)" = 227 ]; echo $?) "ubuntu -> once-ubuntu stores 0xe3"
$SH "$PB" reset > /dev/null 2>&1
$SH "$PB" default-android > /dev/null 2>&1; ok $([ "$(byte)" = 228 ]; echo $?) "default-android stores 0xe4"
$SH "$PB" default-ubuntu > /dev/null 2>&1;  ok $([ "$(byte)" = 232 ]; echo $?) "default-ubuntu stores 0xe8"
$SH "$PB" default-macos > /dev/null 2>&1;   ok $([ "$(byte)" = 0 ]; echo $?) "default-macos returns the baseline 0x00"
$SH "$PB" default-ubuntu > /dev/null 2>&1
$SH "$PB" once-ubuntu > /dev/null 2>&1
ok $([ "$(byte)" = 235 ]; echo $?) "once-ubuntu on the Ubuntu default = 0xeb (pass-through of the bootflag.sh name)"
$SH "$PB" clear > /dev/null 2>&1; ok $([ "$(byte)" = 232 ]; echo $?) "clear -> once-clear keeps the Ubuntu default: 0xe8"
$SH "$PB" reset > /dev/null 2>&1; ok $([ "$(byte)" = 0 ]; echo $?) "reset back to 0x00"
out=$($SH "$PB" 2>/dev/null); ok $([ "$out" = "flag 0x00: default macOS, next boot once: none" ]; echo $?) "no operand defaults to show: $out"

# pass-through of bootflag.sh's own behaviours
cp "$T/sdam" "$T/sdam.pt"
$SH "$PB" once-windows > /dev/null 2>&1
ok $([ $? = 3 ] && cmp -s "$T/sdam" "$T/sdam.pt"; echo $?) "reserved once-windows passes through refused (rc 3), nvmem untouched"
out=$($SH "$PB" --dry-run --mock-byte 161 once-ubuntu 2>/dev/null)
ok $([ "$out" = "flag 0xe3: default macOS, next boot once: Ubuntu" ] && cmp -s "$T/sdam" "$T/sdam.pt"; echo $?) "--dry-run passes through without touching nvmem: $out"
$SH "$PB" bogus-request > /dev/null 2>&1
ok $([ $? = 3 ] && cmp -s "$T/sdam" "$T/sdam.pt"; echo $?) "unknown request passes through refused (rc 3)"
python3 -c "import sys;b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0xb1;open(sys.argv[1],'wb').write(b)" "$T/sdam"
$SH "$PB" ubuntu > /dev/null 2>&1
ok $([ $? = 3 ] && [ "$(byte)" = 177 ]; echo $?) "a foreign byte 0xb1 is refused (rc 3) and never written"

# missing bootflag.sh next to the wrapper
mkdir -p "$T/alone"; cp "$PB" "$T/alone/piano-boot"
out=$(PATH=$T/bin $SH "$T/alone/piano-boot" show 2>&1); rc=$?
ok $([ $rc = 1 ] && echo "$out" | grep -q "no bootflag.sh next to me"; echo $?) "missing bootflag.sh: clear error, rc $rc"

# desktop entries: required keys, bilingual names, and a pkexec Exec with the right request per OS
dsk() {  # $1 file, $2 expected request
  f=$H/piano-restart-$1.desktop
  grep -q "^Type=Application$" "$f" && grep -q "^Exec=pkexec /usr/local/bin/piano-boot $2$" "$f" &&
    grep -q "^Name=" "$f" && grep -q "^Name\[zh_CN\]=" "$f" && grep -q "^Terminal=false$" "$f"
}
dsk macos once-macos;   ok $? "piano-restart-macos.desktop: keys, zh_CN name, Exec=pkexec ... once-macos"
dsk hyperos once-android; ok $? "piano-restart-hyperos.desktop: keys, zh_CN name, Exec=pkexec ... once-android"
dsk ubuntu once-ubuntu; ok $? "piano-restart-ubuntu.desktop: keys, zh_CN name, Exec=pkexec ... once-ubuntu"
if command -v desktop-file-validate >/dev/null 2>&1; then
  d=$(desktop-file-validate "$H/piano-restart-macos.desktop"; echo "rc$?")
  ok "$d" "desktop-file-validate accepts the macOS entry"
fi

echo "$([ $fails = 0 ] && echo PASS || echo FAIL): ubuntu piano-boot tests, $n checks, $fails failures"
[ $fails = 0 ]
