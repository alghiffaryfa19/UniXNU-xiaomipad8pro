# Piano Remote — attribution (quoted from tooling/ir/SPEC.md §0, pins 2026-12-01)

## Bundled sources and licences

| Source | Where | Licence | Pin |
|---|---|---|---|
| IRext decoder (C) | github.com/irext/core | MIT (LICENSE.txt) | `471f9688a6639dab16b74c7be26e02a3dbd359b2` (2026-11-20) |
| IRext binaries zip | media.githubusercontent.com/media/irext/database/master/binaries/irext-binaries_20260929.zip | MIT (data) | snapshot 20260929 |
| IRext protocol zip | .../binaries/irext-protocol_20260215.zip | MIT (data) | 20260215 (unused at runtime; kept for provenance only) |
| IRext sqlite index | .../db/irext_db_20260929_sqlite3.db (113 MB) | MIT (data) | 20260929 |
| Flipper-IRDB | github.com/Lucaslhm/Flipper-IRDB | CC0-1.0 | `d126fb1b6f1e114c52b4a8c19839ea65e3a9c24d` (2026-04-11) |

IRext notice: the IRext decoder (vendored under `third_party/irext/`) and the
IRext database artifacts (binaries zip, protocol zip, sqlite index) are
copyrighted by the IRext project and released under the MIT licence; the
verbatim MIT text is in `irext-LICENSE.txt` (fetched from
`https://raw.githubusercontent.com/irext/core/471f9688a6639dab16b74c7be26e02a3dbd359b2/LICENSE.txt`).

Flipper-IRDB courtesy line: the Flipper .ir remote database is CC0-1.0
("No rights reserved" — public-domain dedication); the full CC0 1.0 Universal
text is in `flipper-IRDB-LICENSE` (fetched from
`https://raw.githubusercontent.com/Lucaslhm/Flipper-IRDB/d126fb1b6f1e114c52b4a8c19839ea65e3a9c24d/LICENSE`).

## NOT bundled (licence)

NOT bundled (licence): IRremoteESP8266 (LGPL, reference only, no code),
Tasmota (GPL), probonopd/irdb (custom), LIRC remotes (unlicensed),
ysard/mi_remote_database (AGPL + proprietary). Protocol timing facts used for
our own encoders were reviewed against public protocol documentation and the
Flipper firmware sources (GPL, facts only, no code copied — clean-room note
in the engine header).
