#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of tooling/pool/pool-device.sh against a mock tablet (tooling/pool/mock-tablet.sh: no root, no disk, no tablet), both
# volumes (os, systemos): the real aa and pool-manifest on two small made-up trees. Every refusal of preflight, the idempotent steps,
# a tampered copy refused by verify, the fstab block added once and given back byte for byte, undo refused while / runs on a copy and
# never touching a volume it did not make. The SystemOS inode floor: ino-advance (the real binary) refuses anything but the mount
# root of the device it is given (a real APFS image, attached without root, when hdiutil can); the floor max(POOL_SYSTEMOS_INO_FLOOR,
# os_max_ino + 250000) handed to it; the disjoint-inode gate fails on a colliding copy and passes on a disjoint one.
#
#   test-pool-device.sh [--keep]
set -u
D=$(cd "$(dirname "$0")/../.." && pwd)
P=$D/tooling/pool/pool-device.sh
T=$(mktemp -d /tmp/pool-dev-test.XXXXXX)
[ "${1:-}" = --keep ] || trap 'chmod -R u+w "$T" 2>/dev/null; rm -rf "$T"' EXIT
TOOL=$T/pool-manifest
bash "$D/tooling/pool/build-pool-manifest.sh" "$TOOL" > /dev/null || exit 1
fails=0
check() { if [ "$1" = 0 ]; then echo "  ok    $2"; else echo "  FAIL  $2"; fails=$((fails + 1)); fi; }
OS_OLD=84581E99-85BE-4957-AC53-2947E887B3E4
SYS_OLD=07AD53B3-7565-4004-B574-F45FAC3753FB
M=$T/mock
W=$T/work
mkdir -p "$W/os" "$W/systemos"
bash "$D/tooling/pool/mock-tablet.sh" "$M"
cp "$TOOL" "$W/pool-manifest"
INO=$T/ino-advance
# ino-advance as pool-device.sh calls it, on the mock (no real mount): the arguments checked and logged, the counter "moved" to TARGET
cat > "$W/ino-advance" <<'EOF'
#!/bin/bash
[ $# = 0 ] && { echo 'usage: ino-advance DIR TARGET DEVICE [MAX]' >&2; exit 2; }
echo "ino-advance $*" >> "$MOCKD/calls"
[ -z "${MOCK_INO_REFUSE:-}" ] || { echo "refused: $1 is not the mount root of $3" >&2; exit 1; }
[ $# = 3 ] && [ -d "$1" ] && [[ "$2" =~ ^[0-9]+$ ]] && [ "$(cat "$MOCKD/mounted" 2>/dev/null)" = "${3#/dev/} $1" ] || exit 1
echo "INO_ADVANCE_DONE creates=1 last_ino=${MOCK_INO_LAST:-$2} seconds=0"
EOF
chmod 755 "$W/ino-advance"
# -- two small volumes, their archives and manifests (as make-volume-archive.sh makes them) ---------------------------------------
mkvol() {   # VOL OLD_UUID RAWDISK
    local s=$T/src-$1
    mkdir -p "$s/usr/lib" "$s/System/Library"
    for i in 1 2 3; do head -c $((i * 5000)) /dev/urandom > "$s/usr/lib/lib$i.dylib"; done
    echo strings > "$s/System/Library/Localizable.strings"; echo dict > "$s/System/Library/Localizable.stringsdict"
    ln "$s/usr/lib/lib1.dylib" "$s/usr/lib/lib1-link.dylib"
    ln -s lib2.dylib "$s/usr/lib/libalias.dylib"
    xattr -w com.example.a "$1" "$s/usr/lib/lib3.dylib"
    "$TOOL" "$s" > "$W/$1/expected.manifest"
    aa archive -d "$s" -o "$W/$1/volume.aar" -include-field attr,xat,acl,sh2
    head -c 1048576 /dev/urandom > "$M/raw-$3"
    printf 'archive_sha256=%s\nmanifest_file_sha256=%s\nsource_sha256=%s\nsource_volume_uuid=%s\nsource_personality=APFS\nfamilies=\n' \
        "$(shasum -a 256 "$W/$1/volume.aar" | awk '{print $1}')" "$(shasum -a 256 "$W/$1/expected.manifest" | awk '{print $1}')" \
        "$(shasum -a 256 "$M/raw-$3" | awk '{print $1}')" "$2" > "$W/$1/archive.env"
}
mkvol os "$OS_OLD" disk4
mkvol systemos "$SYS_OLD" disk5
export MOCKD=$M POOL_DISKUTIL=$M/bin/diskutil POOL_MOUNT=$M/bin/mount POOL_UMOUNT=$M/bin/umount POOL_CHFLAGS=$M/bin/chflags
export POOL_ID=$M/bin/id POOL_SWVERS=$M/bin/sw_vers POOL_FSTAB=$T/fstab POOL_RAWDEV_PREFIX=$M/raw- MOCK_ROOT_UUID=$SYS_OLD
export POOL_SYSCTL=$M/bin/sysctl POOL_IOREG=$M/bin/ioreg
export POOL_DATA_UUID=DA7A0000-0000-4000-8000-000000000001
printf 'LABEL=Owner none hfs rw,noauto\n' > "$POOL_FSTAB"
FSTAB0=$(shasum -a 256 "$POOL_FSTAB" | awk '{print $1}')
run() { bash "$P" "$1" "$W" ${2:+"$2"} > "$T/last.log" 2>&1; }
refused() {   # VOL WHY ENV...: preflight of VOL with ENV refuses, saying WHY
    local vol=$1 why=$2; shift 2
    env "$@" bash "$P" preflight "$W" "$vol" > "$T/last.log" 2>&1; local rc=$?
    [ $rc != 0 ] && grep -q "$why" "$T/last.log"; check $? "preflight $vol refuses: $why"
}
echo '== pool-device.sh against a mock tablet (os + systemos)'
bash "$P" preflight "$W" > "$T/last.log" 2>&1; [ $? = 2 ]; check $? 'a volume step without os|systemos: usage'
refused os 'not root' MOCK_UID=501
refused os 'not macOS 27.3' MOCK_VERSION=27.2
refused os 'set POOL_DATA_UUID' POOL_DATA_UUID=
refused os 'not the owner.s Data' MOCK_DATA_UUID=00000000-0000-0000-0000-000000000000
refused os 'bytes free' MOCK_FREE=1000
refused os 'unknown origin' MOCK_FOREIGN=PianoOS
refused systemos 'unknown origin' MOCK_FOREIGN=PianoSystemOS
refused systemos 'not a number' POOL_SYSTEMOS_INO_FLOOR=2e6
mv "$W/ino-advance" "$T/ino-advance-mock"; refused systemos 'no .*ino-advance'; mv "$T/ino-advance-mock" "$W/ino-advance"
refused os 'cannot list the Data container' MOCK_APFS_MODE=fail
refused os 'cannot list the Data container' MOCK_APFS_MODE=malformed
refused os 'unknown origin' MOCK_APFS_MODE=header MOCK_FOREIGN=PianoOS
refused os 'boot the old entry' MOCK_ROOT_UUID=AAAAAAAA-0000-0000-0000-000000000000
cp "$M/raw-disk4" "$M/raw-good"; printf 'x' | dd of="$M/raw-disk4" bs=1 seek=7 conv=notrunc 2>/dev/null
refused os 'make the archive from this window' POOL_CHECK_WINDOW=1
cp "$M/raw-good" "$M/raw-disk4"
cp "$W/systemos/volume.aar" "$T/aar-good"; printf 'x' >> "$W/systemos/volume.aar"
refused systemos 'volume.aar hashes to'
cp "$T/aar-good" "$W/systemos/volume.aar"
cp "$W/os/archive.env" "$T/env-good"; sed -i '' "s/^source_volume_uuid=.*/source_volume_uuid=$SYS_OLD/" "$W/os/archive.env"
refused os 'the os archive is of volume'
cp "$T/env-good" "$W/os/archive.env"
run create os; [ $? != 0 ] && grep -q 'preflight has not passed' "$T/last.log"; check $? 'create refused before preflight'
MOCK_APFS_MODE=legacy run preflight os; check $? 'legacy UUID lines work when the plist command is unavailable'
MOCK_APFS_MODE=header run preflight os; check $? '27.3 UUID headers work when the plist command is unavailable'
run preflight os; check $? 'preflight os (the OS window = its archive source)'
run preflight systemos; check $? 'preflight systemos'
grep -q '^os_window_check=live$' "$W/state.env"; check $? 'preflight: the raw window read off (R1a/R1b instead), recorded'
run create os; [ $? != 0 ] && grep -q 'R1b: no accepted live comparison' "$T/last.log"; check $? 'create refused without the R1b verdict'
run live; [ $? != 0 ] && grep -q 'no live-paths.txt' "$T/last.log"; check $? 'live refused without the host list'
awk -F'\t' 'NF == 14 { print "s\t" $1 }' "$W/systemos/expected.manifest" > "$W/live-paths.txt"
"$M/bin/mount" > "$W/live-mounts.txt"
"$M/bin/sysctl" -n kern.bootsessionuuid > "$W/live-boot.txt"
POOL_LIVE_ROOT=$T/src-systemos run live; check $? 'live: the listed paths read through the live root'
grep -q '^# entries .* missing 0 .* errors 0$' "$W/live.txt" && [ "$(sed -n 's/^live_sha256=//p' "$W/state.env")" = "$(shasum -a 256 "$W/live.txt" | awk '{print $1}')" ]
check $? 'live: live.txt complete, its sha256 in the state'
python3 "$D/tooling/pool/pool-live-check.py" compare --systemos "$W/systemos/expected.manifest" --os /dev/null --mounts "$W/live-mounts.txt" --list "$W/live-paths.txt" --live "$W/live.txt" > /dev/null 2>&1
[ $? = 2 ]; check $? 'the comparator refuses an incomplete OS manifest (VOID)'
bash "$P" accept-live "$W" 0000000000000000000000000000000000000000000000000000000000000000 > "$T/last.log" 2>&1; [ $? != 0 ] && grep -q 'the verdict is for' "$T/last.log"
check $? 'accept-live refuses a verdict for another live output'
printf 'devfs on /dev (devfs)\n' > "$M/mounts.txt"; run live; [ $? != 0 ] && grep -q 'not the ones the list was made from' "$T/last.log"
check $? 'live refused when the mounts changed since the list'
rm -f "$M/mounts.txt"; POOL_LIVE_ROOT=$T/src-systemos run live
bash "$P" accept-live "$W" "$(shasum -a 256 "$W/live.txt" | awk '{print $1}')" > "$T/last.log" 2>&1; check $? 'accept-live for exactly that live.txt'
MOCK_APFS_MODE=fail run create os; [ $? != 0 ] && grep -q 'cannot list the Data container' "$T/last.log" &&
    ! grep -q addVolume "$M/calls"
check $? 'create refuses a failed APFS list even if diskutil emitted volume rows'
MOCK_CONTAINER_UUID=F0000000-0000-4000-8000-000000000001 run create os
[ $? != 0 ] && grep -q 'Data container UUID changed' "$T/last.log"; check $? 'create refuses a different Data container UUID'
MOCK_APFS_MODE=header run create os; check $? 'create os using 27.3 UUID headers'
run create systemos; check $? 'create systemos'
grep -q 'apfs addVolume disk3 APFS PianoOS -nomount' "$M/calls" && grep -q 'apfs addVolume disk3 APFS PianoSystemOS -nomount' "$M/calls"
check $? 'create: addVolume PianoOS and PianoSystemOS on the Data container, no -role'
run create os; [ $? = 0 ] && [ "$(grep -c addVolume "$M/calls")" = 2 ]; check $? 'create again: no third addVolume'
run fstab; [ $? != 0 ] && grep -q 'both copies verified first' "$T/last.log"; check $? 'fstab refused before both are verified'
run extract systemos; [ $? != 0 ] && grep -q 'verify os first' "$T/last.log" && ! grep -q '^ino-advance' "$M/calls"
check $? 'extract systemos refused before os is verified (no inode floor yet)'
run extract os; [ $? != 0 ] && grep -q 'SF_RESTRICTED cannot be set' "$T/last.log"; check $? 'extract refuses when SF_RESTRICTED cannot be set'
export POOL_ACCEPT_UNRESTRICTED=1
printf '#!/bin/sh\nexit 1\n' > "$T/umount-fails"
chmod +x "$T/umount-fails"
POOL_UMOUNT=$T/umount-fails run extract os; [ $? != 0 ] && ! grep -qx 'os_extracted=yes' "$W/state.env"
check $? 'extract refuses to certify a volume it could not unmount'
"$M/bin/umount" "$W/mnt" || exit 1
run extract os; check $? 'extract os (POOL_ACCEPT_UNRESTRICTED=1)'
run verify os; check $? 'verify os'
osmax=$(sed -n 's/^os_max_ino=//p' "$W/state.env")
[[ "$osmax" =~ ^[0-9]+$ ]] && [ "$osmax" = "$(find "$M/vols/disk3s10" -xdev ! -name .fseventsd -print0 | xargs -0 stat -f %i | sort -n | tail -1)" ]
check $? "verify os records os_max_ino, the copy's highest inode ($osmax)"
MOCK_INO_REFUSE=1 run extract systemos; [ $? != 0 ] && grep -q 'ino-advance to' "$T/last.log" && ! grep -qx 'systemos_extracted=yes' "$W/state.env" &&
    [ -z "$(ls "$M/vols/disk3s9")" ]
check $? 'extract systemos refused when ino-advance refuses (nothing extracted)'
MOCK_INO_LAST=5 run extract systemos; [ $? != 0 ] && grep -q 'did not pass the floor' "$T/last.log"; check $? 'extract systemos refused when the counter stays below the floor'
want=$(( osmax + 250000 )); [ "$want" -ge 2000000 ] || want=2000000
run extract systemos; check $? 'extract systemos'
[ "$(sed -n 's/^systemos_ino_floor=//p' "$W/state.env")" = "$want" ] &&
    [ "$(grep '^ino-advance' "$M/calls" | tail -1)" = "ino-advance $W/mnt $((want + 1)) /dev/disk3s9" ]
check $? "the floor max(2000000, os_max_ino + 250000) = $want, ino-advance to floor+1 on the copy's mount root"
run verify systemos; check $? 'verify systemos'
smin=$(sed -n 's/^systemos_min_ino=//p' "$W/state.env"); [[ "$smin" =~ ^[0-9]+$ ]] && [ "$smin" -gt "$osmax" ]
check $? "the disjoint-inode gate passes: systemos_min_ino $smin > os_max_ino $osmax"
grep -q '^os_restricted_settable=no' "$W/state.env" && grep -q '^systemos_verified=yes' "$W/state.env"; check $? 'state: both volumes, the relaxation recorded'
[ -f "$M/vols/disk3s10/System/Library/Localizable.stringsdict" ] && xattr -p com.example.a "$M/vols/disk3s9/usr/lib/lib3.dylib" | grep -qx systemos
check $? 'each copy holds its own volume (os on disk3s10, systemos on disk3s9)'
run fstab; check $? 'fstab'
sed -i '' '/^fstab=yes$/d' "$W/state.env"
run fstab; [ $? = 0 ] && [ "$(grep -c 'apfs ro,noauto$' "$POOL_FSTAB")" = 4 ]; check $? 'fstab again: still four lines'
grep -qx 'fstab=yes' "$W/state.env"; check $? 'fstab retry restores the state marker after an interrupted run'
grep -q '^LABEL=Owner' "$POOL_FSTAB" && grep -q "^UUID=$OS_OLD none apfs ro,noauto$" "$POOL_FSTAB"; check $? 'fstab: the owner line kept, the old windows noauto'
chmod u+w "$M/vols/disk3s10/usr/lib/lib2.dylib" 2>/dev/null; printf 'x' | dd of="$M/vols/disk3s10/usr/lib/lib2.dylib" bs=1 seek=10 conv=notrunc 2>/dev/null
run verify os; [ $? != 0 ] && grep -q 'data 1' "$W/os-verify.txt"; check $? 'verify refuses a changed byte'
! grep -qx 'os_verified=yes' "$W/state.env"; check $? 'a failed recheck invalidates the previous verification'
run extract os && run verify os; check $? 'extract + verify again: equal'
# a colliding pair: the System copy made again from nothing after the SystemOS copy, so its inodes pass the SystemOS copy's
chmod -R u+w "$M/vols/disk3s10"; rm -rf "$M/vols/disk3s10/"* "$M/vols/disk3s10/".[!.]* 2>/dev/null
run extract os && run verify os; check $? 'the System copy made again from nothing'
osmax=$(sed -n 's/^os_max_ino=//p' "$W/state.env"); [ "$osmax" -gt "$smin" ]; check $? "its highest inode $osmax now passes the SystemOS copy's lowest $smin"
run verify systemos; [ $? != 0 ] && grep -q 'inode collision' "$T/last.log" && grep -qx 'systemos_verified=no' "$W/state.env"
check $? 'verify systemos: the disjoint-inode gate fails on the colliding copy'
run fstab; [ $? != 0 ] && grep -q 'both copies verified first' "$T/last.log"; check $? 'fstab refused after the gate failed'
printf 'systemos_verified=yes\n' >> "$W/state.env"
run fstab; [ $? != 0 ] && grep -q 'not above the System copy' "$T/last.log"; check $? 'fstab rechecks the recorded inodes itself'
chmod -R u+w "$M/vols/disk3s9"; rm -rf "$M/vols/disk3s9/"* "$M/vols/disk3s9/".[!.]* 2>/dev/null
big=$(( osmax + 1000000000 ))
POOL_SYSTEMOS_INO_FLOOR=$big run extract systemos && [ "$(sed -n 's/^systemos_ino_floor=//p' "$W/state.env")" = "$big" ] &&
    [ "$(grep '^ino-advance' "$M/calls" | tail -1)" = "ino-advance $W/mnt $((big + 1)) /dev/disk3s9" ]
check $? 'a POOL_SYSTEMOS_INO_FLOOR above os_max_ino + 250000 is the floor'
run verify systemos && run fstab; check $? 'the SystemOS copy made again: disjoint, verified, fstab'
MOCK_ROOT_UUID=9A0B0C0D-1111-2222-3333-444455556666 bash "$P" undo "$W" > "$T/last.log" 2>&1; [ $? != 0 ] && grep -q 'boot macos-27.3 first' "$T/last.log"
check $? 'undo refused while / runs on the copy'
MOCK_ROOT_UUID=9A0B0C0D-1111-2222-3333-444455556666 bash "$P" extract "$W" os > "$T/last.log" 2>&1; [ $? != 0 ] && grep -q 'never written while booted' "$T/last.log"
check $? 'extract refused while / runs on a copy'
MOCK_ROOT_UUID= run extract os; [ $? != 0 ] && grep -q 'cannot identify the root volume' "$T/last.log"
check $? 'extract refuses when the root volume cannot be identified'
MOCK_ROOT_UUID= run undo; [ $? != 0 ] && grep -q 'cannot identify the root volume' "$T/last.log" &&
    [ -f "$M/vol-PianoOS.uuid" ] && [ -f "$M/vol-PianoSystemOS.uuid" ]
check $? 'undo preserves both volumes when the root volume cannot be identified'
MOCK_NEWNAME=Other bash "$P" undo "$W" > "$T/last.log" 2>&1; [ $? != 0 ] && grep -q 'not deleted' "$T/last.log" && [ -f "$M/vol-PianoOS.uuid" ]
check $? 'undo refuses a volume whose name is not its own'
MOCK_APFS_MODE=fail run undo; [ $? != 0 ] && [ -f "$M/vol-PianoOS.uuid" ] && grep -Fq 'piano-pool T-20' "$POOL_FSTAB"
check $? 'undo keeps copies and the fstab block when the listing fails'
run undo; check $? 'undo'
[ ! -f "$M/vol-PianoOS.uuid" ] && [ ! -f "$M/vol-PianoSystemOS.uuid" ] && grep -q 'apfs deleteVolume disk3s9' "$M/calls" && grep -q 'apfs deleteVolume disk3s10' "$M/calls"
check $? 'undo: deleteVolume of the two tool volumes'
[ "$(shasum -a 256 "$POOL_FSTAB" | awk '{print $1}')" = "$FSTAB0" ]; check $? 'undo: fstab byte for byte as before'
run undo; check $? 'undo again: nothing to do'
! grep -qE 'deleteVolume disk3s1$|deleteVolume disk[45]|addVolume.*-role' "$M/calls"; check $? 'never the Data volume, never an old window, never a role'
echo '== ino-advance (the real binary)'
"$INO" > "$T/last.log" 2>&1; [ $? = 2 ] && grep -q '^usage: ino-advance' "$T/last.log"; check $? 'ino-advance: usage'
"$INO" "$T" 10 /dev/disk3s9 > "$T/last.log" 2>&1; [ $? = 1 ] && grep -q '^refused: .* not the mount root of /dev/disk3s9' "$T/last.log"
check $? 'ino-advance refuses a folder that is not a mount root'
IMG=$T/ino.sparseimage
if hdiutil create -size 64m -type SPARSE -fs APFS -volname InoTest "$IMG" > /dev/null 2>&1 &&
    att=$(hdiutil attach -nobrowse -mountrandom "$T" "$IMG" 2>/dev/null); then
    dev=$(awk -F '\t' '$NF ~ /^\// { sub(/[ \t]+$/, "", $1); print $1; exit }' <<< "$att")
    mnt=$(awk -F '\t' '$NF ~ /^\// { print $NF; exit }' <<< "$att")
    whole=$(awk '$1 ~ /^\/dev\/disk[0-9]+$/ {print $1; exit}' <<< "$att")
    mkdir -p "$mnt/sub"
    "$INO" "$mnt/sub" 100 "$dev" > "$T/last.log" 2>&1; [ $? = 1 ] && grep -q '^refused' "$T/last.log"; check $? 'ino-advance refuses a subfolder of the volume'
    "$INO" "$mnt" 100 /dev/disk3s9 > "$T/last.log" 2>&1; [ $? = 1 ] && grep -q '^refused' "$T/last.log"; check $? 'ino-advance refuses another device name'
    "$INO" "$mnt" 5000 "$dev" 3 > "$T/last.log" 2>&1; [ $? = 1 ] && grep -q 'stopped at max 3' "$T/last.log"; check $? 'ino-advance stops at MAX'
    out=$("$INO" "$mnt" 5000 "$dev" 2>&1); last=$(sed -n 's/^INO_ADVANCE_DONE .*last_ino=\([0-9]*\).*/\1/p' <<< "$out")
    : > "$mnt/next"; next=$(stat -f %i "$mnt/next")
    [ -n "$last" ] && [ "$last" -ge 5000 ] && [ "$next" -gt "$last" ] && [ ! -e "$mnt/.ino-advance-tmp" ]
    check $? "ino-advance on the mount root: last ino ${last:-?} >= 5000, the next file $next above it, nothing left behind"
    hdiutil detach "${whole:-$dev}" > /dev/null 2>&1 || hdiutil detach -force "${whole:-$dev}" > /dev/null 2>&1
else
    echo '  SKIP  ino-advance on a real APFS mount root (hdiutil attach unavailable here)'
fi
echo "$([ $fails = 0 ] && echo PASS || echo FAIL): $fails failure(s)"
exit $([ $fails = 0 ] && echo 0 || echo 1)
