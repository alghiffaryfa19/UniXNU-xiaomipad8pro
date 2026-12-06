# w49-r5u5 packaging tools (maintainer tooling)

Host tools that packaged the `w49-r5u5` reference build of v0.2.0-dp2 for the developers' two reference units: the nine
per-user agents staged as plain `/Library/LaunchAgents` (`legacy_agents.py`), the ESP payloads, the hash diff against the
predecessor and the confined installer replays (`preflight.py`, `dry-driver/`, fixtures). They read the maintainer's sealed
sets and are kept as the record of how that build was made. **Not a user installer**; the public path is
[docs/INSTALL.en.md](../../docs/INSTALL.en.md).
