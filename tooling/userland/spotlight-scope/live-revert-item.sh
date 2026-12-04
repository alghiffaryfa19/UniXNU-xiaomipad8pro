#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
[ "$#" = 1 ] || { echo 'usage: live-revert-item.sh BACKUP' >&2; exit 2; }
exec /bin/sh "$(dirname "$0")/live-apply-item.sh" --revert "$1"
