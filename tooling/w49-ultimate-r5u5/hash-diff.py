"""Print a hash diff of an r5u5 set against the Round 5 daily: KC per fileset entry, ADT, boot config/args,
merged macOS args, trust cache and every deployed CDHash."""
import hashlib
import json
import runpy
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from release import BASE_ESP, D, INS, PACKAGE, PAD, R5, SOURCE, VARIANT, W, digest
BASE_PACKAGE = R5 / PAD / "userland-w49-ultimate-r5"

sys.path[:0] = [str(INS), str(SOURCE / "tooling/persist")]
import common
import pad_userland as user
import pad_userland_gate as gate

boot_args_mod = runpy.run_path(str(SOURCE / "tooling/adt/boot_args.py"))


def boot_args(esp):
    text = (esp / "unixnu.toml").read_text()
    return hashlib.sha256("\n".join(l for l in text.splitlines() if "args" in l).encode()).hexdigest()


def merged(esp, name="macos-27.3"):
    menu = common.toml_loads((esp / "unixnu.toml").read_text())
    entry = next(e for e in menu["entry"] if e["id"] == name)
    text, _ = boot_args_mod["merged"](entry.get("args", ""), (esp / "kernel.macho.adt").read_bytes())
    return hashlib.sha256(text.encode()).hexdigest()


def cdhashes(package):
    out = {}
    for f in user.deployment(package).values():
        for arch, cd in gate.signatures(f.source).items():
            out[f"{f.dest} [{arch}]"] = cd
    return out


kc_diff = W / "proofs" / PAD / VARIANT / "kc-entry-diff.json"
kc = json.loads(kc_diff.read_text())
assert kc["old"] == digest(BASE_ESP / "kernel.macho") and kc["new"] == digest(D / "kernel.macho")
rows = [("kernel.macho (KC, whole file)", kc["old"], kc["new"])]
rows += [(f"KC entry {name}", "", "") for name in sorted(kc["changed"])]
rows += [("kernel.macho.adt", digest(BASE_ESP / "kernel.macho.adt"), digest(D / "kernel.macho.adt")),
         ("unixnu.toml (boot config)", digest(BASE_ESP / "unixnu.toml"), digest(D / "unixnu.toml")),
         ("boot args lines", boot_args(BASE_ESP), boot_args(D)),
         ("merged boot args macos-27.3 (toml line + ADT tail)", merged(BASE_ESP), merged(D)),
         ("kernel.macho.trustcache", digest(BASE_ESP / "kernel.macho.trustcache"), digest(D / "kernel.macho.trustcache"))]
before, after = cdhashes(BASE_PACKAGE), cdhashes(PACKAGE)
for key in sorted(before.keys() | after.keys()):
    rows.append(("CDHash " + key, before.get(key, "-"), after.get(key, "-")))
print(f"### {PAD} {VARIANT}: round 5 daily -> {D.name}")
print(f"KC fileset entries: {kc['same']}/{kc['entries']} byte-identical to round 5 (header+load commands and every "
      f"non-LINKEDIT segment); changed: {', '.join(sorted(kc['changed'])) or 'none'}; fileset header same: "
      f"{kc['fileset_header_same']}; shared LINKEDIT same: {kc['shared_linkedit_same']}. [per-entry proof]({kc_diff})")
print("| item | round 5 | r5u5 | |\n|---|---|---|---|")
for name, old, new in rows:
    if name.startswith("KC entry"):
        print(f"| {name} | | | CHANGED |")
        continue
    print(f"| {name} | `{old[:16]}` | `{new[:16]}` | {'same' if old == new else 'CHANGED'} |")
