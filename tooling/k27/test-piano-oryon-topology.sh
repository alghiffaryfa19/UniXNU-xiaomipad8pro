#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
scratch=$(mktemp -d "${TMPDIR:-/tmp}/piano-oryon-topology.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
patch=$repo/patches/k27/0100-k27-piano-oryon-topology.patch
git -C "$scratch" --git-dir=/dev/null apply --include='*/piano_oryon_topology.h' "$patch"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I "$scratch/osfmk/arm64" -o "$scratch/test" -x c - <<'C'
#include "piano_oryon_topology.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    uint32_t ids[] = {0, 0x100, 0x200, 0x300, 0x400, 0x500, 0x10000, 0x10100};
    assert(piano_oryon_affinities_match(ids, 8));
    for (unsigned i = 0; i < 8; ++i) {
        assert(piano_oryon_cluster_id(ids[i]) == (i >= 6));
    }
    assert(!piano_oryon_affinities_match(ids, 7));
    assert(!piano_oryon_affinities_match(ids, 9));
    ids[7] = 0x10000;
    assert(!piano_oryon_affinities_match(ids, 8));
    ids[7] = 0x700;
    assert(!piano_oryon_affinities_match(ids, 8));
    puts("Oryon topology: topology and cluster IDs, 4 malformed/foreign affinity lists");
}
C
"$scratch/test"
