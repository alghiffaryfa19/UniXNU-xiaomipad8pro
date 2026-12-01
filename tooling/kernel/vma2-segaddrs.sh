#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Fixed vma2 layout from the maintainer's k27-tree overlay. See UPSTREAM.
set -euo pipefail
base=0xfffffff007004000
addr() { printf -- ' -Wl,-segaddr,%s,0x%x' "$1" "$((base + $2))"; }
printf '%s' '-Wl,-rename_section,__TEXT,__cstring,__TEXT_EXEC,__cstring'
addr __TEXT 0x4000
addr __DATA_CONST 0x810000
addr __LASTDATA_CONST 0x9f0000
addr __TEXT_EXEC 0x2d6c000
addr __KLD 0x3834000
addr __LAST 0x3840000
addr __KLDDATA 0x3a54000
addr __DATA 0x3a5c000
addr __BOOTDATA 0x3bc0000
addr __PRELINK_TEXT 0x3844000
offset=0x3ca4000
for name in __PRELINK_DATA __PRELINK_INFO __PLK_TEXT_EXEC __PLK_DATA_CONST __PLK_LLVM_COV __PLK_LINKEDIT; do
  addr "$name" "$offset"
  offset=$((offset + 0x4000))
done
addr __LINKINFO 0x3e00000
printf '\n'
