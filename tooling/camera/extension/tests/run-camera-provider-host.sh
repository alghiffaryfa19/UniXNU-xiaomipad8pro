#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run the CMIO and CPU output tests in CI without IOSurface or VideoToolbox services.
set -eu
exec bash "$(dirname "$0")/run-host.sh" --local-buffers
