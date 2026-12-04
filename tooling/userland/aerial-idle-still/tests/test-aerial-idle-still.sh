#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Exercise both entry points in an isolated home. No host store or launchd access.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
item=$(dirname "$here")
work=$(mktemp -d "${TMPDIR:-/tmp}/test-aerial-idle-still.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
export PIANO_USERLAND_ROOT="$work/test root"
store="$PIANO_USERLAND_ROOT$HOME/Library/Application Support/com.apple.wallpaper/Store"
index=$store/Index.plist
state=$store/.piano-aerial-idle-still
backup=$state/original.plist
jpg=/System/Library/Wallpapers/.default/DefaultAerial.jpg
still=file://$jpg
owner='file:///Pictures/My%20Picture.jpg'
target=gui/503/com.apple.wallpaper.agent
choice=Linked.Content.Choices.0
desktop=AllSpacesAndDisplays.$choice
calls=$work/calls
export calls index
mkdir -p "$work/bin" "$store" "$PIANO_USERLAND_ROOT$(dirname "$jpg")"
echo 'fixture JPEG' > "$PIANO_USERLAND_ROOT$jpg"
cat > "$work/bin/launchctl" <<'MOCK'
#!/bin/sh
case "$*" in
    'print gui/503/com.apple.wallpaper.agent') exit 0 ;;
    'kickstart -k gui/503/com.apple.wallpaper.agent')
        echo "$*" >> "$calls"
        if [ -f "$calls.replace" ]; then cp "$calls.replace" "$index" || exit 2; fi
        [ ! -f "$calls.fail" ] ;;
    *) exit 2 ;;
esac
MOCK
cat > "$work/bin/stat" <<'MOCK'
#!/bin/sh
[ "$*" = '-f %u /dev/console' ] || exit 2
echo "${CONSOLE_UID:-503}"
MOCK
cat > "$work/bin/id" <<'MOCK'
#!/bin/sh
[ "$*" = '-u' ] || exit 2
echo 503
MOCK
chmod +x "$work/bin/"*
export PATH="$work/bin:/usr/bin:/bin:/usr/sbin:/sbin"

count=0
pass() { count=$((count + 1)); echo "ok $count - $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }
fresh() {
    rm -rf "$state"
    cp "$here/Index.plist" "$index"
    : > "$calls"
}
apply() { "$item/live-apply-item.sh" > "$work/log" 2>&1 || { cat "$work/log" >&2; return 1; }; }
revert() { "$item/live-revert-item.sh" > "$work/log" 2>&1 || { cat "$work/log" >&2; return 1; }; }
login() { /bin/sh "$item/piano-aerial-idle-still.sh" first-login; }
get() { plutil -extract "$1" raw -expect "$2" -o - "$index"; }

# Test both the dictionary from the analysis and the staged imageFile data blob.
for representation in rotation imageFile; do
    fresh
    if [ "$representation" = imageFile ]; then
        plutil -replace "$desktop.Files.0.relative" -string "$owner" "$index"
        plutil -create binary1 "$work/config"
        plutil -insert type -string imageFile "$work/config"
        plutil -insert url -json '{}' "$work/config"
        plutil -insert url.relative -string "$owner" "$work/config"
        plutil -replace "$desktop.Configuration" -data "$(base64 -i "$work/config")" "$index"
        plutil -insert Spaces -dictionary "$index"
        plutil -insert Displays -dictionary "$index"
        plutil -convert binary1 "$index"
    fi
    chmod 640 "$index"
    cp "$index" "$work/original"
    plutil -extract AllSpacesAndDisplays xml1 -o "$work/desktop" "$index"
    apply
    for scope in Idle SystemDefault; do
        [ "$(get "$scope.Type" string)" = linked ]
        [ "$(get "$scope.Linked.Content.Choices" array)" = 1 ]
        [ "$(get "$scope.$choice.Provider" string)" = com.apple.wallpaper.choice.image ]
        [ "$(get "$scope.$choice.Files.0.relative" string)" = "$still" ]
        if [ "$representation" = imageFile ]; then
            get "$scope.$choice.Configuration" data > "$work/encoded"
            base64 -D -i "$work/encoded" -o "$work/config"
            [ "$(plutil -extract url.relative raw -o - "$work/config")" = "$still" ]
            [ "$(plutil -extract type raw -o - "$work/config")" = imageFile ]
        else
            [ "$(get "$scope.$choice.Configuration.rotation" integer)" = 1 ]
        fi
    done
    [ "$(cat "$calls")" = "kickstart -k $target" ]
    pass "$representation: idle and system default are the Golden Gate image"
    plutil -extract AllSpacesAndDisplays xml1 -o "$work/after" "$index"
    cmp "$work/desktop" "$work/after"
    [ "$(/usr/bin/stat -f %Lp "$index")" = 640 ]
    pass "$representation: owner scope and permissions preserved"
    cp "$index" "$work/applied"
    inode=$(/usr/bin/stat -f %i "$index")
    apply
    cmp "$work/applied" "$index"
    cmp "$work/original" "$backup"
    [ "$inode" = "$(/usr/bin/stat -f %i "$index")" ]
    [ "$(cat "$calls")" = "kickstart -k $target" ]
    pass "$representation: reapply keeps store, backup and agent intact"
    revert
    cmp "$work/original" "$index"
    [ ! -e "$backup" ]
    revert
    [ "$(wc -l < "$calls")" -eq 2 ]
    login
    cmp "$work/original" "$index"
    [ "$(wc -l < "$calls")" -eq 2 ]
    pass "$representation: exact rollback survives another revert and login"
done

refused() {
    cp "$index" "$work/rejected"
    if "$item/live-apply-item.sh" > "$work/log" 2>&1; then fail "accepted $1"; fi
    cmp "$work/rejected" "$index"
    [ ! -e "$backup" ] && [ ! -e "$state/initialized" ] && [ ! -s "$calls" ] || fail "side effect on $1"
    pass "fail closed on $1"
}
for invalid in malformed displays spaces extra-root split-scope choices provider files config blob rotation idle system options; do
    fresh
    case "$invalid" in
        malformed) echo 'broken plist' > "$index" ;;
        displays) plutil -insert Displays -json '{"external":{}}' "$index" ;;
        spaces) plutil -insert Spaces -array "$index" ;;
        extra-root) plutil -insert UpdatedStore -dictionary "$index" ;;
        split-scope) plutil -replace AllSpacesAndDisplays.Type -string individual "$index" ;;
        choices) plutil -insert AllSpacesAndDisplays.Linked.Content.Choices.1 -dictionary "$index" ;;
        provider) plutil -replace "$desktop.Provider" -string com.apple.wallpaper.choice.aerials "$index" ;;
        files) plutil -replace "$desktop.Files" -array "$index" ;;
        config) plutil -insert "$desktop.Configuration.unknown" -string value "$index" ;;
        blob) plutil -replace "$desktop.Configuration" -data 'bm90YSBwZWxpc3Q=' "$index" ;;
        rotation) plutil -replace "$desktop.Configuration.rotation" -string 1 "$index" ;;
        idle) plutil -insert Idle -dictionary "$index" ;;
        system) plutil -replace "SystemDefault.$choice.Provider" -string other "$index" ;;
        options) plutil -replace AllSpacesAndDisplays.Linked.Content.Shuffle -bool true "$index" ;;
    esac
    refused "$invalid"
done

fresh
plutil -create binary1 "$work/config"
plutil -insert type -string imageFile "$work/config"
plutil -insert url -json '{"relative":"file:///another.jpg"}' "$work/config"
plutil -replace "$desktop.Configuration" -data "$(base64 -i "$work/config")" "$index"
refused 'mismatched embedded URL'
fresh
CONSOLE_UID=504
export CONSOLE_UID
refused 'non-console caller'
unset CONSOLE_UID
mv "$PIANO_USERLAND_ROOT$jpg" "$work/missing"
refused 'missing still'
mv "$work/missing" "$PIANO_USERLAND_ROOT$jpg"

fresh
: > "$calls.fail"
if "$item/live-apply-item.sh" > "$work/log" 2>&1; then fail 'successful apply with failed reload'; fi
cmp "$here/Index.plist" "$backup"
[ -f "$state/reload-pending" ]
rm "$calls.fail"
apply
[ ! -e "$state/reload-pending" ]
[ "$(wc -l < "$calls")" -eq 2 ]
pass 'retry completes a failed apply reload using the original backup'
: > "$calls.fail"
if "$item/live-revert-item.sh" > "$work/log" 2>&1; then fail 'successful revert with failed reload'; fi
cmp "$here/Index.plist" "$index"
cmp "$here/Index.plist" "$backup"
rm "$calls.fail"
revert
[ ! -e "$backup" ]
[ "$(wc -l < "$calls")" -eq 4 ]
pass 'retry completes a failed revert reload'

fresh
cp "$index" "$calls.replace"
if "$item/live-apply-item.sh" > "$work/log" 2>&1; then fail 'ignored lost update at reload'; fi
cmp "$here/Index.plist" "$backup"
[ ! -e "$state/initialized" ]
rm "$calls.replace"
apply
pass 'store rewritten during apply reload keeps the backup and retries'
cp "$index" "$calls.replace"
if "$item/live-revert-item.sh" > "$work/log" 2>&1; then fail 'discarded backup on failed readback'; fi
cmp "$here/Index.plist" "$backup"
rm "$calls.replace"
revert
cmp "$here/Index.plist" "$index"
pass 'rollback retains its backup until readback matches'

fresh
apply
plutil -replace "$desktop.Files.0.relative" -string "$owner" "$index"
cp "$index" "$work/changed"
if "$item/live-revert-item.sh" > "$work/log" 2>&1; then fail 'overwrote later owner choice'; fi
cmp "$work/changed" "$index"
cmp "$here/Index.plist" "$backup"
[ "$(wc -l < "$calls")" -eq 1 ]
pass 'rollback refuses to erase a subsequent desktop edit'

fresh
rm "$index"
login > "$work/login.log" 2>&1 &
pid=$!
sleep 1
cp "$here/Index.plist" "$index"
wait "$pid" || { cat "$work/login.log"; exit 1; }
[ -f "$state/initialized" ]
[ "$(get "Idle.$choice.Files.0.relative" string)" = "$still" ]
plutil -replace "Idle.$choice.Files.0.relative" -string "$owner" "$index"
login
[ "$(get "Idle.$choice.Files.0.relative" string)" = "$owner" ]
[ "$(wc -l < "$calls")" -eq 1 ]
pass 'first login waits for the store and runs only once per account'

fresh
apply &
first=$!
apply &
second=$!
wait "$first" || fail 'first concurrent apply failed'
wait "$second" || fail 'second concurrent apply failed'
cmp "$here/Index.plist" "$backup"
[ "$(wc -l < "$calls")" -eq 1 ]
pass 'concurrent applies serialize and reload once'
echo "$count passed"
