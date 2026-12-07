# Reference-unit daily-update installer (maintainer tooling)

`pad_install.py` and the files beside it update the **developers' two reference units** from one sealed release to the next:
ESP delta with a verified backup and read-back, the userland layer, an orderly reboot, the GUI and userland gates, and the
rollback ladder. It expects an existing install record, the unit's sealed release sets under the maintainer's scratch root
(`PIANO_SCRATCH_ROOT`, default `out/scratch`), the settings of `~/.config/piano/env`
([SKILL.md](../../skills/install-piano-macos/SKILL.md) §1.4) and a login secret file.

**It is not a user installer.** It cannot install a fresh unit and is not part of the public install path: see
[docs/INSTALL.en.md](../../docs/INSTALL.en.md). The maintenance-image mailbox reader is built from `read-xnu-mailbox.S` on first use (`build-read-xnu-mailbox.sh`,
pinned SHA-256; or set `PIANO_XNU_MAILBOX_READER`), never committed. Host tests: `python3 -m unittest discover -s tests -p 'test_*.py'`.

Maintainer-only absolute paths live in `private/installer/userland-records.local.json` (git-ignored), never in the public receipts. The
overlay has a top-level `gpt_dir` and a `releases` list. Each release identifies the complete public `esp_sha256` list and supplies only
its private `deployment` and/or rollback-restore `source` values; entries are matched by that SHA list and only scrubbed placeholders are
replaced. `PIANO_USERLAND_RECORDS_LOCAL` selects another overlay, and `PIANO_GPT_DIR` overrides its `gpt_dir`. A selected record with an
unresolved path stops before use. `PIANO_FAST_IO` optionally overrides the default `out/persist/maint-fast-io`; a missing FAST_IO binary is
safe and only loses the hardware-SHA acceleration.
