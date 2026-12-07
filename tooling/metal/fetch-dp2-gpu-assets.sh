#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Fetch the three GPU driver release assets of v0.2.0-dp2 (NativeAdrenoMetal, nam-gl-compiler and the Turnip ICD
# libvulkan_freedreno.dylib), check each one against the SHA-256 and CDHash rows of the release tooling, and stage the
# ssbo-range NAM kit that tooling/w49-ultimate-r5u*/release.py reads under R5U_NAM_KIT (default out/nam-ssbo-range/kit):
# the three binaries, their SHA256SUMS, a copy of each under root/<tablet path>, and trust-cache.tsv.
# The rows (GPU_ASSETS, NAM_DEST, TURNIP_DEST, OLD_NAM, TURNIP_OLD_SHA, TURNIP_OLD_CDHASH, GL_OLD_SHA, GL_OLD_CDHASH)
# are read from release.py as text, because importing it needs the reference job tree. Their source is in this
# repository: the NAM and the GL compiler under tooling/metal/nam-ssbo-range, the ICD from tooling/metal/build-turnip-a830.sh.
# nam-gl-compiler is not the dp2 asset any more but the fix-glcompiler-inputs rebuild of it (built from the kit source by
# host/glcoreir/test-glcoreir-host.sh): the dp2 download fails the row, so R5U_ASSET_DIR holds it with its SHA256SUMS.
#   tooling/metal/fetch-dp2-gpu-assets.sh            download, check and stage
#   tooling/metal/fetch-dp2-gpu-assets.sh --check    check the files of R5U_ASSET_DIR only: no download, nothing written
# R5U_ASSET_DIR   a directory that already holds the three assets and SHA256SUMS (no download)
# R5U_RELEASE     the release tag (v0.2.0-dp2)
# R5U_RELEASE_PY  the release.py that holds the rows (tooling/w49-ultimate-r5u9d/release.py)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
RELEASE_PY=${R5U_RELEASE_PY:-$D/tooling/w49-ultimate-r5u9d/release.py}
RELEASE=${R5U_RELEASE:-v0.2.0-dp2}
REPO_URL=${R5U_RELEASE_URL:-https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download}
KIT=${R5U_NAM_KIT:-out/nam-ssbo-range/kit}
[[ $KIT == /* ]] || KIT=$D/$KIT
NAMES=(NativeAdrenoMetal nam-gl-compiler libvulkan_freedreno.dylib)
case $#:${1:-} in
  0:|1:--check) ;;
  *) echo 'usage: fetch-dp2-gpu-assets.sh [--check]' >&2; exit 2 ;;
esac
check_only=${1:-}

# shellcheck disable=SC2016
eval "$(python3 - "$RELEASE_PY" <<'EOF'
import ast, sys
names, pending = {}, {}
for node in ast.parse(open(sys.argv[1]).read()).body:
    if isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
        pending[node.targets[0].id] = node.value
        try:
            names[node.targets[0].id] = ast.literal_eval(node.value)
        except ValueError:
            pass
def value(v):   # a literal, a tuple of them, or the name of an earlier literal (GPU_ASSETS cites TURNIP_SHA, TURNIP_CDHASH)
    if isinstance(v, ast.Name):
        return names[v.id]
    if isinstance(v, (ast.Tuple, ast.List)):
        return tuple(value(e) for e in v.elts)
    return ast.literal_eval(v)
rows = pending['GPU_ASSETS']
for key_node, row_node in zip(rows.keys, rows.values):
    key = value(key_node).replace('.', '_').replace('-', '_')
    sha, cdhash = value(row_node)
    print(f'{key}_SHA={sha} {key}_CDHASH={cdhash}')
for key in ('NAM_DEST', 'TURNIP_DEST', 'OLD_NAM', 'TURNIP_OLD_SHA', 'TURNIP_OLD_CDHASH', 'GL_OLD_SHA', 'GL_OLD_CDHASH'):
    print(f'{key}={names[key]!r}')
EOF
)"
GL_DEST=$(dirname "$NAM_DEST")/nam-gl-compiler

if [[ -n ${R5U_ASSET_DIR:-} ]]; then
  A=$R5U_ASSET_DIR
else
  [[ -z $check_only ]] || { echo '--check needs R5U_ASSET_DIR' >&2; exit 2; }
  A=$(mktemp -d)
  trap 'rm -rf "$A"' EXIT
  for name in "${NAMES[@]}" SHA256SUMS; do
    echo "fetch $RELEASE/$name"
    curl -fL --proto '=https' --tlsv1.2 -sS -o "$A/$name" "$REPO_URL/$RELEASE/$name"
  done
fi

fail() { echo "fetch-dp2-gpu-assets: $*" >&2; exit 1; }
[[ -f $A/SHA256SUMS ]] || fail "$A/SHA256SUMS is missing"
(cd "$A" && shasum -a 256 -c SHA256SUMS) || fail "SHA256SUMS does not match"
# per asset: the variable prefix of its rows, the expected architecture, the tablet path it is staged under
PREFIXES=(NativeAdrenoMetal nam_gl_compiler libvulkan_freedreno_dylib)
ARCHS=(arm64e arm64 arm64e)
DESTS=("$NAM_DEST" "$GL_DEST" "$TURNIP_DEST")
SHAS=() CDHASHES=()
for i in 0 1 2; do
  name=${NAMES[$i]} p=${PREFIXES[$i]} f=$A/${NAMES[$i]}
  eval "want_sha=\$${p}_SHA; want_cdhash=\$${p}_CDHASH"
  [[ -f $f ]] || fail "$f is missing"
  sha=$(shasum -a 256 "$f" | cut -d' ' -f1)
  [[ $sha == "$want_sha" ]] || fail "$name: SHA-256 $sha is not the release row ${p}_SHA"
  /usr/bin/codesign --verify --strict --ignore-resources "$f" || fail "$name: codesign --verify failed"
  cdhash=$(/usr/bin/codesign -d --verbose=4 "$f" 2>&1 | sed -n 's/^CDHash=//p')
  [[ $cdhash == "$want_cdhash" ]] || fail "$name: CDHash $cdhash is not the release row ${p}_CDHASH"
  archs=$(/usr/bin/lipo -archs "$f")
  [[ $archs == "${ARCHS[$i]}" ]] || fail "$name: expected a single ${ARCHS[$i]} slice, got '$archs'"
  SHAS+=("$sha") CDHASHES+=("$cdhash")
  printf '%-26s %s  %s  %s  %s\n' "$name" "$archs" "$sha" "$cdhash" "$(stat -f %z "$f")"
done
[[ -z $check_only ]] || { echo "all three assets match the rows of $RELEASE_PY"; exit 0; }

mkdir -p "$KIT/root$(dirname "$NAM_DEST")" "$KIT/root$(dirname "$TURNIP_DEST")"
for name in "${NAMES[@]}"; do cp -p "$A/$name" "$KIT/$name"; done
cp -p "$A/SHA256SUMS" "$KIT/SHA256SUMS"
for i in 0 1 2; do cp -p "$A/${NAMES[$i]}" "$KIT/root${DESTS[$i]}"; done
# The rows repack.py reads: the NAM it adds; the GL compiler it adds, the fetched one replacing the base package's dp2
# worker (GL_OLD_* is the previous CDHash); and the base package's ICD by SHA-256, the t22 build (TURNIP_OLD_*) that the
# fetched ICD replaces.
{
  printf 'tablet_path\tarch\tsha256\tcdhash\tprevious_cdhash\thash_type\tflags\tcategory\tlead_action\n'
  printf '%s\tarm64e\t%s\t%s\t%s\t2\t0\t0\tadd\n' "$NAM_DEST" "${SHAS[0]}" "${CDHASHES[0]}" "$OLD_NAM"
  printf '%s\tarm64\t%s\t%s\t%s\t2\t0\t0\tadd\n' "$GL_DEST" "${SHAS[1]}" "${CDHASHES[1]}" "$GL_OLD_CDHASH"
  printf '%s\tarm64e\t%s\t%s\t%s\t2\t0\t0\tpresent\n' "$TURNIP_DEST" "$TURNIP_OLD_SHA" "$TURNIP_OLD_CDHASH" "$TURNIP_OLD_CDHASH"
} > "$KIT/trust-cache.tsv"
echo "staged $KIT (R5U_NAM_KIT): trust-cache.tsv, SHA256SUMS, root/$NAM_DEST"
