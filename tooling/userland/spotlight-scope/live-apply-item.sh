#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One Data-resident snapshot for both stores. --first-boot consumes the same
# transaction once, including an explicit revert. PIANO_USERLAND_ROOT is a
# scratch root for host tests; all service and diagnostic tools are rooted too.
set -eu
umask 077
export LC_ALL=C
root=${PIANO_USERLAND_ROOT:-}
if [ -z "$root" ]; then
    PATH=/usr/bin:/bin:/usr/sbin:/sbin
    export PATH
    [ "$(id -u)" = 0 ] || { echo 'Run as root on the tablet.' >&2; exit 1; }
else
    # Resolve the fixture root before deriving any service tool paths.
    root=$(cd "$root" && pwd -P)
    [ "$root" != / ] || { echo 'A fixture root must be separate from /.' >&2; exit 1; }
fi
base=$root/private/var/piano/live-backups
copied=$root/private/var/db/Spotlight-V100/CopiedVolumes
data=$root/System/Volumes/Data/.Spotlight-V100/VolumeConfiguration.plist
boot_paths='/Users /Applications /private/var /Volumes /System/Volumes/Data /private/var/ngpu /private/var/piano'
data_paths='/private/var /.Spotlight-V100 /.fseventsd'
mode=${1:-apply}

die() { echo "spotlight-scope: $*" >&2; exit 1; }
case "$mode:$#" in
    apply:0|--first-boot:1|--revert:2) ;;
    *) die 'usage: live-apply-item.sh [--first-boot] or live-revert-item.sh BACKUP' ;;
esac

safe_path() {
    cursor=$1
    while [ "$cursor" != "$root" ] && [ -n "$cursor" ]; do
        [ ! -L "$cursor" ] || die "symlink at $cursor"
        cursor=${cursor%/*}
    done
}

plain() {
    safe_path "$1"
    [ -f "$1" ] && [ "$(stat -f %l "$1")" = 1 ] || die "expected a regular file at $1"
}

valid_uuid() {
    case "$1" in *[![:xdigit:]-]*) return 1 ;; esac
    printf '%s\n' "$1" | grep -Eq '^[[:xdigit:]]{8}(-[[:xdigit:]]{4}){3}-[[:xdigit:]]{12}$'
}

boot_directory() {
    safe_path "$copied"
    [ -d "$copied" ] || die "missing copied-volume directory: $copied"
    uuid=''
    if info=$("$root/usr/sbin/diskutil" info -plist / 2>/dev/null) &&
       printf '%s\n' "$info" | plutil -type VolumeUUID - >/dev/null 2>&1; then
        uuid=$(printf '%s\n' "$info" | plutil -extract VolumeUUID raw -expect string -o - -) ||
            die 'diskutil returned no usable root VolumeUUID'
        valid_uuid "$uuid" || die 'invalid root VolumeUUID'
        uuid=$(printf '%s' "$uuid" | tr '[:lower:]' '[:upper:]')
    fi
    selected=''
    for candidate in "$copied"/* "$copied"/.[!.]* "$copied"/..?*; do
        [ -d "$candidate" ] || continue
        name=${candidate##*/}
        if [ -n "$uuid" ]; then
            [ "$(printf '%s' "$name" | tr '[:lower:]' '[:upper:]')" = "$uuid" ] || continue
        fi
        [ -z "$selected" ] || die "ambiguous boot-volume directories in $copied"
        valid_uuid "$name" || die "unexpected copied-volume name: $name"
        selected=$candidate
    done
    [ -n "$selected" ] || die "no copied volume matching ${uuid:-/} in $copied"
    safe_path "$selected"
    printf '%s\n' "$selected"
}

diagnostics() {
    echo "== $1: mdutil -s -a"
    "$root/usr/bin/mdutil" -s -a || echo 'mdutil status unavailable' >&2
    for volume in / /System/Volumes/Data; do
        echo "== $1: mdutil -P $volume"
        "$root/usr/bin/mdutil" -P "$volume" || echo "mdutil -P unavailable for $volume" >&2
    done
    echo "== $1: %CPU TIME COMMAND"
    "$root/bin/ps" -arcwwxo %cpu,time,comm | awk '$NF ~ /(^|\/)(mds|mds_stores|mdworker_shared)$/'
}

restart() { "$root/bin/launchctl" kickstart -k system/com.apple.metadata.mds; }

# Both captures show integer APFS, UUID and volume-role predicates. The
# escaped dots name single keys inside the Creation_Predicates dictionary.
scope() {
    plist=$1 wanted=$2
    if [ "$wanted" = "$boot_paths" ]; then rootfs=1; else rootfs=0; fi
    for key in 'fstype\.apfs' 'has\.uuid' 'is\.rootfs' 'is\.iseffectiverootfs' 'is\.bootablevolume' 'is\.readonly'; do
        case "$key" in is*) expected=$rootfs ;; *) expected=1 ;; esac
        value=$(plutil -extract "Annotations.Creation_Predicates.$key" raw -expect integer -o - "$plist") ||
            die "missing integer creation predicate $key in $plist"
        [ "$value" = "$expected" ] || die "unexpected $key in $plist"
    done
    container=$(plutil -type Exclusions "$plist" 2>/dev/null) || { echo no_dict; return; }
    [ "$container" = dictionary ] || die "unexpected Exclusions type in $plist"
    kind=$(plutil -type Exclusions.Paths "$plist" 2>/dev/null) || { echo no_paths; return; }
    [ "$kind" = array ] || die "unexpected Exclusions.Paths type in $plist"
    count=$(plutil -extract Exclusions.Paths raw -expect array -o - "$plist")
    [ "$count" != 0 ] || { echo empty; return; }
    # All paths in this item's constants are literal, space-free names.
    # shellcheck disable=SC2086
    set -- $wanted
    [ "$count" = "$#" ] || die "unexpected exclusion count in $plist"
    remaining=" $wanted "
    i=0
    while [ "$i" -lt "$count" ]; do
        # Append a sentinel so command substitution preserves trailing newlines.
        value=$(plutil -extract "Exclusions.Paths.$i" raw -expect string -n -o - "$plist" && echo .)
        value=${value%.}
        case "$value" in ''|*' '*) die "unexpected exclusion at $i in $plist" ;; esac
        case "$remaining" in
            *" $value "*) remaining="${remaining%%" $value "*} ${remaining#*" $value "}" ;;
            *) die "unexpected or repeated exclusion at $i in $plist" ;;
        esac
        i=$((i+1))
    done
    echo configured
}

edit_copy() {
    shape=$(scope "$1" "$2")
    case "$shape" in
        configured) return 0 ;;
        empty) ;;
        *) die "no existing Exclusions.Paths array in $1; cannot infer the exclusion layout" ;;
    esac
    # Each element comes from the script's fixed list of absolute paths.
    # shellcheck disable=SC2086
    elements=$(printf '"%s",' $2)
    plutil -replace Exclusions.Paths -json "[${elements%,}]" "$1"
    [ "$(scope "$1" "$2")" = configured ] || die "edit failed verification: $1"
}

receipt() {
    printf '{"item":"spotlight-scope","state":"%s","bootVolumeUUID":"%s"}\n' "$2" "$boot_uuid" > "$1/.receipt.tmp" &&
        mv -f "$1/.receipt.tmp" "$1/receipt.json"
}

snapshot_sums() {
    (cd "$1" && shasum -a 256 original/boot.plist original/data.plist new/boot.plist new/data.plist)
}

verify_snapshot() {
    actual=$(snapshot_sums "$1") || die "unreadable backup at $1"
    [ "$actual" = "$(cat "$1/SHA256SUMS")" ] || die "backup digest mismatch at $1"
}

# Allow mds to reserialize either store, refresh its creation predicates, or
# drop Paths. Preserve the live-item refusal to overwrite unrelated edits.
other_config() {
    cp "$1" "$2"
    plutil -remove Annotations.Creation_Predicates "$2"
    if plutil -type Exclusions "$2" >/dev/null 2>&1; then
        if plutil -type Exclusions.Paths "$2" >/dev/null 2>&1; then plutil -remove Exclusions.Paths "$2"; fi
        keys=$(plutil -extract Exclusions raw -expect dictionary -o - "$2")
        if [ -z "$keys" ]; then plutil -remove Exclusions "$2"; fi
    fi
    plutil -convert xml1 "$2"
}

check_revert() {
    scope "$1/before" "$3" >/dev/null
    other_config "$1/before" "$1/current-config"
    other_config "$snap/original/$2.plist" "$1/original-config"
    cmp -s "$1/current-config" "$1/original-config" || die "unrelated configuration changed in $2"
}

same_file() {
    cmp -s "$1" "$2" && [ "$(stat -f '%u:%g:%Lp:%f:%l' "$1")" = "$(stat -f '%u:%g:%Lp:%f:%l' "$2")" ]
}

# Stay on each plist's filesystem for the renames. Keep rollback images there
# too, even on revert: an error publishing the second must undo the first.
prepare_publish() {
    cp -p "$1" "$3/before"
    cp -p "$2" "$3/after"
    same_file "$1" "$3/before" || die "copy raced at $1"
    same_file "$2" "$3/after" || die "copy raced at $2"
}

publish() {
    plain "$1"
    same_file "$1" "$2/before" || die "file changed during preflight: $1"
    if ! same_file "$1" "$2/after"; then mv -f "$2/after" "$1"; fi
}

undo_publish() {
    if [ ! -e "$2/after" ]; then
        cp -p "$2/before" "$2/rollback" && mv -f "$2/rollback" "$1"
    fi
}

check_undo() {
    [ -e "$2/after" ] || same_file "$1" "$2/before"
}

work='' bt='' dt='' armed=0 reload=0 snap='' previous=''
cleanup() {
    status=$?
    trap - EXIT
    trap '' HUP INT TERM
    if [ "$armed" = 1 ]; then
        ok=1
        undo_publish "$data" "$dt" || ok=0
        undo_publish "$boot" "$bt" || ok=0
        if [ "$reload" = 1 ]; then restart || ok=0; fi
        check_undo "$data" "$dt" || ok=0
        check_undo "$boot" "$bt" || ok=0
        if [ "$ok" = 1 ]; then receipt "$snap" "$previous" || ok=0; fi
        echo "Transaction interrupted. Snapshot: $snap" >&2
        if [ "$ok" != 1 ]; then
            echo "Retry live-revert-item.sh $snap. Recovery copies retained in $bt and $dt." >&2
            exit 1
        fi
        status=1
    fi
    for scratch in "$bt" "$dt" "$work"; do
        [ -z "$scratch" ] || rm -rf "$scratch"
    done
    exit "$status"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

safe_path "$base/lock"
mkdir -p "$base"
[ "$(stat -f '%u:%Lp' "$base")" = "$(id -u):700" ] || die "expected operator-owned 0700 directory: $base"
exec 9>> "$base/lock"
lockf -s -t 5 9 || die "snapshot lock busy: $base"
active='' active_state='' completed=0
for dir in "$base"/*-spotlight-scope; do
    [ -d "$dir" ] || continue
    plain "$dir/receipt.json"
    state=$(plutil -extract state raw -expect string -o - "$dir/receipt.json")
    case "$state" in
        # A verified revert, or mds discarding a published scope, ends automatic attempts.
        reverted|mds-rewrite) completed=1; continue ;;
        rolled-back) continue ;;
        applied) completed=1 ;;
        applying|reverting) ;;
        *) die "unknown receipt state in $dir" ;;
    esac
    [ -z "$active" ] || die 'conflicting scope snapshots'
    active=$dir active_state=$state
done
if [ "$mode" = --first-boot ] && [ "$completed" = 1 ]; then
    if [ -z "$active" ] || [ "$active_state" = applied ]; then exit 0; fi
fi

boot_dir=$(boot_directory)
boot_uuid=$(printf '%s' "${boot_dir##*/}" | tr '[:lower:]' '[:upper:]')
boot=$boot_dir/VolumeConfiguration.plist
plain "$boot"
plain "$data"
[ ! "$boot" -ef "$data" ] || die 'both paths resolve to the same file'
if [ -n "$active" ]; then
    if plutil -type bootVolumeUUID "$active/receipt.json" >/dev/null 2>&1; then
        saved_uuid=$(plutil -extract bootVolumeUUID raw -expect string -o - "$active/receipt.json")
        [ "$boot_uuid" = "$saved_uuid" ] || die "snapshot belongs to a different boot volume: $active"
    else
        # Older receipts identified the boot plist by this fixed path.
        [ "$boot" -ef "${copied%/*}/BootVolume/VolumeConfiguration.plist" ] ||
            die "cannot identify the boot volume of legacy snapshot $active"
    fi
fi
for tool in /usr/bin/mdutil /bin/ps /bin/launchctl; do
    [ -x "$root$tool" ] || die "required executable missing: $tool"
done
diagnostics before
boot_scope=$(scope "$boot" "$boot_paths")
data_scope=$(scope "$data" "$data_paths")

if [ "$mode" = --revert ]; then
    # Only accept the exact ID printed by apply, or its absolute backup path.
    id=${2##*/}
    case "$2" in "$id"|"$base/$id") ;; *) die 'invalid backup location' ;; esac
    case "$id" in */*|*[!A-Za-z0-9-]*|'') die 'invalid backup ID' ;; *-spotlight-scope) ;; *) die 'wrong item' ;; esac
    snap=$base/$id
    plain "$snap/receipt.json"
    previous=$(plutil -extract state raw -o - "$snap/receipt.json")
    if [ "$previous" = reverted ]; then diagnostics after; echo "ALREADY_REVERTED $snap"; exit 0; fi
    [ "$snap" = "$active" ] || die 'expected the active scope snapshot'
    verify_snapshot "$snap"
    source=$snap/original
    pending=reverting final=reverted
else
    if [ -n "$active" ]; then
        [ "$active_state" = applied ] ||
            die "interrupted transaction; revert $active"
        verify_snapshot "$active"
        [ "$boot_scope/$data_scope" = configured/configured ] ||
            die "mds configuration drift; inspect and revert $active"
        diagnostics after
        echo "$active"
        exit 0
    fi
    work=$(mktemp -d "$base/.preflight-spotlight.XXXXXXXX")
    mkdir "$work/original" "$work/new"
    cp -p "$boot" "$work/original/boot.plist"
    cp -p "$data" "$work/original/data.plist"
    cp -p "$work/original/"*.plist "$work/new/"
    edit_copy "$work/new/boot.plist" "$boot_paths"
    edit_copy "$work/new/data.plist" "$data_paths"
    snapshot_sums "$work" > "$work/SHA256SUMS"
    verify_snapshot "$work"
    snap=$base/$(date -u +%Y%m%dT%H%M%SZ)-$$-spotlight-scope
    [ ! -e "$snap" ] || die "snapshot ID collision: $snap"
    source=$work/new
    previous=rolled-back pending=applying final=applied
fi

staging_prefix=.piano-${snap##*/}
bt=$(mktemp -d "${boot%/*}/$staging_prefix.XXXXXXXX")
dt=$(mktemp -d "${data%/*}/$staging_prefix.XXXXXXXX")
prepare_publish "$boot" "$source/boot.plist" "$bt"
prepare_publish "$data" "$source/data.plist" "$dt"
needs_restart=0
if ! same_file "$bt/before" "$bt/after" || ! same_file "$dt/before" "$dt/after" ||
   [ "$previous" = applying ] || [ "$previous" = reverting ]; then
    "$root/bin/launchctl" print system/com.apple.metadata.mds >/dev/null || die 'mds job is unavailable'
    needs_restart=1
fi
if [ "$mode" != --revert ]; then
    same_file "$bt/before" "$work/original/boot.plist" || die "file changed during preflight: $boot"
    same_file "$dt/before" "$work/original/data.plist" || die "file changed during preflight: $data"
    receipt "$work" "$pending"
    mv "$work" "$snap"
    work=''
else
    # Revalidate the captured preimages before allowing a full snapshot restore.
    check_revert "$bt" boot "$boot_paths"
    check_revert "$dt" data "$data_paths"
    receipt "$snap" "$pending"
fi
echo "SNAPSHOT $snap"
armed=1
publish "$boot" "$bt"
publish "$data" "$dt"
if [ "$needs_restart" = 1 ]; then
    reload=1
    restart
fi
diagnostics after
if [ "$final" = applied ]; then
    if [ "$(scope "$boot" "$boot_paths")" != configured ] || [ "$(scope "$data" "$data_paths")" != configured ]; then
        previous=mds-rewrite
        die 'mds did not retain the requested scopes; first-boot retries suspended'
    fi
else
    cmp -s "$boot" "$source/boot.plist" || die "restored bytes differ after restart: $boot"
    cmp -s "$data" "$source/data.plist" || die "restored bytes differ after restart: $data"
fi
receipt "$snap" "$final"
armed=0
if [ "$final" = applied ]; then
    echo "$snap"
else
    # A cold reset can interrupt a rename before the EXIT trap runs. Retire the
    # old per-store temporaries only after this exact snapshot has been restored.
    for dir in "${boot%/*}/$staging_prefix".???????? "${data%/*}/$staging_prefix".????????; do
        [ -d "$dir" ] && [ ! -L "$dir" ] || continue
        [ "$(stat -f '%u:%Lp' "$dir")" = "$(id -u):700" ] || continue
        rm -f "$dir/before" "$dir/after" "$dir/rollback" "$dir/current-config" "$dir/original-config"
        rmdir "$dir"
    done
    echo "REVERTED $snap"
fi
