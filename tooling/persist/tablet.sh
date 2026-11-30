#!/bin/sh
# Tablet side of tooling/persist/maint-session.py, run in the Ubuntu release's maintenance RAM image (BusyBox sh, dd, sha256sum,
# wget, nc, od, blkdiscard; Ubuntu's sgdisk, partx, blockdev). The host downloads it to /run/pp/tablet.sh (sha256 checked) and calls
# one subcommand per telnet line. Every subcommand prints key=value lines; nothing writes unless its name says so (copy, write,
# restore, discard, zero, job).
# Devices are found from sysfs every time (LUN 0 = the disk on UFS target 0, partitions by PARTNAME), never assumed.
#   map                                   LUN 0 geometry and partition names, and the slot-A/slot-B boot partitions
#   hash DEV SKIP COUNT [BS]              sha256 of COUNT blocks of BS (default 4096) bytes at block SKIP, page cache dropped first
#   hash-list FILE DEV COLUMN            sha256 of FILE's SRC (1) or DST (2) runs in order, page cache dropped first
#   zero-sha COUNT [BS]                   sha256 of COUNT zero blocks (to tell an all-zero region)
#   peek DEV LBA OFFSET LENGTH            hex of LENGTH bytes at OFFSET in 4096-byte block LBA
#   send DEV SKIP COUNT BS PORT           stream the blocks to the host's TCP PORT (maint-session.py receives and checks);
#                                         fails when the read (dd) or nc fails, both statuses reported (the shell has no pipefail)
#   send-list FILE DEV PORT               FILE's runs streamed as one stream; the same failure rule
#   fetch NAME SHA256 PORT                wget http://HOST:PORT/NAME to /run/pp/NAME and check its sha256
#   file-sha FILE                         sha256 of a file in /run/pp
#   copy DEV SKIP SEEK COUNT              WRITE: dd within DEV, 4096-byte blocks, forward (SEEK < SKIP is safe), conv=notrunc,fsync
#   write FILE DEV SEEK BS                WRITE: dd FILE onto DEV at block SEEK of BS bytes, conv=notrunc,fsync
#   restore NAME DEV SEEK BS PORT         WRITE: stream http://HOST:PORT/NAME (a verified backup) onto DEV at block SEEK;
#                                         fails when wget fails (a short body fails wget through the server's Content-Length)
#   restore-list FILE DEV PORT NAME       WRITE: FILE's runs from the host's NAME@K, at their DST blocks; the same failure rule
#   job NAME SUBCOMMAND...                run a subcommand detached (setsid): /run/pp/NAME.{log,rc}; survives the telnet session
#   job-status NAME                       rc=<exit status> when done, else running=1
#   drop-caches                           sync; echo 3 > /proc/sys/vm/drop_caches (read-backs then come from the medium)
#   rereadpt DEV                          blockdev --rereadpt, else partx -u
#   discard-info NODE                     whether the disk of partition NODE takes discards and which blkdiscard there is
#   discard NODE NAME START SIZE          WRITE: blkdiscard the whole partition NODE, only when NODE is the LUN 0 partition named NAME
#                                         at START with SIZE (512-byte units, sysfs; blockdev too), never a whole disk
#   zero NODE NAME START SIZE             WRITE: zeros over the whole partition NODE (dd from /dev/zero, conv=fsync), the same guard
set -u
export PATH=${PIANO_PATH:-/usr/sbin:/usr/bin:/sbin:/bin}
P=${PIANO_PP_DIR:-/run/pp}   # (PIANO_PP_DIR, PIANO_DEV_DIR, PIANO_PATH and PIANO_HOST_IP only for a host-side test of this script)
DEV=${PIANO_DEV_DIR:-/dev}   # discard and zero only
mkdir -p "$P"
host_ip() { [ -n "${PIANO_HOST_IP:-}" ] || . /etc/piano-network; echo "$PIANO_HOST_IP"; }
die() { echo "error=$*"; exit 1; }
lun0() {
	for b in /sys/block/sd*; do
		[ -e "$b" ] || continue
		case "$(readlink -f "$b/device")" in *1d84000*:0) echo "${b##*/}" ;; esac
	done
}
part_by_name() {   # print the node, start and size (512-byte units) of the partition named $1 (on disk $2, else on any disk)
	for d in /sys/class/block/${2:-sd*}[0-9]*; do
		[ -e "$d/partition" ] || continue
		n=$(sed -n 's/^PARTNAME=//p' "$d/uevent")
		[ "$n" = "$1" ] && echo "${d##*/} $(cat "$d/start") $(cat "$d/size")"
	done
}
part_guard() {   # the whole-partition writes: $1 must be a partition of LUN 0, named $2, at start $3 with size $4 (512-byte units)
	case "$1" in ''|*/*|*[!a-z0-9]*) die "node '$1'" ;; esac
	d=/sys/class/block/$1
	[ -e "$d/partition" ] || die "$1 is not a partition"
	l=$(lun0)
	case "$l" in ''|*[!a-z]*) die "LUN 0 not found or ambiguous: '$l'" ;; esac
	case "$1" in "$l"[0-9]*) ;; *) die "$1 is not a partition of LUN 0 ($l)" ;; esac
	[ "${1#"$l"}" != "" ] && [ -z "$(echo "${1#"$l"}" | tr -d 0-9)" ] || die "$1 is not a partition of LUN 0 ($l)"
	n=$(sed -n 's/^PARTNAME=//p' "$d/uevent")
	[ "$n" = "$2" ] || die "$1 is named '$n', not $2"
	[ "$(cat "$d/start")" = "$3" ] || die "$1 starts at $(cat "$d/start"), not $3"
	[ "$(cat "$d/size")" = "$4" ] || die "$1 has $(cat "$d/size") sectors, not $4"
	if command -v blockdev >/dev/null 2>&1; then
		[ "$(blockdev --getsize64 "$DEV/$1")" = "$(( $4 * 512 ))" ] || die "$DEV/$1 is not $(( $4 * 512 )) bytes"
	fi
	[ "$(grep -c "^$DEV/$1 " /proc/mounts 2>/dev/null)" = "0" ] || [ ! -e /proc/mounts ] || die "$1 is mounted"
}
blkdiscard_tool() {
	if command -v blkdiscard >/dev/null 2>&1; then echo blkdiscard
	elif busybox --list 2>/dev/null | grep -qx blkdiscard; then echo "busybox blkdiscard"
	else echo none; fi
}
cmd=${1:-}; [ $# -gt 0 ] && shift
case $cmd in
map)
	l=$(lun0)
	case "$l" in ''|*[!a-z]*) die "LUN 0 not found or ambiguous: '$l'" ;; esac
	echo "lun0=$l"
	echo "lun0_block_size=$(cat /sys/block/$l/queue/logical_block_size)"
	echo "lun0_bytes=$(blockdev --getsize64 /dev/$l)"
	echo "mounted=$(grep -c '^/dev/sd' /proc/mounts)"
	for n in boot_a boot_b vendor_boot_a init_boot_a linux_rootfs linux_data macos_root macos_data esp \
		macos_root_a macos_root_b macos_store linux_area userdata shared_data; do
		case $n in linux_*|macos_*|esp|userdata) disk=$l ;; *) disk= ;; esac   # LUN 0's own entries only on LUN 0
		set -- $(part_by_name "$n" $disk)
		[ $# -eq 0 ] && { echo "$n=none"; continue; }
		[ $# -ne 3 ] && die "partition name $n is not unique"
		echo "$n=$1 $2 $3"
	done
	;;
hash)   # from the medium: the page cache is dropped first
	sync || die "sync before read-back"
	if [ -z "${PIANO_PP_DIR:-}" ]; then
		{ echo 3 > /proc/sys/vm/drop_caches; } 2>/dev/null || die "drop caches before read-back"
	fi
	if [ -x "$P/maint-fast-io" ]; then
		exec "$P/maint-fast-io" hash "/dev/$1" "$2" "$3" "${4:-4096}"
	fi
	status=$(mktemp "$P/.hash.XXXXXXXX") || die "create read-back status file"
	trap 'rm -f "$status"' 0
	got=$({ dd if="/dev/$1" bs="${4:-4096}" skip="$2" count="$3" 2>/dev/null; echo $? > "$status"; } | sha256sum) || die "read-back SHA-256"
	[ "$(cat "$status")" = 0 ] || die "read-back failed for /dev/$1"
	echo "sha256=${got%% *}"
	;;
zero-sha)
	dd if=/dev/zero bs="${2:-4096}" count="$1" 2>/dev/null | sha256sum | cut -d' ' -f1 | sed 's/^/sha256=/'
	;;
peek)
	dd if="/dev/$1" bs=4096 skip="$2" count=1 2>/dev/null | od -A n -t x1 -v -j "$3" -N "$4" | tr -d ' \n' | sed 's/^/hex=/'
	echo
	;;
send)   # both statuses collected in files: the pipeline's own status would be nc's alone (no pipefail in this shell)
	rm -f "$P/dd.rc" "$P/nc.rc"
	{ dd if="/dev/$1" bs="$4" skip="$2" count="$3" 2>/dev/null; echo $? > "$P/dd.rc"; } | { nc "$(host_ip)" "$5"; echo $? > "$P/nc.rc"; }
	if [ "$(cat "$P/dd.rc" 2>/dev/null)" != "0" ] || [ "$(cat "$P/nc.rc" 2>/dev/null)" != "0" ]; then
		die "send $1+$3: dd rc $(cat "$P/dd.rc" 2>/dev/null), nc rc $(cat "$P/nc.rc" 2>/dev/null)"
	fi
	echo "sent=0"
	;;
fetch)
	tmp=$(mktemp "$P/.fetch.XXXXXXXX") || die "create transfer file"
	trap 'rm -f "$tmp"' 0
	wget -q -O "$tmp" "http://$(host_ip):$3/$1" || die "wget $1"
	got=$(sha256sum "$tmp" | cut -d' ' -f1)
	[ "$got" = "$2" ] || die "$1 sha256 $got, expected $2"
	mv -f "$tmp" "$P/$1" || die "publish $1"
	echo "fetched=$1 sha256=$got bytes=$(wc -c < "$P/$1")"
	;;
file-sha)
	echo "sha256=$(sha256sum "$P/$1" | cut -d' ' -f1)"
	;;
copy)
	dd if="/dev/$1" of="/dev/$1" bs=4096 skip="$2" seek="$3" count="$4" conv=notrunc,fsync 2>"$P/dd.err" || { cat "$P/dd.err"; die "dd copy"; }
	tail -1 "$P/dd.err"; echo "copied=$4"
	;;
copy-list)   # FILE DEV: FILE's lines "SRC DST COUNT" (4096-byte blocks of /dev/DEV), each run copied, then one sync
	[ -f "$P/$1" ] || die "no $1"
	n=0
	while read -r s d c || [ -n "$s" ]; do   # the || takes a last line with no final newline too
		dd if="/dev/$2" of="/dev/$2" bs=4096 skip="$s" seek="$d" count="$c" conv=notrunc 2>"$P/dd.err" || { cat "$P/dd.err"; die "dd copy-list"; }
		n=$((n + c))
	done < "$P/$1"
	sync
	echo "copied=$n"
	;;
hash-list)   # FILE DEV COLUMN: the SHA-256 of FILE's runs read from the medium in order (COLUMN 1: the SRC blocks, 2: the DST blocks)
	[ -f "$P/$1" ] || die "no $1"
	cache_rc=0
	sync || cache_rc=1
	if [ -z "${PIANO_PP_DIR:-}" ]; then
		{ echo 3 > /proc/sys/vm/drop_caches; } 2>/dev/null || cache_rc=1
	fi
	if [ -x "$P/maint-fast-io" ]; then
		[ "$cache_rc" = 0 ] || die "sync or drop caches before read-back"
		exec "$P/maint-fast-io" hash-list "$P/$1" "/dev/$2" "$3"
	fi
	while read -r s d c || [ -n "$s" ]; do
		if [ "$3" = 1 ]; then at=$s; else at=$d; fi
		dd if="/dev/$2" bs=4096 skip="$at" count="$c" 2>/dev/null
	done < "$P/$1" | sha256sum | cut -d' ' -f1 | sed 's/^/sha256=/'
	;;
send-list)   # FILE DEV PORT: FILE's runs (column 1: the SRC blocks, COUNT) read from /dev/DEV in order, one stream to the host
	[ -f "$P/$1" ] || die "no $1"
	rm -f "$P/dd.rc" "$P/nc.rc"
	while read -r s d c || [ -n "$s" ]; do
		{ dd if="/dev/$2" bs=4096 skip="$s" count="$c" 2>/dev/null; echo $? >> "$P/dd.rc"; }
	done < "$P/$1" | { nc "$(host_ip)" "$3"; echo $? > "$P/nc.rc"; }
	if grep -qv '^0$' "$P/dd.rc" 2>/dev/null || [ "$(cat "$P/nc.rc" 2>/dev/null)" != "0" ]; then
		die "send-list: dd rcs '$(tr '\n' ' ' < "$P/dd.rc" 2>/dev/null)', nc rc $(cat "$P/nc.rc" 2>/dev/null)"
	fi
	echo "sent=0"
	;;
restore-list)   # FILE DEV PORT NAME: run K of FILE from the host's NAME@K, written at its DST blocks (column 2) of /dev/DEV; one sync
	[ -f "$P/$1" ] || die "no $1"
	k=0; n=0
	while read -r s d c || [ -n "$s" ]; do
		rm -f "$P/wget.rc"
		{ wget -q -O - "http://$(host_ip):$3/$4@$k" || echo $? > "$P/wget.rc"; } | dd of="/dev/$2" bs=4096 seek="$d" conv=notrunc 2>"$P/dd.err" || { cat "$P/dd.err"; die "restore-list run $k: dd"; }
		if [ -s "$P/wget.rc" ]; then die "restore-list run $k: $4@$k: wget rc $(cat "$P/wget.rc")"; fi
		k=$((k + 1)); n=$((n + c))
	done < "$P/$1"
	sync
	echo "restored=$n"
	;;
write)
	dd if="$P/$1" of="/dev/$2" bs="$4" seek="$3" conv=notrunc,fsync 2>"$P/dd.err" || { cat "$P/dd.err"; die "dd write"; }
	tail -1 "$P/dd.err"; echo "written=$1"
	;;
restore)
	rm -f "$P/wget.rc"
	{ wget -q -O - "http://$(host_ip):$5/$1" || echo $? > "$P/wget.rc"; } | dd of="/dev/$2" bs="$4" seek="$3" conv=notrunc,fsync 2>"$P/dd.err" || { cat "$P/dd.err"; die "restore $1: dd"; }
	if [ -s "$P/wget.rc" ]; then die "restore $1: wget rc $(cat "$P/wget.rc")"; fi
	tail -1 "$P/dd.err"; echo "restored=$1"
	;;
job)
	name=$1; shift
	rm -f "$P/$name.rc" "$P/$name.log"
	setsid sh -c '
		folder=$1; name=$2; shift 2
		sh "$folder/tablet.sh" "$@"; rc=$?
		printf "%s\n" "$rc" > "$folder/$name.rc.new" && mv -f "$folder/$name.rc.new" "$folder/$name.rc"
	' sh "$P" "$name" "$@" > "$P/$name.log" 2>&1 < /dev/null &
	echo "started=$name"
	;;
job-status)
	if [ -f "$P/$1.rc" ]; then echo "rc=$(cat "$P/$1.rc")"; cat "$P/$1.log"; else echo "running=1"; fi
	;;
drop-caches)
	sync; echo 3 > /proc/sys/vm/drop_caches; echo "dropped=1"
	;;
rereadpt)
	blockdev --rereadpt "/dev/$1" 2>/dev/null && echo "reread=blockdev" || { partx -u "/dev/$1" && echo "reread=partx"; }
	;;
discard-info)
	l=$(lun0)
	q=/sys/block/$l/queue
	max=$(cat "$q/discard_max_bytes" 2>/dev/null || echo 0)
	tool=$(blkdiscard_tool)
	echo "discard_max_bytes=$max"
	echo "discard_granularity=$(cat "$q/discard_granularity" 2>/dev/null || echo 0)"
	echo "tool=$(echo "$tool" | tr ' ' '-')"
	[ "$max" != "0" ] && [ "$tool" != "none" ] && echo "discard=1" || echo "discard=0"
	;;
discard)   # the whole partition: the host reads it back and zeroes it when the device does not read zeros after a discard
	part_guard "$@"
	tool=$(blkdiscard_tool)
	[ "$tool" != none ] || die "no blkdiscard"
	sync
	$tool "$DEV/$1" 2>"$P/discard.err" || { cat "$P/discard.err"; die "blkdiscard $1"; }
	sync; { echo 3 > /proc/sys/vm/drop_caches; } 2>/dev/null
	echo "discarded=$1 bytes=$(( $4 * 512 )) tool=$(echo "$tool" | tr ' ' '-')"
	;;
zero)
	part_guard "$@"
	bytes=$(( $4 * 512 ))
	if [ $(( bytes % 1048576 )) -eq 0 ]; then bs=1048576; else bs=4096; fi
	[ $(( bytes % bs )) -eq 0 ] || die "$1: $bytes bytes are no whole number of 4096-byte blocks"
	dd if=/dev/zero of="$DEV/$1" bs=$bs count=$(( bytes / bs )) conv=notrunc,fsync 2>"$P/dd.err" || { cat "$P/dd.err"; die "dd zero $1"; }
	sync; { echo 3 > /proc/sys/vm/drop_caches; } 2>/dev/null
	tail -1 "$P/dd.err"; echo "zeroed=$1 bytes=$bytes"
	;;
*)
	die "usage: tablet.sh map|hash|zero-sha|peek|send|fetch|file-sha|copy|copy-list|hash-list|send-list|restore-list|write|restore|job|job-status|drop-caches|rereadpt|discard-info|discard|zero"
	;;
esac
