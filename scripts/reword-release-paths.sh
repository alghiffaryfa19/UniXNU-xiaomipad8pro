#!/bin/bash
# reword-release-paths.sh [TIP]: release-prep B2 (2026-12-02). Exactly two commits in the c17 range carry home-scratch
# paths in their MESSAGES: a721024a (line 3, the "cand-osswitch" worktree path under the host scratch root) and 3e3db868
# (line 19, the "cand-quiet" worktree path). Both are unpublished (not on main). This script rewrites ONLY
# those two messages on a COPY branch (release-candidate-reworded, created from TIP, default the release candidate
# 58e1934d) by replacing the host home-scratch prefix (the maintainer's $HOME/scratch) with the repo's public build-dir
# prefix out/ — the same convention as the export scrub table (a git-ignored location, no home path). It verifies, commit
# by commit over the whole range, that ONLY the messages changed: pairwise tree equality, pairwise author/committer/date
# equality, and byte-equal messages everywhere except the two commits (whose new messages differ only by the substitution
# and contain no home path).
# main is never touched (the branch is new; the script refuses to run if main's sha changes; the range is main..TIP so
# commits on main are not rewritten and keep their hashes). Re-runnable: it recreates the copy branch from TIP each run.
#   scripts/reword-release-paths.sh            # release candidate tip 58e1934d
#   scripts/reword-release-paths.sh <tip-sha>  # another base
set -euo pipefail
TIP=${1:-58e1934d}
BRANCH=release-candidate-reworded
A=a721024a2ddf6daec354a575840d83edf2bd97b9
B=3e3db8682e482422b9ad39fc4f734124c79966d4
OLD_PREFIX="$HOME/scratch/"   # the maintainer's host scratch root; the scrub-table convention publishes it as out/
NEW_PREFIX=out/
git rev-parse --verify --quiet "$TIP^{commit}" >/dev/null || { echo "reword: no such commit: $TIP"; exit 2; }
[ "$(git rev-list --count main.."$TIP")" -gt 0 ] || { echo "reword: empty range main..$TIP"; exit 2; }   # main and the RC have diverged (main is NOT an ancestor): the range excludes main's own side
MAIN_BEFORE=$(git rev-parse main)
# only these two commits may be reworded: check both are in the range and everything else about them is what we expect
for c in "$A" "$B"; do
  git merge-base --is-ancestor "$c" "$TIP" || { echo "reword: $c is not in main..$(git rev-parse --short "$TIP")"; exit 2; }
  git merge-base --is-ancestor "$c" main && { echo "reword: $c is already on main; refusing (never touches main)"; exit 2; }
  git log -1 --format=%B "$c" | grep -qF "$OLD_PREFIX" || { echo "reword: $c does not carry $OLD_PREFIX any more (already reworded upstream?)"; exit 2; }
done
ORIGHEAD=$(git symbolic-ref --short -q HEAD)   # restore this checkout at the end (filter-branch needs a clean worktree)
git checkout -q --detach "$TIP"
git branch -f "$BRANCH" "$TIP"
ORIG=$(git rev-list --reverse main.."$BRANCH")
# the msg-filter fires for every commit in the range; keyed on the ORIGINAL sha, everything else passes through byte-for-byte
FILTER_BRANCH_SQUELCH_WARNING=1 git filter-branch -f --msg-filter "
  if [ \"\$GIT_COMMIT\" = \"$A\" ] || [ \"\$GIT_COMMIT\" = \"$B\" ]; then
    sed \"s|$OLD_PREFIX|$NEW_PREFIX|g\"
  else
    cat
  fi
" -- "$BRANCH" ^main >/dev/null
fail=0
NEW=($(git rev-list --reverse main.."$BRANCH"))   # shas: word-splitting safe (bash 3.2: no mapfile)
ORIG=($ORIG)
[ "${#NEW[@]}" = "${#ORIG[@]}" ] || { echo "reword: commit count changed (${#ORIG[@]} -> ${#NEW[@]})"; fail=1; }
if [ $fail = 0 ]; then
  reworded=0
  for i in "${!ORIG[@]}"; do
    o=${ORIG[$i]}; n=${NEW[$i]}
    # trees must be identical, identity must be preserved
    [ "$(git rev-parse "$o^{tree}")" = "$(git rev-parse "$n^{tree}")" ] || { echo "reword: TREE MISMATCH at $o -> $n"; fail=1; }
    [ "$(git log -1 --format='%an|%ae|%aI|%cn|%ce|%cI' "$o")" = "$(git log -1 --format='%an|%ae|%aI|%cn|%ce|%cI' "$n")" ] || { echo "reword: IDENTITY CHANGE at $o -> $n"; fail=1; }
    om=$(git log -1 --format=%B "$o"); nm=$(git log -1 --format=%B "$n")
    if [ "$om" = "$nm" ]; then
      [ "$o" = "$n" ] || { echo "reword: $o unchanged message but sha changed (parent rewritten: expected for descendants)"; }
    else
      # a reworded commit: the message must differ ONLY by the path substitution, and the result must be clean
      [ "$o" = "$A" ] || [ "$o" = "$B" ] || { echo "reword: UNEXPECTED reword of $o"; fail=1; }
      want=$(printf '%s' "$om" | sed "s|$OLD_PREFIX|$NEW_PREFIX|g")
      [ "$nm" = "$want" ] || { echo "reword: $o message is not the expected substitution"; fail=1; }
      grep -qF "$OLD_PREFIX" <<<"$nm" && { echo "reword: $n still carries $OLD_PREFIX"; fail=1; }
      grep -q '/Users/' <<<"$nm" && { echo "reword: $n still carries a /Users/ path"; fail=1; }
      reworded=$((reworded + 1))
    fi
  done
  [ $reworded = 2 ] || { echo "reword: expected exactly 2 reworded messages, got $reworded"; fail=1; }
fi
[ "$(git rev-parse main)" = "$MAIN_BEFORE" ] || { echo "reword: MAIN MOVED during the rewrite — investigate"; fail=1; }
if [ $fail = 0 ]; then
  git update-ref -d "refs/original/refs/heads/$BRANCH" 2>/dev/null || true   # originals stay reachable via the untouched $TIP
  echo "reword: OK: $BRANCH = $(git rev-parse --short "$BRANCH") (from $(git rev-parse --short "$TIP")); exactly 2 messages reworded (${OLD_PREFIX} -> ${NEW_PREFIX}); $(git rev-list --count main.."$BRANCH") commits verified pairwise (trees, identity); main untouched at $(git rev-parse --short "$MAIN_BEFORE")"
  echo "reword: the reworded messages now read:"
  for c in $(git rev-list --reverse main.."$BRANCH"); do
    m=$(git log -1 --format=%B "$c"); printf '%s' "$m" | grep -qF "$NEW_PREFIX" && echo "  $(git rev-parse --short "$c"): $(printf '%s' "$m" | grep -oE 'out/[A-Za-z0-9._/-]*' | head -1)"
  done
else
  echo "reword: FAILED; the copy branch $BRANCH is left in place for inspection (main untouched)"
fi
[ -z "$ORIGHEAD" ] || git checkout -q "$ORIGHEAD"   # the caller's checkout is restored; the branch ref is untouched by the rewrite
exit $fail
