#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
[ "$#" -eq 1 ] || { echo 'usage: live-revert-item.sh BACKUP' >&2; exit 2; }
exec "$(dirname "$0")/piano-en0-wifi-service" --live-revert "$1"
