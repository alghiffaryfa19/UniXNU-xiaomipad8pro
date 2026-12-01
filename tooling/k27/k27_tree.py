# SPDX-License-Identifier: GPL-2.0-or-later
"""Resolve the explicitly selected, deprecated recipe checkout."""

import os
from pathlib import Path


def k27_tree():
    value = os.environ.get('PIANO_K27_TREE')
    if value and (tree := Path(value).expanduser()).is_dir():
        return tree
    raise SystemExit('Set K27_RECIPE_DIR to the standalone compile recipes, or explicitly set PIANO_K27_TREE '
                     'to an existing legacy build (docs/ci.md).')
