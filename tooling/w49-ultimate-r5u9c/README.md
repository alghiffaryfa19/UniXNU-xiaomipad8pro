# w49-r5u9 host tools

r5u9 = the sealed r5u8 set of each pad (KC e52de43e, ADT byte-identical) + MERGE-BATCH-1 B1-B3 userland rows (see release.py docstring); stage_transition.py breaks the r5u8/r5u9 shared-installer tie (test_stage_transition_r5u9.py). Predecessors: pad1 r5u8 21bd34eb, pad2 r5u7b 9967511e.

## r5u8 notes (unchanged)

r5u8 = the r5u7 daily of each pad (KC e52de43e, r5u7's ADT; piano-power-reverse-vbus is NOT carried, also not on pad2,
whose r5u7b had it) + the OSK login-window userland fix (fix-osk-loginwindow 0cd05d65e + 3a622114e on c8ff2993b):
piano-osk-watch rebuilt with tooling/native/piano-osk/build.sh (CDHash 14ac107e, added to the trust cache's additive
module, new module identity w49-ultimate-r5u8-daily), piano-osk-setup and piano-osk-first-boot from 3a622114e; pad1
additionally gets pad2's /Library/LaunchDaemons/com.unixnu.piano-osk-first-boot.plist row and bytes. Optional:
R5U8_WALLPAPER=<file> R5U8_WALLPAPER_COMMIT=<sha> replaces /usr/local/libexec/piano-still-wallpaper.
Predecessors: pad1 r5u7 (13018c54), pad2 r5u7b (9967511e).

Run from the job directory with `SYSOPT_PAD=pad1|pad2`, `TMPDIR=$PWD/tmp`: `repack.py`, then `preflight.py`
(file-backed installer replays) inside `confined-installer-fixtures`, then `seal.py`.
