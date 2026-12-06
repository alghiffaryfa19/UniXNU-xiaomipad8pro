# Reference-unit daily-update installer (maintainer tooling)

`pad_install.py` and the files beside it update the **developers' two reference units** from one sealed release to the next:
ESP delta with a verified backup and read-back, the userland layer, an orderly reboot, the GUI and userland gates, and the
rollback ladder. It expects an existing install record, the unit's sealed release sets under the maintainer's scratch root
(`PIANO_SCRATCH_ROOT`, default `out/scratch`), the settings of `~/.config/piano/env`
([SKILL.md](../../skills/install-piano-macos/SKILL.md) §1.4) and a login secret file.

**It is not a user installer.** It cannot install a fresh unit and is not part of the public install path: see
[docs/INSTALL.en.md](../../docs/INSTALL.en.md). The maintenance-image mailbox reader is built from `read-xnu-mailbox.S` on first use (`build-read-xnu-mailbox.sh`,
pinned SHA-256; or set `PIANO_XNU_MAILBOX_READER`), never committed. Host tests: `python3 -m unittest discover -s tests -p 'test_*.py'`.
