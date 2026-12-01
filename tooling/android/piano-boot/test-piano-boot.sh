#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host tests of the Android piano-boot wrapper: the friendly-name mapping to bootflag.sh over the nvmem fixture (root path via
# a mock id), the su re-exec (mock su: quoting, env forwarding, exit-code pass-through), the no-su hint, a missing bootflag.sh,
# pass-through (--dry-run, the refused reserved once-windows, an unknown request) and the byte-identical copy rule against
# tooling/switch/bootflag.sh.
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

mkdir -p "$T/bin"
cat > "$T/bin/id" <<F
#!/bin/sh
case "\$1" in -u) echo 0; exit 0 ;; esac
/usr/bin/id "\$@"
F
chmod +x "$T/bin/id"

# the root path (mock id says root): friendly names map to bootflag.sh's v2 writes
export PATH=$T/bin:$PATH
out=$($SH "$PB" show); rc=$({ $SH "$PB" status > /dev/null; echo "rc$?"; })
ok $([ "$out" = "flag 0x00: default macOS, next boot once: none" ] && [ "$rc" = "rc0" ]; echo $?) "show/status print the describe() line (root path): $out"
$SH "$PB" macos > /dev/null;    ok $([ "$(byte)" = 226 ]; echo $?) "macos -> once-macos stores 0xe2"
$SH "$PB" android > /dev/null;  ok $([ "$(byte)" = 225 ]; echo $?) "android -> once-android stores 0xe1"
$SH "$PB" ubuntu > /dev/null;   ok $([ "$(byte)" = 227 ]; echo $?) "ubuntu -> once-ubuntu stores 0xe3"
$SH "$PB" reset > /dev/null
$SH "$PB" default-android > /dev/null; ok $([ "$(byte)" = 228 ]; echo $?) "default-android stores 0xe4"
$SH "$PB" default-ubuntu > /dev/null;  ok $([ "$(byte)" = 232 ]; echo $?) "default-ubuntu stores 0xe8"
$SH "$PB" default-macos > /dev/null;   ok $([ "$(byte)" = 0 ]; echo $?) "default-macos returns the baseline 0x00"
$SH "$PB" default-ubuntu > /dev/null
$SH "$PB" once-ubuntu > /dev/null
ok $([ "$(byte)" = 235 ]; echo $?) "once-ubuntu on the Ubuntu default = 0xeb (pass-through of the bootflag.sh name)"
$SH "$PB" clear > /dev/null;    ok $([ "$(byte)" = 232 ]; echo $?) "clear -> once-clear keeps the Ubuntu default: 0xe8"
$SH "$PB" reset > /dev/null;    ok $([ "$(byte)" = 0 ]; echo $?) "reset back to 0x00"
out=$($SH "$PB"); ok $([ "$out" = "flag 0x00: default macOS, next boot once: none" ]; echo $?) "no operand defaults to show: $out"

# non-root with su on PATH: re-exec through su -c; the mock su runs the quoted command as root (mock id in $T/bin)
mkdir -p "$T/bin_su"
cat > "$T/bin_su/id" <<F
#!/bin/sh
case "\$1" in -u) echo 501; exit 0 ;; esac
/usr/bin/id "\$@"
F
cat > "$T/bin_su/su" <<F
#!/bin/sh
touch "$T/su-ran"
PATH="$T/bin:\$PATH" exec sh -c "\$2"
F
chmod +x "$T/bin_su/id" "$T/bin_su/su"
PATH=$T/bin_su:$PATH $SH "$PB" ubuntu > /dev/null
ok $([ $? = 0 ] && [ -e "$T/su-ran" ] && [ "$(byte)" = 227 ]; echo $?) "non-root re-execs via su -c and the inner run wrote 0xe3 (env forwarded)"
PATH=$T/bin_su:$PATH $SH "$PB" "it's-bogus" > "$T/err" 2>&1
ok $([ $? = 3 ] && grep -q "unknown request it's-bogus" "$T/err"; echo $?) "su re-exec quotes operands safely (apostrophe survived to bootflag.sh)"
mkdir -p "$T/bin_su9"
cp "$T/bin_su/id" "$T/bin_su9/id"
printf '#!/bin/sh\ntouch "%s/su-ran9"\nexit 9\n' "$T" > "$T/bin_su9/su"; chmod +x "$T/bin_su9/su"
PATH=$T/bin_su9:$PATH $SH "$PB" reset > /dev/null 2>&1
ok $([ $? = 9 ] && [ -e "$T/su-ran9" ] && [ "$(byte)" = 227 ]; echo $?) "su's exit code passes through (rc 9), nothing written"

# non-root with no su anywhere on PATH: clear hint, exit 1, nothing written
mkdir -p "$T/bin_nosu"
cat > "$T/bin_nosu/id" <<F
#!/bin/sh
case "\$1" in -u) echo 501; exit 0 ;; esac
exit 0
F
chmod +x "$T/bin_nosu/id"
out=$(PATH=$T/bin_nosu $SH "$PB" reset 2>&1); rc=$?
ok $([ $rc = 1 ] && echo "$out" | grep -q "su -c piano-boot" && [ "$(byte)" = 227 ]; echo $?) "no su and not root: hint naming su -c, rc $rc, byte untouched"

# missing bootflag.sh next to the wrapper
mkdir -p "$T/alone"; cp "$PB" "$T/alone/piano-boot"
out=$(PATH=$T/bin:$PATH $SH "$T/alone/piano-boot" show 2>&1); rc=$?
ok $([ $rc = 1 ] && echo "$out" | grep -q "no bootflag.sh next to me"; echo $?) "missing bootflag.sh: clear error, rc $rc"

# pass-through of bootflag.sh's own behaviours (root path, mock id)
cp "$T/sdam" "$T/sdam.pt"
$SH "$PB" once-windows > /dev/null 2>&1
ok $([ $? = 3 ] && cmp -s "$T/sdam" "$T/sdam.pt"; echo $?) "reserved once-windows passes through refused (rc 3), nvmem untouched"
out=$($SH "$PB" --dry-run --mock-byte 161 once-ubuntu)
ok $([ "$out" = "flag 0xe3: default macOS, next boot once: Ubuntu" ] && cmp -s "$T/sdam" "$T/sdam.pt"; echo $?) "--dry-run passes through without touching nvmem: $out"
$SH "$PB" bogus-request > /dev/null 2>&1
ok $([ $? = 3 ] && cmp -s "$T/sdam" "$T/sdam.pt"; echo $?) "unknown request passes through refused (rc 3)"
python3 -c "import sys;b=bytearray(open(sys.argv[1],'rb').read());b[0x49]=0xb1;open(sys.argv[1],'wb').write(b)" "$T/sdam"
$SH "$PB" ubuntu > /dev/null 2>&1
ok $([ $? = 3 ] && [ "$(byte)" = 177 ]; echo $?) "a foreign byte 0xb1 is refused (rc 3) and never written"

echo "$([ $fails = 0 ] && echo PASS || echo FAIL): android piano-boot tests, $n checks, $fails failures"
[ $fails = 0 ]
