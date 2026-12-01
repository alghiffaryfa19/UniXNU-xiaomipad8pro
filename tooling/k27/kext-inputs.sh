# SPDX-License-Identifier: GPL-2.0-or-later
# Resolve a native kext's compile inputs. The build receipt publishes K27_RECIPE_DIR.
if [ -n "${K27_RECIPE_DIR:-}" ]; then
  K27_KEXT_TREE=$K27_RECIPE_DIR
  if [ "${1:-}" = headers ]; then
    : "${K27_KEXT_HEADERS:?set the directory with the verified kext header inputs}"
    python3 -B "$D/tooling/kernel/build-kernel.py" --check-kext-headers || exit
    K27_HEADER_ROOT=$K27_KEXT_HEADERS
    if [ -n "${K27_XNU_PRIVATE_HEADERS:-}" ]; then
      python3 -B "$D/tooling/kernel/build-kernel.py" --check-xnu-private-headers || exit
      K27_PRIVATE_HEADERS=$K27_XNU_PRIVATE_HEADERS
    else
      K27_PRIVATE_HEADERS=$K27_RECIPE_DIR/../../xnu/osfmk
    fi
  fi
else
  . "$D/tooling/k27/k27-tree.sh"
  K27_KEXT_TREE=$PIANO_K27_TREE
  K27_HEADER_ROOT=$K27_KEXT_TREE/out/x12377
  K27_PRIVATE_HEADERS=$K27_HEADER_ROOT/xnu-m/osfmk
fi
