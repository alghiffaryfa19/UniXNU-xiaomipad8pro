#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# A mock tablet for tooling/pool's host tests: DIR/bin/{diskutil,mount,umount,chflags,id,sw_vers,df} as pool-device.sh and
# pool-install.sh call them. State in $MOCKD: a fixture Data volume in container disk3; the old windows' volumes, OS
# 84581E99... on disk4 and SystemOS 07AD53B3... on disk5 (their raw bytes: $MOCKD/raw-disk4, raw-disk5); a created volume NAME in
# vol-NAME.uuid / vol-NAME.disk with its files in vols/DISK (moved to the mount point while "mounted"); `/`'s volume UUID from root.uuid,
# else $MOCK_ROOT_UUID.
#
#   mock-tablet.sh DIR
set -eu
M=$1
mkdir -p "$M/bin" "$M/vols"
cat > "$M/bin/diskutil" <<'EOF'
#!/bin/bash
M=$MOCKD
DATA_UUID=${MOCK_DATA_UUID:-DA7A0000-0000-4000-8000-000000000001}
OS_OLD=84581E99-85BE-4957-AC53-2947E887B3E4
SYS_OLD=07AD53B3-7565-4004-B574-F45FAC3753FB
kv() { printf '<key>%s</key><string>%s</string>' "$1" "$2"; }
pl() { printf '<?xml version="1.0" encoding="UTF-8"?><plist version="1.0"><dict>%s</dict></plist>\n' "$1"; }
created() { for f in "$M"/vol-*.uuid; do [ -f "$f" ] || continue; n=${f#$M/vol-}; n=${n%.uuid}; echo "$n $(cat "$f") $(cat "$M/vol-$n.disk")"; done; }
lookup() { created | awk -v t="${1#/dev/}" '$2 == t || $3 == t'; }
root=$(cat "$M/root.uuid" 2>/dev/null || echo "$MOCK_ROOT_UUID")
case "$1 $2" in
  "info -plist")
    case "$3" in
      /System/Volumes/Data) pl "$(kv VolumeUUID "$DATA_UUID")$(kv APFSContainerReference disk3)";;
      /) d=disk5s1
         [ "$root" = "$SYS_OLD" ] || d=$(lookup "$root" | awk '{print $3}')
         pl "$(kv VolumeUUID "$root")$(kv DeviceIdentifier "$d")";;
      "$SYS_OLD"|disk5s1|/dev/disk5s1) pl "$(kv VolumeUUID $SYS_OLD)$(kv DeviceIdentifier disk5s1)$(kv VolumeName SystemOS)<key>APFSPhysicalStores</key><array><dict>$(kv APFSPhysicalStore disk5)</dict></array>";;
      "$OS_OLD"|disk4s1|/dev/disk4s1) pl "$(kv VolumeUUID $OS_OLD)$(kv DeviceIdentifier disk4s1)$(kv VolumeName 'Macintosh HD')<key>APFSPhysicalStores</key><array><dict>$(kv APFSPhysicalStore disk4)</dict></array>";;
      *) set -- $(lookup "$3"); [ $# = 3 ] || exit 1
         pl "$(kv VolumeUUID "$2")$(kv DeviceIdentifier "$3")$(kv VolumeName "${MOCK_NEWNAME:-$1}")$(kv APFSContainerReference disk3)";;
    esac;;
  "info $SYS_OLD"|"info $OS_OLD")
    if [ "$root" = "$SYS_OLD" ]; then echo '   Mounted:                   Yes'; else echo '   Mounted:                   No'; fi;;
  "apfs list")
    container_uuid=${MOCK_CONTAINER_UUID:-C0000000-0000-4000-8000-000000000001}
    rows() {
      echo "Data $DATA_UUID disk3s1 Data"
      created
      if [ -n "${MOCK_FOREIGN:-}" ]; then echo "$MOCK_FOREIGN 11111111-2222-3333-4444-555555555555 disk3s8"; fi
    }
    mode=${MOCK_APFS_MODE:-plist}
    if [ "$3" = -plist ]; then
      case "$mode" in plist|malformed) ;; *) exit 1;; esac
      if [ "$mode" = malformed ]; then printf 'broken plist\n'; exit 0; fi
      echo '<?xml version="1.0"?><plist version="1.0"><dict><key>Containers</key><array><dict>'
      kv ContainerReference disk3
      kv APFSContainerUUID "$container_uuid"
      printf '<key>CapacityFree</key><integer>%s</integer><key>Volumes</key><array>\n' "${MOCK_FREE:-200000000000}"
      rows | while read -r n u d role; do
        printf '<dict>%s<key>Roles</key><array>' "$(kv Name "$n")$(kv APFSVolumeUUID "$u")$(kv DeviceIdentifier "$d")"
        [ -z "$role" ] || printf '<string>%s</string>' "$role"
        printf '</array></dict>\n'
      done
      printf '</array></dict></array></dict></plist>\n'
    else
      echo "+-- Container disk3 $container_uuid"
      echo "    Capacity Not Allocated:       ${MOCK_FREE:-200000000000} B"
      rows | while read -r n u d role; do
        if [ "$mode" = header ]; then echo "    +-> Volume $d $u"; else echo "    +-> Volume $d"; fi
        echo "        APFS Volume Disk (Role):   $d (${role:-No specific role})"
        echo "        Name:                      $n (Case-insensitive)"
        [ "$mode" = header ] || echo "        Volume UUID:               $u"
      done
      [ "$mode" != fail ]
    fi;;
  "apfs addVolume")
    [ "$3" = disk3 ] && [ "$6" = -nomount ] && [ $# = 6 ] || { echo "mock: unexpected addVolume $*" >&2; exit 1; }
    case "$5" in PianoSystemOS) d=disk3s9; u=9A0B0C0D-1111-2222-3333-444455556666;; PianoOS) d=disk3s10; u=5E6F7A8B-1111-2222-3333-444455556666;;
      *) echo "mock: unexpected name $5" >&2; exit 1;; esac
    echo "$*" >> "$M/calls"
    echo "$u" > "$M/vol-$5.uuid"; echo "$d" > "$M/vol-$5.disk"; mkdir -p "$M/vols/$d"
    echo "Created new APFS Volume $d";;
  "apfs deleteVolume")
    set -- $(created | awk -v t="$3" '$3 == t'); [ $# = 3 ] || { echo "mock: no volume $*" >&2; exit 1; }
    echo "apfs deleteVolume $3" >> "$M/calls"; rm -f "$M/vol-$1.uuid" "$M/vol-$1.disk"; chmod -R u+w "$M/vols/$3" 2>/dev/null; rm -rf "$M/vols/$3";;
  *) echo "mock diskutil: $*" >&2; exit 1;;
esac
EOF
cat > "$M/bin/sysctl" <<'EOF'
#!/bin/bash
[ "$*" = '-n kern.bootsessionuuid' ] || exit 1
echo "${MOCK_BOOT_UUID:-AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE}"
EOF
cat > "$M/bin/ioreg" <<'EOF'
#!/bin/bash
printf '  |   "owner-systemos-uuid" = <"%s">\n' "${MOCK_CHOSEN_UPPER:-07AD53B3-7565-4004-B574-F45FAC3753FB}"
printf '  |   "root-matching" = <"<dict><key>IOProviderClass</key><string>IOMedia</string><key>IOPropertyMatch</key><dict><key>UUID</key><string>%s</string></dict></dict>">\n' \
    "${MOCK_CHOSEN_LOWER:-84581E99-85BE-4957-AC53-2947E887B3E4}"
EOF
cat > "$M/bin/mount" <<'EOF'
#!/bin/bash
if [ $# = 0 ]; then
    cat "$MOCKD/mounts.txt" 2>/dev/null || printf '/dev/disk4s1 on / (apfs, local, read-only, journaled)\n/dev/disk5s1 on / (apfs, local, read-only, union)\n'
    if [ -s "$MOCKD/mounted" ]; then
        read -r d mnt < "$MOCKD/mounted"
        printf '/dev/%s on %s (apfs, local)\n' "$d" "$mnt"
    fi
    exit 0
fi
echo "mount $*" >> "$MOCKD/calls"
dev=${*: -2:1}; mnt=${*: -1}; d=${dev#/dev/}
[ -d "$MOCKD/vols/$d" ] || { echo "mock mount: no volume $d" >&2; exit 1; }
[ ! -s "$MOCKD/mounted" ] || { echo "mock mount: $(cat "$MOCKD/mounted") is mounted" >&2; exit 1; }
rmdir "$mnt" 2>/dev/null || { echo "mock mount: $mnt is not an empty directory" >&2; exit 1; }
mv "$MOCKD/vols/$d" "$mnt" && printf '%s %s\n' "$d" "$mnt" > "$MOCKD/mounted"
EOF
cat > "$M/bin/umount" <<'EOF'
#!/bin/bash
echo "umount $*" >> "$MOCKD/calls"
[ -s "$MOCKD/mounted" ] || exit 1
read -r d mnt < "$MOCKD/mounted"
mv "$mnt" "$MOCKD/vols/$d" && mkdir "$mnt" && : > "$MOCKD/mounted"
EOF
cat > "$M/bin/df" <<'EOF'
#!/bin/bash
# df -k PATH: / reports its SystemOS's container: the Data container once / runs on a copy, else the 6 GiB window
root=$(cat "$MOCKD/root.uuid" 2>/dev/null || echo "$MOCK_ROOT_UUID")
echo 'Filesystem 1024-blocks Used Available Capacity Mounted on'
case "${*: -1}" in
  /) if [ "$root" = 07AD53B3-7565-4004-B574-F45FAC3753FB ]; then echo "/dev/disk5s1 6291456 3538724 2538724 59% /"
     else echo "/dev/disk3s9 209715200 30000000 ${MOCK_AVAIL_KIB:-190000000} 14% /"; fi;;
  *) echo "/dev/disk3s1 209715200 30000000 ${MOCK_AVAIL_KIB:-190000000} 14% /System/Volumes/Data";;
esac
EOF
printf '#!/bin/sh\necho "chflags $*" >> "$MOCKD/calls"\n[ -n "$MOCK_CHFLAGS_OK" ] || exit 1\n' > "$M/bin/chflags"
printf '#!/bin/sh\necho "${MOCK_UID:-0}"\n' > "$M/bin/id"
printf '#!/bin/sh\necho "${MOCK_VERSION:-27.3}"\n' > "$M/bin/sw_vers"
chmod 755 "$M/bin/"*
