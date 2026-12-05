# Upstream tracking

Parts of this port are built on fast-moving upstream projects. Falling behind them costs more than
keeping up: on 2026-12-05 the Metal driver's translation layer was found to be about 9,800 commits
behind its upstream, which had meanwhile replaced the runtime we were patching and already contained
most of the performance work we had started to redo by hand. This page is the rule that prevents a
repeat.

## What we track

| Component | Upstream | Our pin lives in | Upstream pace (2026-12) |
|---|---|---|---|
| Metal translator + runtime | https://github.com/steelbrain/metal2vulkan (`master`) and the fork https://github.com/UniXNU/metal2vulkan (`development`) | the bridge manifest's `translator_commit` | ~250 commits/day, beta, API still changing |
| Metal plug-in / adapter | https://github.com/UniXNU/AdrenoMetal (`main`) | the adapter commit in the bridge manifest | ~20 commits/day |
| Vulkan driver (Turnip) | Mesa `main`, `src/freedreno` | the Mesa pin of the Turnip build | steady; a8xx work ongoing |
| Kernel-side references | Linux for this board (the mainline port), Qualcomm drivers | reference only, not linked | follow releases |
| Driver lineage | https://github.com/Droid-VM/UniXNU (`drivers/NativeMetal` and inputs) | reference | follow |

## Rules

1. **Upstream first.** Before designing or implementing any change in a tracked component, read the
   upstream state for that path (merge-base, changelog, open merge requests). A change that upstream
   already has is taken from upstream, not rewritten. This applies to our own lineage (AdrenoMetal,
   metal2vulkan) exactly as it does to Mesa and Linux.
2. **Check twice a week.** Every Monday and Thursday the upstream check runs (see below) and reports,
   per component: commits behind, days behind, upstream changes that touch paths we patch, new tags.
3. **Rebase on a schedule, not on pain.** The translator/runtime and the adapter are rebased at least
   every two weeks, and immediately when (a) upstream tags a release, (b) upstream changes a path we
   carry a patch for, or (c) the check shows more than 14 days or 3,000 translator commits behind.
   Mesa is re-pinned at least monthly and whenever a freedreno/Turnip fix for our GPU generation lands.
4. **Keep the local delta small and named.** Every local patch is classified: *upstreamable* (offer it),
   *port-specific* (keep, documented) or *temporary* (has an owner and a removal condition). The list
   lives next to the pin. A rebase that drops a patch says why.
5. **A rebase is qualified like a driver change.** Out-of-process kit on a tablet first, then the
   in-process candidate, then an image; the previous pin stays installable until the new one passes.
6. **Give back.** Fixes and measurements that are not specific to this port (tile-GPU results, missing
   features, bugs) are listed as contribution candidates at each rebase; filing them is a maintainer
   decision.

## The check

`tooling/upstream/upstream-check.sh` fetches the tracked upstreams into a scratch clone (never pushes),
compares them with the pins and prints one line per component: pin, upstream head, commits and days
behind, and the upstream commits since the pin that touch paths in our patch list. Exit status 1 means
a rule-3 threshold is exceeded.

## The whole organisation is upstream (2026-12-05)

The sibling device port for the Xiaomi Pad 6S Pro (`UniXNU-sheng`), the core repository (`UniXNU`), the per-driver
repositories and the standalone native Metal driver (`NativeMetal`) move quickly and are reference for every lane, not only
for the Metal translator. `upstream-check.sh` therefore lists every repository of the organisation by last push and marks
repositories that moved in the last week or are not in the pins file. A new repository is a direction signal: read its
README before any design or performance work in that area.
