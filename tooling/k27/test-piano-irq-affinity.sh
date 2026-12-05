#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
scratch=$(mktemp -d "${TMPDIR:-/tmp}/piano-irq-affinity.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
patch=$repo/patches/armcpu/0001-piano-runtime-spi-affinity.patch
git -C "$scratch" --git-dir=/dev/null apply --include=PianoIrqAffinity.h "$patch"
"${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I "$scratch" -o "$scratch/test" -x c++ - <<'CPP'
#include "PianoIrqAffinity.h"
#include <cassert>
#include <cstdio>

int main()
{
    using namespace pianoirqaffinity;
    constexpr uint64_t gic = 0x16000000;
    constexpr uint64_t boot = 0;
    assert(enabled(1, 0, gic));
    assert(!enabled(0, 0, gic));
    assert(!enabled(1, 1, gic));
    assert(!enabled(1, 0, 0x08000000));
    assert(!enabled(2, 0, gic));

    assert(preferred(115) == 0x300);
    assert(preferred(173) == 0x200);
    assert(preferred(297) == 0x100);
    for (uint32_t id = 0; id < 1024; ++id) {
        if (id != 115 && id != 173 && id != 297) {
            assert(preferred(id) == 0);
        }
    }

    assert(route(boot, preferred(115), 3, 0x0e) == 0x300);
    assert(route(boot, preferred(173), 2, 0x0e) == 0x200);
    assert(route(boot, preferred(297), 1, 0x0e) == 0x100);
    assert(route(boot, preferred(297), 1, 0x0c) == boot);
    assert(route(0x10000, preferred(297), -1, 0x0e) == 0x10000);
    assert(route(0x10000, preferred(297), 32, 0x0e) == 0x10000);
    assert(route(0x10000, preferred(27), 1, 0x0e) == 0x10000);
    std::puts("SPI affinity: gates, all INTIDs, ready CPU and boot fallback");
}
CPP
"$scratch/test"
