#!/bin/sh
# Full partition backup of one piano unit over adb (LAYOUT.md installer stage 2, M5): every partition of
# /dev/block/by-name except userdata (fresh; its wipe is accepted) and any whole-LUN node, plus the GPT head/tail
# bins of every LUN (sda's feed the stage-3 GPT builder, build-gpt-pad2.py). Everything goes to
# $PIANO_BACKUP_DIR/<serial>/backup-<time>/ (or -o DIR):
#   <name>.img          the raw partition image (dd over adb exec-out, stdin from /dev/null)
#   <lun>-gpt-head.bin  LBAs 0-5 of that LUN          <lun>-gpt-tail.bin  the last 6 LBAs
#   LUNS.txt            the LUN table (node, bytes, block size), printed and kept
#   manifest.json       label -> node, sizes, block size, host sha256, tablet sha256, skips
#   SHA256SUMS.txt      sha256sum -c for every stored image
#   android-set/        boot.img, vendor_boot.img, init_boot.img copied from the _b partitions (the stock triplet,
#                       the rollback set: pad1's android-set has boot = boot_b's backup), with its SHA256SUMS
# Every check is exact: for each partition the tablet hashes the block device itself (a fresh read, sha256sum on the
# tablet) and the host hashes the received file; they must be equal or the file is removed and the run stops. A short
# stream stops too (the received size must be the sysfs size). persist and metadata are hashed twice on the tablet
# (they are mounted; the two reads must agree with each other and with the copy).
# Resumable: state/<name>.done records a completed, verified partition; a rerun into the same set skips those (the
# stored file is re-hashed against the record) and redoes the rest. A stopped run leaves no manifest.json, so a set
# without it is known to be incomplete.
# Every adb call carries -s SERIAL (--serial, required). --dry-run prints the plan and writes nothing.
# Root: `adb root` is attempted; when adbd stays non-root every privileged command goes through `su -c` (Magisk),
# probed first. Read-only on the tablet: dd reads only; nothing is written to the device.
set -u

die() { echo "backup-partitions: $*" >&2; exit 1; }
info() { echo "backup-partitions: $*"; }
short() { printf '%s\n' "$1" | cut -c1-16; }

usage() {
    cat <<'EOF'
usage: backup-partitions.sh -s SERIAL [-o DIR] [--skip NAME ...] [--dry-run]

  -s SERIAL      the tablet serial; every adb call runs with -s SERIAL (required)
  -o DIR         the output set directory (default $PIANO_BACKUP_DIR/<serial>/backup-<time>)
  --skip NAME    skip another partition by name (repeatable; userdata is always skipped)
  --dry-run      print the plan (partition, node, size, action); write nothing
EOF
}

SERIAL=
OUTDIR=
DRY=0
SKIP="userdata"
while [ $# -gt 0 ]; do
    case $1 in
        -s) [ $# -ge 2 ] || die "-s needs the serial"; SERIAL=$2; shift 2 ;;
        -o) [ $# -ge 2 ] || die "-o needs a directory"; OUTDIR=$2; shift 2 ;;
        --skip) [ $# -ge 2 ] || die "--skip needs a name"; SKIP="$SKIP $2"; shift 2 ;;
        -n|--dry-run) DRY=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "unknown argument $1" ;;
    esac
done
[ -n "$SERIAL" ] || { usage >&2; die "-s SERIAL is required (every adb call carries -s)"; }
adb_bin=$(command -v adb 2>/dev/null) || die "adb is not in PATH"
# PIANO_TEST_NO_REAL_DEVICE=1 (the rehearsals' guard): the adb binary must be a fake shim — one beside a piano-fake-shims
# marker file — or the run stops BEFORE the binary runs (a rehearsal once ran the real adb while tablets were attached).
if [ "${PIANO_TEST_NO_REAL_DEVICE:-}" = "1" ] && [ ! -f "${adb_bin%/*}/piano-fake-shims" ]; then
    die "PIANO_TEST_NO_REAL_DEVICE=1: adb at $adb_bin is not a fake shim (no piano-fake-shims beside it): a rehearsal never runs a real fastboot/adb"
fi
command -v python3 >/dev/null 2>&1 || die "python3 is not in PATH (the manifest and the final check are built with it)"

adb_q() { adb -s "$SERIAL" "$@" < /dev/null; }   # stdin from /dev/null: adb must never eat the caller's stdin

# --- the device: attached, root -------------------------------------------------------------------------------------------
devices=$(adb_q devices | awk 'NR > 1 && $2 == "device" {print $1}')
printf '%s\n' "$devices" | grep -qx "$SERIAL" || die "serial $SERIAL is not attached (adb devices shows: $(printf '%s' "$devices" | tr '\n' ' '))"
adb_q root >/dev/null 2>&1 || true
ROOT=
uid=$(adb_q shell 'id -u' | tr -d '\r[:space:]')
if [ "$uid" = "0" ]; then
    ROOT=1
    info "adbd is root"
else
    uid=$(adb_q shell su -c 'id -u' | tr -d '\r[:space:]')
    [ "$uid" = "0" ] || die "no root over adb (adb root failed and su -c id -u says uid '$uid'): root the shell first"
    info "adbd is not root: privileged commands go through su -c"
fi

run_root() {   # one privileged remote command, output on stdout
    if [ -n "$ROOT" ]; then adb_q shell "$1"; else adb_q shell su -c "$1"; fi
}
run_root_stream() {   # a binary stream to local stdout (stdin already closed: adb_q)
    if [ -n "$ROOT" ]; then adb_q exec-out "$1"
    else adb_q exec-out su -c "$1"
    fi
}

# --- the host hasher and the output set -----------------------------------------------------------------------------------
if command -v sha256sum >/dev/null 2>&1; then
    HASH_HOST=sha256sum
elif command -v shasum >/dev/null 2>&1; then
    HASH_HOST="shasum -a 256"   # macOS; both print '<sha256>  <name>'
else
    die "no host sha256 tool (sha256sum, shasum)"
fi
host_sha() { $HASH_HOST "$1" | awk '{print $1}'; }

TIME_NAME=$(date +%Y%m%d-%H%M%S)
if [ -z "$OUTDIR" ]; then
    [ -n "${PIANO_BACKUP_DIR:-}" ] || die "PIANO_BACKUP_DIR is not set and no -o DIR was given"
    OUTDIR=$PIANO_BACKUP_DIR/$SERIAL/backup-$TIME_NAME
fi
if [ "$DRY" = 1 ]; then
    info "dry run: the backup set would be $OUTDIR"
else
    mkdir -p "$OUTDIR/state" || die "cannot create $OUTDIR"
    : > "$OUTDIR/SHA256SUMS.txt.part"
fi
info "serial $SERIAL -> $OUTDIR"

# --- enumerate: partitions by name (skips applied), then the LUNs ---------------------------------------------------------
names=$(run_root 'ls /dev/block/by-name' | tr -d '\r' | sort)
[ -n "$names" ] || die "no /dev/block/by-name entries (is this the right device?)"
if [ "$DRY" != 1 ]; then
    : > "$OUTDIR/parts.tsv"
    : > "$OUTDIR/plan.tsv"
fi
for name in $names; do
    case " $SKIP " in *" $name "*)
        info "skip $name: on the skip list (userdata is always skipped)"
        [ "$DRY" = 1 ] || printf 'skipped\t%s\t\t\t\ton the skip list\n' "$name" >> "$OUTDIR/plan.tsv"
        continue ;;
    esac
    node=$(run_root "readlink /dev/block/by-name/$name" | tr -d '\r[:space:]' | awk -F/ '{print $NF}')
    if [ -z "$node" ]; then
        info "skip $name: the by-name entry does not resolve"
        [ "$DRY" = 1 ] || printf 'skipped\t%s\t\t\t\tby-name entry does not resolve\n' "$name" >> "$OUTDIR/plan.tsv"
        continue
    fi
    case $node in
        *[!a-z0-9]*) reason="odd node name $node" ;;
        sd[a-z]|sd[a-z][a-z]) reason="resolves to the whole-LUN node $node" ;;
        *[0-9]) reason= ;;
        *) reason="resolves to the whole-LUN node $node" ;;
    esac
    if [ -n "$reason" ]; then
        info "skip $name: $reason"
        [ "$DRY" = 1 ] || printf 'skipped\t%s\t\t\t\t%s\n' "$name" "$reason" >> "$OUTDIR/plan.tsv"
        continue
    fi
    size512=$(adb_q shell "cat /sys/class/block/$node/size" | tr -d '\r[:space:]')
    case $size512 in ''|*[!0-9]*)
        info "skip $name: no sysfs size for $node"
        [ "$DRY" = 1 ] || printf 'skipped\t%s\t\t\t\tno sysfs size for %s\n' "$name" "$node" >> "$OUTDIR/plan.tsv"
        continue ;;
    esac
    if [ "$size512" = "0" ]; then
        info "skip $name: zero size"
        [ "$DRY" = 1 ] || printf 'skipped\t%s\t\t\t\tzero size\n' "$name" >> "$OUTDIR/plan.tsv"
        continue
    fi
    disk=$(printf '%s' "$node" | sed -E 's/[0-9]+$//')
    lbs=$(adb_q shell "cat /sys/block/$disk/queue/logical_block_size" | tr -d '\r[:space:]')
    case $lbs in ''|*[!0-9]*)
        info "skip $name: no logical block size for $disk"
        [ "$DRY" = 1 ] || printf 'skipped\t%s\t\t\t\tno logical block size for %s\n' "$name" "$disk" >> "$OUTDIR/plan.tsv"
        continue ;;
    esac
    if [ "$DRY" = 1 ]; then
        printf '  backup %-24s %-8s %10d bytes (block size %s)\n' "$name" "/dev/block/$node" $((size512 * 512)) "$lbs"
    else
        printf '%s\t%s\t%s\t%s\n' "$name" "/dev/block/$node" "$size512" "$lbs" >> "$OUTDIR/parts.tsv"
    fi
done
if [ "$DRY" = 1 ]; then
    info "dry run: nothing was written; the real run copies the partitions above, then every LUN's GPT bins, android-set and the manifest"
    exit 0
fi

# --- the copy: tablet-side sha256 (fresh read) == host-side sha256 of the file --------------------------------------------
tablet_sha_once() {   # NODE BS: the tablet's own sha256 of the whole block device
    run_root_stream "dd if=$1 bs=$2 2>/dev/null | sha256sum" | tr -d '\r' | awk '{print $1}'
}
tablet_sha() {   # NODE BS TWICE?: one hash, or two that must agree (mounted partitions)
    a=$(tablet_sha_once "$1" "$2")
    [ -n "$a" ] || die "$1: the tablet returned no sha256"
    if [ "${3:-}" = twice ]; then
        b=$(tablet_sha_once "$1" "$2")
        [ "$a" = "$b" ] || die "$1: two tablet-side reads disagree ($(short "$a") vs $(short "$b")): the partition is mounted and \
changing; stop what writes it or boot the maintenance image"
    fi
    printf '%s\n' "$a"
}

n=0
while IFS="$(printf '\t')" read -r name node size512 lbs; do
    bytes=$((size512 * 512))
    file=$OUTDIR/$name.img
    if [ -f "$OUTDIR/state/$name.done" ]; then
        record=$(cat "$OUTDIR/state/$name.done")
        recorded_host=$(printf '%s\n' "$record" | cut -f1)
        recorded_bytes=$(printf '%s\n' "$record" | cut -f3)
        if [ -f "$file" ] && [ "$recorded_bytes" = "$bytes" ] && [ "$(host_sha "$file")" = "$recorded_host" ]; then
            info "ok $name: already backed up and verified in this set ($(short "$recorded_host"))"
            printf '%s  %s.img\n' "$recorded_host" "$name" >> "$OUTDIR/SHA256SUMS.txt.part"
            printf 'partition\t%s\t%s\t%s\t%s\n' "$name" "$node" "$bytes" "$lbs" >> "$OUTDIR/plan.tsv"
            n=$((n + 1))
            continue
        fi
        info "redo $name: the set's record exists but the stored file is missing or differs"
    fi
    if [ "$name" = persist ] || [ "$name" = metadata ]; then
        want=$(tablet_sha "$node" $((lbs * 256)) twice)
    else
        want=$(tablet_sha "$node" $((lbs * 256)))
    fi
    info "backup $name: $node, $bytes bytes, tablet sha256 $(short "$want")..."
    run_root_stream "dd if=$node bs=$((lbs * 256)) 2>/dev/null" > "$file" || { rm -f "$file"; die "$name: the adb dd stream failed"; }
    got_bytes=$(wc -c < "$file" | tr -d ' ')
    [ "$got_bytes" = "$bytes" ] || { rm -f "$file"; die "$name: received $got_bytes bytes, expected $bytes"; }
    got=$(host_sha "$file")
    [ "$got" = "$want" ] || { rm -f "$file"; die "$name: host sha256 $got differs from the tablet's $want: the copy is not good"; }
    printf '%s\t%s\t%s\n' "$got" "$want" "$bytes" > "$OUTDIR/state/$name.done"
    printf '%s  %s.img\n' "$got" "$name" >> "$OUTDIR/SHA256SUMS.txt.part"
    printf 'partition\t%s\t%s\t%s\t%s\n' "$name" "$node" "$bytes" "$lbs" >> "$OUTDIR/plan.tsv"
    info "ok $name: sha256 $(short "$got")... = the tablet's"
    n=$((n + 1))
done < "$OUTDIR/parts.tsv"
[ "$n" -gt 0 ] || die "no partition was backed up"

# --- the LUN GPT bins and the LUN table -----------------------------------------------------------------------------------
: > "$OUTDIR/LUNS.txt"
for lun in $(adb_q shell 'ls /sys/block' | tr -d '\r' | grep -E '^sd[a-z]+$' | sort); do
    size512=$(adb_q shell "cat /sys/block/$lun/size" | tr -d '\r[:space:]')
    lbs=$(adb_q shell "cat /sys/block/$lun/queue/logical_block_size" | tr -d '\r[:space:]')
    case $size512 in ''|*[!0-9]*) die "$lun: no sysfs size" ;; esac
    case $lbs in ''|*[!0-9]*) die "$lun: no logical block size" ;; esac
    blocks=$((size512 * 512 / lbs))
    [ $((blocks * lbs)) -eq $((size512 * 512)) ] || die "$lun: $((size512 * 512)) bytes are not a whole number of $lbs-byte blocks"
    printf '%s\t/dev/block/%s\t%s\t%s\n' "$lun" "$lun" "$((size512 * 512))" "$lbs" >> "$OUTDIR/LUNS.txt"
    # 6 logical blocks = the GPT bins of a 4 KiB LUN (protective MBR + header + the 8 KiB entry array + padding);
    # this unit's LUNs are 4 KiB-native — a 512-byte-sector LUN's GPT spans more blocks and the bins would truncate
    [ "$lbs" = "4096" ] || info "WARN $lun: logical block size $lbs is not 4096: the 6-block GPT bins assume a 4 KiB LUN"
    for spec in "gpt-head.bin:0:6" "gpt-tail.bin:$((blocks - 6)):6"; do
        suffix=${spec%%:*}; rest=${spec#*:}; skip=${rest%%:*}; count=${rest##*:}
        file=$OUTDIR/$lun-$suffix
        want=$(run_root_stream "dd if=/dev/block/$lun bs=$lbs skip=$skip count=$count 2>/dev/null | sha256sum" | tr -d '\r' | awk '{print $1}')
        run_root_stream "dd if=/dev/block/$lun bs=$lbs skip=$skip count=$count 2>/dev/null" > "$file" || { rm -f "$file"; die "$lun $suffix: the stream failed"; }
        [ "$(wc -c < "$file" | tr -d ' ')" = "$((count * lbs))" ] || { rm -f "$file"; die "$lun $suffix: wrong size"; }
        got=$(host_sha "$file")
        [ "$got" = "$want" ] || { rm -f "$file"; die "$lun $suffix: host sha256 $got differs from the tablet's $want"; }
        printf '%s  %s-%s\n' "$got" "$lun" "$suffix" >> "$OUTDIR/SHA256SUMS.txt.part"
    done
    info "ok $lun: GPT head/tail bins ($blocks blocks of $lbs bytes)"
done

# --- android-set (the stock triplet from the _b partitions) ---------------------------------------------------------------
if [ -f "$OUTDIR/boot_b.img" ] && [ -f "$OUTDIR/vendor_boot_b.img" ] && [ -f "$OUTDIR/init_boot_b.img" ]; then
    mkdir -p "$OUTDIR/android-set"
    cp "$OUTDIR/boot_b.img" "$OUTDIR/android-set/boot.img"
    cp "$OUTDIR/vendor_boot_b.img" "$OUTDIR/android-set/vendor_boot.img"
    cp "$OUTDIR/init_boot_b.img" "$OUTDIR/android-set/init_boot.img"
    ( cd "$OUTDIR/android-set" || exit 1
      for f in boot.img vendor_boot.img init_boot.img; do printf '%s  %s\n' "$(host_sha "$f")" "$f"; done > SHA256SUMS )
    info "ok android-set: boot.img, vendor_boot.img, init_boot.img from the _b partitions"
fi

# --- the manifest, then the final check: every stored file still hashes to SHA256SUMS.txt ---------------------------------
python3 - "$OUTDIR" "$SERIAL" <<'PYEOF' || die "the manifest or the final check failed"
import hashlib, json, sys, time
from pathlib import Path

out, serial = Path(sys.argv[1]), sys.argv[2]
partitions, skipped = [], []
for line in (out / 'plan.tsv').read_text().splitlines():
    f = line.split('\t')
    if f[0] == 'partition':
        _, label, node, nbytes, lbs = f[:5]
        host_sha, tablet_sha, _ = (out / 'state' / f'{label}.done').read_text().split('\t')
        partitions.append({'label': label, 'node': node, 'bytes': int(nbytes), 'block_size': int(lbs),
                           'sha256': host_sha, 'sha256_tablet': tablet_sha})
    elif f[0] == 'skipped':
        skipped.append({'label': f[1], 'reason': f[5] if len(f) > 5 else f[-1]})
luns = [{'lun': f[0], 'node': f[1], 'bytes': int(f[2]), 'block_size': int(f[3])}
        for f in (line.split('\t') for line in (out / 'LUNS.txt').read_text().splitlines())]
manifest = {'device': 'piano (Xiaomi Pad 8 Pro), UFS', 'serial': serial, 'time': time.strftime('%Y-%m-%d %H:%M:%S'),
            'partitions': partitions, 'skipped': skipped, 'luns': luns,
            'android_set': 'android-set/' if (out / 'android-set').is_dir() else None}
(out / 'manifest.json').write_text(json.dumps(manifest, indent=1) + '\n')
bad = []
for line in (out / 'SHA256SUMS.txt.part').read_text().splitlines():
    sha, _, name = line.partition('  ')
    data = (out / name).read_bytes()
    if hashlib.sha256(data).hexdigest() != sha:
        bad.append(name)
aset = out / 'android-set/SHA256SUMS'
if aset.is_file():
    for line in aset.read_text().splitlines():
        sha, _, name = line.partition('  ')
        if hashlib.sha256((aset.parent / name).read_bytes()).hexdigest() != sha:
            bad.append(f'android-set/{name}')
if bad:
    print('stored files no longer hash to their SHA256SUMS entry: ' + ', '.join(bad), file=sys.stderr)
    sys.exit(1)
(out / 'SHA256SUMS.txt').write_text((out / 'SHA256SUMS.txt.part').read_text())
(out / 'SHA256SUMS.txt.part').unlink()
print(f'manifest: {len(partitions)} partitions ({len(skipped)} skipped), {len(luns)} LUNs, all stored files verified')
PYEOF
info "done: $n partitions, GPT bins for every LUN, in $OUTDIR (manifest.json, SHA256SUMS.txt, LUNS.txt)"
