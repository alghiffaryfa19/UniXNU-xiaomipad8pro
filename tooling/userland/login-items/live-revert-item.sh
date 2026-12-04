#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
exec /bin/sh "$(dirname "$0")/migrate.sh" revert
