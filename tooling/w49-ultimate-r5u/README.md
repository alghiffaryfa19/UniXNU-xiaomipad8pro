> Maintainer tooling (the round-6c packaging record for the developers' reference units); not a user installer. Public path:
> [docs/INSTALL.en.md](../../docs/INSTALL.en.md).

# Round 6c host tools

Round 6c keeps the r6b fallback ESP's kernel collection, ADT and boot configuration byte for byte and rebuilds only the
additive userland trust-cache module. The daily Data stage is fix-bg-one-tool's stage (e877b398, built on the installed
Round 5 stage) with NAM nam-shadercache-names; the stage installer changes, so the release bindings carry a two-entry
checksum-bound stage transition. The fallback pairs the same trust cache (distinct module UUID) with the r6b fallback userland.

Run from the job directory with `SYSOPT_PAD=pad2|pad1`, `TMPDIR=$PWD/tmp`: `repack.py`, then `preflight.py` (file-backed
installer replays), then `seal.py`. Pad 2 daily first, then Pad 1 daily. For each fallback set `R6C_VARIANT=fallback` and run
the preflight from the installed predecessor, with `R6C_REPLAY=from_daily` and `R6C_REPLAY=return_daily`, before sealing.
