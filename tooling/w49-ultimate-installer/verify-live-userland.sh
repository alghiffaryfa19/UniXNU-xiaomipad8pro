#!/bin/sh
set -eu
umask 077
here=$(CDPATH='' cd -P -- "$(dirname -- "$0")" && pwd)
exec "${PAD_INSTALL_PYTHON:-python3}" -B "$here/pad_install.py" verify-live "$@"
