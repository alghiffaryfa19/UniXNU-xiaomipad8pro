#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
exec /bin/sh "$(dirname "$0")/piano-aerial-idle-still.sh" revert "$@"
