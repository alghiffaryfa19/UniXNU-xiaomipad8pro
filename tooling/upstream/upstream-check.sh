#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Report how far the tracked upstreams are ahead of our pins (docs/upstream-tracking.md). Read-only:
# fetches into a scratch clone, never pushes. Usage: upstream-check.sh [SCRATCH_DIR]
# Pins are read from the environment or a pins file (one "name commit" pair per line):
#   UPSTREAM_PINS=path/to/pins.txt   lines: translator <sha> | adapter <sha> | mesa <sha>
set -u
scratch=${1:-${UPSTREAM_SCRATCH:-$HOME/scratch/upstream-check}}
pins=${UPSTREAM_PINS:-}
mkdir -p "$scratch" || exit 2
pin() { [ -n "$pins" ] && [ -r "$pins" ] && awk -v n="$1" '$1==n {print $2; exit}' "$pins"; }
rc=0
check() { # name url branch max_days max_commits
    name=$1 url=$2 branch=$3 max_days=$4 max_commits=$5
    dir="$scratch/$name.git"
    [ -d "$dir" ] || git init -q --bare "$dir" || return
    if ! git -C "$dir" fetch -q --no-tags --filter=blob:none "$url" "+refs/heads/$branch:refs/remotes/up/$branch" 2>/dev/null; then
        echo "$name: FETCH FAILED ($url $branch)"; rc=2; return
    fi
    head=$(git -C "$dir" rev-parse --short=10 "up/$branch")
    headdate=$(git -C "$dir" log -1 --format=%cs "up/$branch")
    p=$(pin "$name")
    if [ -z "$p" ] || ! git -C "$dir" cat-file -e "$p^{commit}" 2>/dev/null; then
        echo "$name: upstream $branch $head ($headdate); pin ${p:-unset} not found upstream (local-only base or unset)"; return
    fi
    behind=$(git -C "$dir" rev-list --count "$p..up/$branch")
    pindate=$(git -C "$dir" log -1 --format=%ct "$p"); now=$(git -C "$dir" log -1 --format=%ct "up/$branch")
    days=$(( (now - pindate) / 86400 ))
    flag=ok; if [ "$days" -gt "$max_days" ] || [ "$behind" -gt "$max_commits" ]; then flag=REBASE-DUE; rc=1; fi
    echo "$name: pin ${p:0:10} upstream $head ($headdate) behind $behind commits, $days days: $flag"
}
check translator https://github.com/steelbrain/metal2vulkan master 14 3000
check translator-fork https://github.com/UniXNU/metal2vulkan development 14 3000
check adapter https://github.com/UniXNU/AdrenoMetal main 14 300
check mesa https://gitlab.freedesktop.org/mesa/mesa.git main 31 100000
# The whole upstream organisation is upstream (2026-12-05): a repository we do not pin yet, or one that
# moved since the last check, is a direction signal. List every repository by last push; mark the ones
# newer than UPSTREAM_ORG_DAYS (default 7) and the ones absent from the pins file.
if command -v gh >/dev/null 2>&1; then
  echo "== organisation UniXNU: repositories by last push"
  gh api orgs/UniXNU/repos --paginate -q '.[] | "\(.pushed_at) \(.name) \(.created_at)"' 2>/dev/null | sort -r |
  while read -r pushed name created; do
    flag=""
    [ -n "${UPSTREAM_PINS:-}" ] && ! grep -q "UniXNU/$name" "$UPSTREAM_PINS" 2>/dev/null && flag="$flag NOT-PINNED"
    age=$(( ( $(date -u +%s) - $(date -u -j -f %Y-%m-%dT%H:%M:%SZ "$pushed" +%s 2>/dev/null || echo 0) ) / 86400 ))
    [ "$age" -le "${UPSTREAM_ORG_DAYS:-7}" ] && flag="$flag MOVED-${age}d"
    echo "  $pushed $name (created ${created%%T*})$flag"
  done
else
  echo "== organisation UniXNU: gh not available, listing skipped"; rc=1
fi
exit $rc
