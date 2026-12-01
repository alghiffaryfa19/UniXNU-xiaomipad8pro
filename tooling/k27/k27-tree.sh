# SPDX-License-Identifier: GPL-2.0-or-later
# Source only when a caller explicitly selects the deprecated tree override.
if [ ! -d "${PIANO_K27_TREE:-}" ]; then
  echo 'Use standalone kernel and recipe inputs (docs/ci.md), or set PIANO_K27_TREE to an existing legacy build.' >&2
  exit 1
fi
export PIANO_K27_TREE
