# w49-r5u5 host tools

r5u5 = the Round 5 daily ESP with the r5u5 kernel collection (Round 5's KC relinked with exactly one source change: the
PianoA830 GPU tsens sensor-fault latch fix), r5u's ADT (`piano-audio-mic-quad=0` in the macOS tail) and the Round 5
Data stage (old per-tool launch agents, no Piano Monitor fold) with NativeAdrenoMetal swapped (`R5U5_NAM`, default
nam-r6c-f1 a0274dcf). The trust cache keeps Round 5's and r5u's additive sets and adds the selected NAM. The fallback
is plain Round 5 (KC, ADT, boot configuration and userland) with the same trust set under a distinct module UUID.

The KC is linked by the job's `scripts/link-r5u5.py` (two links, byte-identical) before `repack.py` runs.
Run from the job directory with `SYSOPT_PAD=pad2|pad1`, `TMPDIR=$PWD/tmp`: `repack.py`, then `preflight.py` (file-backed
installer replays) inside `confined-installer-fixtures`, then `seal.py`. Pad 2 daily first, then Pad 1 daily, then the
fallbacks (`R5U5_VARIANT=fallback`, replays from the installed predecessor, `R5U5_REPLAY=from_daily` and `return_daily`).
