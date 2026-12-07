# Local baseline XNU patches

These are the three byte-for-byte mail patches added by [the first k27 tree overlay](../k27-tree/0001-k27-tree-piano-build-entry-points-KC-builder-overlay.patch).
The [baseline manifest](../../tooling/repro/k27-baseline-patches.json) pins their SHA-256 values. The mail headers retain the original
author and co-author attribution. The changes target Apple XNU 12377.121.6 and retain the applicable APSL 2.0 terms and notices
in the source files and XNU's `APPLE_LICENSE`.

The standalone recipe applies these after upstream 0001–0049, then starts the [local kernel series](../k27/) at 0053.
The 0053–0054 copies in the second reconstructed tree overlay remain for the legacy path.
