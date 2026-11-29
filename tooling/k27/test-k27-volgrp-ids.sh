#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test of k27 0083's decisions (tooling/k27/volgrp-ids/k27_volgrp_ids.h: the file id a paired boot volume reports, its
# inverse, where a by-id lookup goes, the d_ino rewrite), with and without the sanitizers, and the check that patches/k27/0083
# adds that header byte for byte as bsd/vfs/k27_volgrp_ids.h. The kernel side: tooling/k27/test-k27-volgrp-ids.py <xnu>.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/k27-volgrp-ids.XXXXXX")
trap 'rm -rf -- "$T"' EXIT
S=$D/tooling/k27/volgrp-ids
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O2 -I "$S" "$S/test_k27_volgrp_ids.c" -o "$T/test_k27_volgrp_ids"
"$T/test_k27_volgrp_ids"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$S" \
  "$S/test_k27_volgrp_ids.c" -o "$T/test_k27_volgrp_ids_san"
"$T/test_k27_volgrp_ids_san"
python3 "$D/tooling/k27/check-policy-header.py" bsd/vfs/k27_volgrp_ids.h "$S/k27_volgrp_ids.h" "$D"/patches/k27/0083-*.patch
