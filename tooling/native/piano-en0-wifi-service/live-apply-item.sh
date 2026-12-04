#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
[ "$#" -eq 0 ] || { echo 'usage: live-apply-item.sh' >&2; exit 2; }
exec "$(dirname "$0")/piano-en0-wifi-service" --live-apply
