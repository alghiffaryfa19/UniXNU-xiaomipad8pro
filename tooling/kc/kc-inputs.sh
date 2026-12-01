# SPDX-License-Identifier: GPL-2.0-or-later
# Shared by the KC and native image entry points. Call from the caller's working directory.

kc_select_line() {
  local implied=
  local builder=${KC_BUILDER:-}
  if [ "${builder##*/}" = kc-build273-piano.py ]; then implied=k273; fi
  KC_LINE=${KC_LINE:-${implied:-k27}}
  case $KC_LINE in
    k27|k273) ;;
    *) echo "KC_LINE=$KC_LINE: expected k27 or k273" >&2; return 2 ;;
  esac
  if [ -n "$implied" ] && [ "$KC_LINE" != "$implied" ]; then
    echo "KC_LINE=$KC_LINE disagrees with KC_BUILDER=$KC_BUILDER" >&2
    return 2
  fi
  export KC_LINE
}

kc_resolve_base() {
  local repo=$1 parent standalone
  if [ "$KC_LINE" = k273 ]; then
    standalone=${K273_KC:-${K273_INPUTS:-$repo/out/inputs/k273}/kc/kc273-mac17j.bin}
  else
    standalone=${K27_KC:-$repo/out/inputs/k27/kc27.bin}
  fi
  if [ -n "${PIANO_K27_TREE:-}" ] && [ -z "${K27_RECIPE_DIR:-}" ] &&
     [ -z "${K27_KC:-${K273_KC:-}}" ] &&
     { [ -z "${KC_BASE:-}" ] && [ ! -f "$standalone" ] || [[ ${KC_BASE:-} != /* && -n ${KC_BASE:-} && ! -f $KC_BASE ]]; }; then
    . "$repo/tooling/k27/k27-tree.sh"
    KC_BASE=$PIANO_K27_TREE/${KC_BASE:-out/kc/kc27.bin}
  fi
  KC_BASE=${KC_BASE:-$standalone}
  parent=$(cd "$(dirname "$KC_BASE")" && pwd) || return
  KC_BASE=$parent/$(basename "$KC_BASE")
  if [ "$KC_LINE" = k273 ] || [ -n "${K27_RECIPE_DIR:-}" ] || [ -z "${PIANO_K27_TREE:-}" ]; then
    python3 "$repo/tooling/repro/k27-inputs.py" kc "$KC_LINE" "$KC_BASE" || return
  fi
  export KC_BASE
}
