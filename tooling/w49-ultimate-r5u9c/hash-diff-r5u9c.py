"""r5u9c vs the sealed r5u9b-nokeys set of each pad: FAT payloads, ADT, trust CDHash set + module identity, userland, records."""
import hashlib, json, sys
from pathlib import Path
W = Path(__file__).resolve().parents[1]
R8 = W.parent / "w49-r5u9b-nokeys"
sys.path.insert(0, str(W / "source/tooling/persist/c179"))
import runpy
c179 = runpy.run_path(str(W / "source/tooling/persist/c179/mk-esp-c179.py"))
def d(p): return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def inv(t): return {str(p.relative_to(t)): (d(p) if p.is_file() and not p.is_symlink() else None) for p in t.rglob("*")}
def trust(p):
    mods, groups = c179["parse_trust"](Path(p).read_bytes(), "x")
    return [m[4:20].hex() for m in mods], [sorted(c.hex() for c in g) for g in groups]
for pad in ("pad1", "pad2"):
    oe, ou = R8 / pad / "esp-w49-ultimate-r5u9b-daily", R8 / pad / "userland-w49-ultimate-r5u9b"
    ne, nu = W / pad / "esp-w49-ultimate-r5u9c-daily", W / pad / "userland-w49-ultimate-r5u9c"
    a, b = json.loads((oe / "esp.json").read_text()), json.loads((ne / "esp.json").read_text())
    print(f"## {pad}: r5u9b-nokeys {a['sha256'][:16]} -> r5u9c {b['sha256'][:16]}")
    ch = [k for k in sorted(set(a["files"]) | set(b["files"])) if a["files"].get(k) != b["files"].get(k)]
    print(f"  FAT payloads changed: {ch}; identical {sum(a['files'].get(k) == b['files'].get(k) for k in b['files'])}/{len(b['files'])}")
    for n in ("kernel.macho", "kernel.macho.adt", "unixnu.toml"):
        print(f"  {n}: {'byte-identical' if d(oe / n) == d(ne / n) else 'DIFFERS'} {d(ne / n)[:16]}")
    (mo, go), (mn, gn) = trust(oe / "kernel.macho.trustcache"), trust(ne / "kernel.macho.trustcache")
    print(f"  trust: modules {len(mn)}; module ids changed at {[i for i, (x, y) in enumerate(zip(mo, mn)) if x != y]}; "
          f"CDHash groups identical: {go == gn}; added {sorted(set(sum(gn, [])) - set(sum(go, [])))} removed {sorted(set(sum(go, [])) - set(sum(gn, [])))}")
    raw_o, raw_n = (oe / "kernel.macho.trustcache").read_bytes(), (ne / "kernel.macho.trustcache").read_bytes()
    print(f"  trust bytes: len {len(raw_o)}->{len(raw_n)}, differing bytes {sum(x != y for x, y in zip(raw_o, raw_n))}")
    for name in ("deployment.tsv", "SHA256SUMS", "stage", "root", "rollback-stage"):
        x, y = (inv(ou / name), inv(nu / name)) if (nu / name).is_dir() else ({name: d(ou / name)}, {name: d(nu / name)})
        c = sorted(k for k in set(x) | set(y) if x.get(k) != y.get(k))
        print(f"  userland {name}: {len(c)} differ: {c}")
    rec = sorted(f.name for f in ne.iterdir() if f.is_file() and (oe / f.name).is_file() and d(f) != d(oe / f.name))
    print(f"  ESP-dir records differing: {rec}")
    o_rows = {l.split('\t')[8]: l for l in (ou / 'stage/manifest.tsv').read_text().splitlines() if not l.startswith('#')}
    n_rows = {l.split('\t')[8]: l for l in (nu / 'stage/manifest.tsv').read_text().splitlines() if not l.startswith('#')}
    print(f"  manifest rows added: {sorted(set(n_rows) - set(o_rows))}; removed: {sorted(set(o_rows) - set(n_rows))}; "
          f"changed: {sorted(k for k in set(o_rows) & set(n_rows) if o_rows[k] != n_rows[k])}")
