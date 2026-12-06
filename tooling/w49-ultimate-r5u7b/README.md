# w49-r5u7 host tools

r5u7 = r5u6 + ONE kernel-collection change: PianoTouch keeps the busy pace while the controller is active
(fix-touch-busy-pace e95034ab). The KC is linked by the job's `scripts/link-r5u7.py` (r5u6's KC recipe, every object
pinned by sha256 to r5u6's `proofs/kc-r5u3/inputs.json` except PianoTouch.o; a control link reproduces r5u6's KC
1b46be45 byte for byte). ADT, boot configuration, trust cache (r5u6's module identity kept) and userland are r5u6's;
the predecessor is the installed r5u6 daily. Only the daily is built; the r5u6 fallbacks are kept.

Run from the job directory with `SYSOPT_PAD=pad2|pad1`, `TMPDIR=$PWD/tmp`: `repack.py`, then `preflight.py`
(file-backed installer replays) inside `confined-installer-fixtures`, then `seal.py`.
