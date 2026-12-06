# w49-r5u9b host tools

r5u9b = r5u9 (sealed r5u8 + MERGE-BATCH-1 B1-B3) + owner-approved items (lead 20:4x): B4 PianoMonitor signed pack power
(executable only, new CDHash 7ba21a0a in the additive trust module), C1 `piano-backlight-keys=1` in the ADT macOS tail
(`R5U9B_BACKLIGHT_KEYS=0` = the no-keys variant, built in the sibling job w49-r5u9b-nokeys), pad2 speaker calibration
(ESP `EFI/UniXNU/firmware/PianoAudio/spk-{prot,re25,dolby}.bin` + `/chosen` `piano-spk-*-pin`, pad1's layout).
KC e52de43e byte-identical (no link). Predecessors: pad1 r5u9 ac3c6860 (run 203020), pad2 r5u7b 9967511e (run 182733).
`make-camera-seed-kit.py` builds the P1 camera pre-registration kit for fresh Data-store packs (not the ESP, not the
installed pads).

Run from the job directory with `SYSOPT_PAD=pad1|pad2`, `TMPDIR=$PWD/tmp`: `scripts/confined python3 .../repack.py`, then
`.../confined-installer-fixtures python3 .../preflight.py`, then `scripts/confined python3 .../seal.py`.
