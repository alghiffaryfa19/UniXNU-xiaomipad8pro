#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Pin the idle and pre-login choices until hardware decode covers the Golden Gate aerial.
# Run as the foreground Aqua user. All plist reads and writes go through macOS plutil.
set -eu
umask 077

fail() { echo "aerial-idle-still: $*" >&2; exit 1; }
mode=${1:-}
case "$mode" in apply|revert|first-login) ;; *) fail 'expected apply, revert or first-login' ;; esac
[ "$#" = 1 ] || fail 'expected one argument'
uid=$(id -u)
console_uid() { stat -f %u /dev/console; }
if [ "$uid" = 0 ]; then
    user=$(console_uid)
    [ "$user" -ge 501 ] || fail 'no console user'
    exec /usr/bin/sudo -H -u "#$user" /bin/sh "$0" "$mode"
fi
[ "$uid" -ge 501 ] || fail 'expected a login account'
root=${PIANO_USERLAND_ROOT:-}
store="$root$HOME/Library/Application Support/com.apple.wallpaper/Store"
index=$store/Index.plist
state=$store/.piano-aerial-idle-still
backup=$state/original.plist
target=gui/$uid/com.apple.wallpaper.agent
jpg=/System/Library/Wallpapers/.default/DefaultAerial.jpg
still=file://$jpg
asset=$root$jpg
image=com.apple.wallpaper.choice.image
null=\$null

if [ "$mode" = first-login ]; then
    # The Aqua job can precede the console handoff and creation of the store.
    [ ! -f "$state/initialized" ] || exit 0
    tries=0
    until [ "$(console_uid)" = "$uid" ] && [ -f "$index" ] && launchctl print "$target" >/dev/null 2>&1; do
        tries=$((tries + 1))
        [ "$tries" -le 120 ] || fail 'login store or WallpaperAgent did not become ready'
        sleep 1
    done
fi
[ "$(console_uid)" = "$uid" ] || fail 'run as the current console user'
[ -f "$index" ] && [ ! -L "$index" ] || fail 'missing or redirected Index.plist'
[ ! -L "$state" ] || fail 'redirected backup directory'
mkdir -p "$state"
# Lock the directory inode for the lifetime of this shell, including agent reload.
exec 9<"$state"
lockf -t 30 9 || fail 'another wallpaper transaction is active'
[ "$mode" != first-login ] || [ ! -f "$state/initialized" ] || exit 0
[ ! -L "$backup" ] || fail 'redirected backup'
if [ "$mode" = revert ] && [ ! -e "$backup" ]; then
    echo 'No saved change to revert.'
    exit 0
fi
tmp=$(mktemp -d "$state/work.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
cp -p "$index" "$tmp/before"
view=$tmp/view
choice=Linked.Content.Choices.0

raw() { plutil -extract "$1" raw -expect "$2" -o - "$view"; }
xml() { plutil -extract "$1" xml1 -o - "$view"; }
expect() {
    value=$(raw "$1" "$2") || fail "invalid $1 (expected $2)"
    [ "$value" = "$3" ] || fail "unexpected value or layout at $1"
}
# plutil emits dictionary keys in sorted order, one per line.
keys() {
    path=$1
    shift
    expect "$path" dictionary "$(printf '%s\n' "$@")"
}

linked_scope() {
    scope=Index.$1
    keys "$scope" Linked Type
    expect "$scope.Type" string linked
    keys "$scope.Linked" Content LastSet LastUse
    raw "$scope.Linked.LastSet" date >/dev/null
    raw "$scope.Linked.LastUse" date >/dev/null
    keys "$scope.Linked.Content" Choices EncodedOptionValues Shuffle
    expect "$scope.Linked.Content.Shuffle" string "$null"
    # Image options may be encoded data; carry the typed value with its scope.
    case $(plutil -type "$scope.Linked.Content.EncodedOptionValues" "$view") in
        data) ;;
        string) expect "$scope.Linked.Content.EncodedOptionValues" string "$null" ;;
        *) fail "unknown options at $scope" ;;
    esac
    expect "$scope.Linked.Content.Choices" array 1
    keys "$scope.$choice" Configuration Files Provider
}

image_choice() {
    item=Index.$1.$choice
    expect "$item.Provider" string "$image"
    expect "$item.Files" array 1
    keys "$item.Files.0" relative
    url=$(raw "$item.Files.0.relative" string)
    case "$url" in file:///?*) ;; *) fail "expected a local image at $item" ;; esac
    [ -z "$2" ] || [ "$url" = "$2" ] || fail "unexpected image at $item"
    # Validate the embedded plist before reusing the owner's image structure.
    # The staged imageFile configuration carries a second copy of the file URL.
    storage=$(plutil -type "$item.Configuration" "$view")
    case "$storage" in
        dictionary) config=$(xml "$item.Configuration") ;;
        data)
            raw "$item.Configuration" data > "$tmp/encoded"
            base64 -D -i "$tmp/encoded" -o "$tmp/config"
            config=$(plutil -convert xml1 -o - "$tmp/config") ;;
        *) fail "unknown Configuration type at $item" ;;
    esac
    plutil -replace Config -xml "$config" "$view"
    if plutil -type Config.rotation "$view" >/dev/null 2>&1; then
        keys Config rotation
        expect Config.rotation integer 1
    else
        [ "$storage" = data ] || fail "expected imageFile in a Configuration data blob at $item"
        keys Config type url
        expect Config.type string imageFile
        keys Config.url relative
        expect Config.url.relative string "$url"
    fi
}

inspect() {
    # A named root lets plutil enumerate top-level keys, including unknown ones.
    plutil -create xml1 "$view"
    document=$(plutil -convert xml1 -o - "$1")
    plutil -insert Index -xml "$document" "$view"
    set -- AllSpacesAndDisplays
    if plutil -type Index.Displays "$view" >/dev/null 2>&1; then
        expect Index.Displays dictionary ''
        set -- "$@" Displays
    fi
    layout=original
    if plutil -type Index.Idle "$view" >/dev/null 2>&1; then
        layout=still
        set -- "$@" Idle
    fi
    if plutil -type Index.Spaces "$view" >/dev/null 2>&1; then
        expect Index.Spaces dictionary ''
        set -- "$@" Spaces
    fi
    keys Index "$@" SystemDefault
    linked_scope AllSpacesAndDisplays
    image_choice AllSpacesAndDisplays ''
    linked_scope SystemDefault
    if [ "$layout" = original ]; then
        expect "Index.SystemDefault.$choice.Provider" string default
        expect "Index.SystemDefault.$choice.Files" array 0
        expect "Index.SystemDefault.$choice.Configuration" data ''
    else
        image_choice SystemDefault "$still"
        linked_scope Idle
        image_choice Idle "$still"
    fi
}

make_still() {
    # Config holds the validated desktop image configuration. Only the cloned
    # choice is retargeted. Keep dates, options and property-list types intact.
    plutil -extract Index.AllSpacesAndDisplays xml1 -o "$tmp/idle" "$view"
    plutil -replace "$choice.Files.0.relative" -string "$still" "$tmp/idle"
    if plutil -type Config.url "$view" >/dev/null 2>&1; then
        plutil -replace Config.url.relative -string "$still" "$view"
        plutil -extract Config binary1 -o "$tmp/config" "$view"
        encoded=$(base64 -i "$tmp/config")
        plutil -replace "$choice.Configuration" -data "$encoded" "$tmp/idle"
    fi
    cp -p "$tmp/before" "$tmp/next"
    idle=$(plutil -convert xml1 -o - "$tmp/idle")
    plutil -insert Idle -xml "$idle" "$tmp/next"
    pinned=$(plutil -extract Linked.Content.Choices xml1 -o - "$tmp/idle")
    plutil -replace SystemDefault.Linked.Content.Choices -xml "$pinned" "$tmp/next"
}

check_current() {
    [ "$(console_uid)" = "$uid" ] || fail 'console user changed'
    cmp -s "$index" "$tmp/before" || fail 'Index.plist changed during the operation'
}
reload() { launchctl kickstart -k "$target" || fail 'WallpaperAgent reload failed; retry this operation'; }

inspect "$tmp/before"
if [ "$mode" = revert ]; then
    # Refuse a rollback that would overwrite an owner's subsequent desktop edit.
    desktop=$(xml Index.AllSpacesAndDisplays.Linked.Content)
    if [ "$layout" = original ]; then
        cmp -s "$backup" "$tmp/before" || fail 'store differs from the saved original'
    fi
    inspect "$backup"
    [ "$layout" = original ] || fail 'invalid original backup'
    original_desktop=$(xml Index.AllSpacesAndDisplays.Linked.Content)
    [ "$desktop" = "$original_desktop" ] || fail 'desktop choice changed; backup retained'
    cp -p "$backup" "$tmp/next"
    check_current
    : > "$state/initialized"
    mv -f "$tmp/next" "$index"
    reload
    cmp -s "$backup" "$index" || fail 'restored store changed during reload; backup retained'
    rm -f "$backup" "$state/reload-pending"
    echo 'Original Index.plist restored.'
else
    if [ "$layout" = original ]; then
        [ -s "$asset" ] && [ -r "$asset" ] || fail 'Golden Gate still is unavailable'
        make_still
        inspect "$tmp/next"
        [ "$layout" = still ] || fail 'invalid candidate'
        check_current
        if [ -e "$backup" ]; then
            cmp -s "$backup" "$tmp/before" || fail 'a different backup already exists'
        else
            ln "$tmp/before" "$backup"
        fi
        : > "$state/reload-pending"
        mv -f "$tmp/next" "$index"
    fi
    if [ -f "$state/reload-pending" ]; then
        reload
        inspect "$index"
        [ "$layout" = still ] || fail 'idle choice changed during reload; backup retained'
        rm "$state/reload-pending"
    fi
    [ -f "$state/initialized" ] || : > "$state/initialized"
    echo 'Idle and SystemDefault use the Golden Gate still.'
fi
