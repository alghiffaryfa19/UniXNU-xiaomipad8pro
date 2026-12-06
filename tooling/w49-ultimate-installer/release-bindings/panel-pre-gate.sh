#!/bin/sh
# Check display metadata in the active SSH session. The installer verifies scanout separately.
set -eu
fail() { echo "panel pre-gate FAIL: $*" >&2; exit 1; }
identity() {
    boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid) && ws=$(/usr/bin/pgrep -x WindowServer) || return 1
    case "$ws" in ''|*[!0-9]*) return 1 ;; esac
    [ -n "$boot" ] && printf '%s/%s\n' "$boot" "$ws"
}
session=$(identity) || fail 'boot or WindowServer unavailable'
mode=$(/usr/sbin/sysctl -n machdep.piano_dpu_initial_mode) || fail 'missing initial-mode counters'
echo "machdep.piano_dpu_initial_mode $mode"
/usr/sbin/sysctl machdep.piano_dpu_idle_state || :
panel=$(/usr/bin/osascript -l JavaScript 2>&1 <<'JXA'
function numeric(name, raw, integer) {
    if (typeof raw !== 'number' && !(typeof raw === 'string' &&
            /^[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:e[+-]?[0-9]+)?$/i.test(raw.trim())))
        throw new Error('invalid ' + name + ' (' + JSON.stringify(raw) + ')');
    var value = Number(raw);
    if (!Number.isFinite(value) || (integer && !Number.isSafeInteger(value)))
        throw new Error('invalid ' + name + ' (' + String(raw) + ')');
    return value;
}
function listDisplays(limit, displays, count) {
    var status = numeric('CGGetOnlineDisplayList status',
                         $.CGGetOnlineDisplayList(limit, displays, count), true);
    if (status !== 0) throw new Error('CGGetOnlineDisplayList returned ' + status);
    return numeric('online display count', count[0], true);
}
function run() {
    try {
        ObjC.import('CoreGraphics');
        var count = Ref(), main = Ref();
        var online = listDisplays(0, null, count);
        if (online !== 1) return 'panel check: expected one online display, found ' + online;
        online = listDisplays(1, main, count);
        if (online !== 1) return 'panel check: expected one online display, found ' + online;
        var id = numeric('displayID', main[0], true);
        if (id <= 0 || id > 4294967295) throw new Error('invalid displayID (' + id + ')');
        var mode = $.CGDisplayCopyDisplayMode(id);
        if (!mode) throw new Error('CGDisplayCopyDisplayMode returned no mode');
        var options = $.NSMutableDictionary.dictionary;
        options.setObjectForKey($.NSNumber.numberWithBool(true), ObjC.castRefToObject($.kCGDisplayShowDuplicateLowResolutionModes));
        var modes = $.CGDisplayCopyAllDisplayModes(id, options);
        if (!modes) throw new Error('CGDisplayCopyAllDisplayModes returned no modes');
        var w = numeric('width', $.CGDisplayModeGetPixelWidth(mode), true);
        var h = numeric('height', $.CGDisplayModeGetPixelHeight(mode), true);
        var n = numeric('mode count', $.CFArrayGetCount(modes), true);
        var hz = numeric('refresh', $.CGDisplayModeGetRefreshRate(mode), false);
        var result = 'displayID=' + id + ' pixels=' + w + 'x' + h + ' modes=' + n + ' hz=' + hz;
        // either orientation of the native 3200x2136 panel (portrait = 2136x3200 after auto-rotate)
        if (!((w === 3200 && h === 2136) || (w === 2136 && h === 3200)) || (n !== 25 && n !== 50) ||
                !(Math.abs(hz - 120) <= 0.5 || Math.abs(hz - 60) <= 0.5))
            return 'panel check: mode mismatch: ' + result;
        return result;
    } catch (error) {
        return 'panel check: bridge failure: ' + (error.message || String(error));
    }
}
JXA
) || fail "panel check: bridge failure: ${panel:-osascript returned no diagnostic}"
case "$panel" in 'panel check: '*) fail "$panel";; esac
echo "$session $panel"
printf '%s\n' "$mode" | PANEL="$panel" LC_ALL=C /usr/bin/awk '
    BEGIN {
        panel = ENVIRON["PANEL"]
        if (panel !~ /^displayID=[1-9][0-9]* pixels=(3200x2136|2136x3200) modes=(25|50) hz=[0-9]+([.][0-9]+)?$/) exit 1
        split(panel, fields, " ")
        id = substr(fields[1],11) + 0
        modes = substr(fields[3],7) + 0
        hz = substr(fields[4],4) + 0
        if (id > 4294967295 || !((hz >= 59.5 && hz <= 60.5) || (hz >= 119.5 && hz <= 120.5))) exit 1
    }
    {for (i=1; i<=NF; i++) {
        if (split($i,v,"=")==2 && v[2] ~ /^[0-9]+$/) c[v[1]]=v[2]+0
    }}
    END { if (!("start_failed" in c) || c["start_failed"] || !("verified" in c) ||
              !("fallback" in c) || !("firmware" in c) || !("start_retries" in c)) exit 1
          if (modes == 50) exit !c["verified"]
          if (hz < 90) exit !(c["fallback"] || c["firmware"])
          exit !(c["verified"] || c["fallback"]) }
' || fail 'panel check: invalid panel output or refresh disagrees with the initial-mode decision'
[ "$(identity)" = "$session" ] || fail 'boot or WindowServer changed'
echo 'panel pre-gate PASS'
