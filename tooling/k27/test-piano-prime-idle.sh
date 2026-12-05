#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
scratch=$(mktemp -d "${TMPDIR:-/tmp}/piano-prime-idle.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
patch=$repo/patches/k27/0101-k27-edge-prime-cpu.patch
git -C "$scratch" --git-dir=/dev/null apply --include='*/piano_prime_idle.h' "$patch"

# Compile the production selector with stand-ins for XNU's bitmap and pset primitives.
cat > "$scratch/selector.c" <<'C'
#include "piano_prime_idle.h"
#include <assert.h>
#include <stdio.h>

#define ARM64_BOARD_CONFIG_BCM2837 1
#define __AMP__ 1
#define PSET_AMP_P 1
#define os_atomic_inc(address, order) (++*(address))
struct test_pset { int pset_type; };
typedef const struct test_pset *processor_set_t;
static int piano_prime_cpu = -1;
static uint64_t piano_prime_idle_picks;

static int lsb_first(uint64_t map) { return map ? __builtin_ctzll(map) : -1; }
static int lsb_next(uint64_t map, int prev)
{
    return prev < 63 ? lsb_first(map & (UINT64_MAX << (prev + 1))) : -1;
}
C
printf 'static inline int\n' >> "$scratch/selector.c"
sed -n '/^+sched_pick_idle_cpu(/,/^+}/s/^+//p' "$patch" >> "$scratch/selector.c"
cat >> "$scratch/selector.c" <<'C'

int main(void)
{
    const struct test_pset perf = {PSET_AMP_P}, eff = {0};
    const uint64_t two = (UINT64_C(1) << 6) | (UINT64_C(1) << 7);
    assert(piano_is_prime_affinity(0x10000));
    assert(piano_is_prime_affinity(0x10100));
    assert(!piano_is_prime_affinity(0x500));
    assert(!piano_is_prime_affinity(0x10200));

    assert(sched_pick_idle_cpu(&perf, two, 7, true) == 6);  // default wraps
    assert(sched_pick_idle_cpu(&perf, two, 6, true) == 7);  // default rotates
    assert(piano_prime_idle_picks == 0);

    piano_prime_cpu = 7;
    assert(sched_pick_idle_cpu(&perf, two, 7, true) == 7);
    assert(sched_pick_idle_cpu(&perf, two, -1, false) == 7);
    assert(piano_prime_idle_picks == 2);
    assert(sched_pick_idle_cpu(&perf, UINT64_C(1) << 6, 7, true) == 6);
    assert(sched_pick_idle_cpu(&eff, two, 7, true) == 6);
    assert(sched_pick_idle_cpu(&perf, 0, 7, true) == -1);
    piano_prime_cpu = 64;
    assert(sched_pick_idle_cpu(&perf, two, 7, true) == 6);
    assert(piano_prime_idle_picks == 2);
    puts("Prime selector: default rotation, preference, masked-out, E pset, empty and invalid CPU");
}
C
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I "$scratch/osfmk/kern" "$scratch/selector.c" -o "$scratch/test"
"$scratch/test"
