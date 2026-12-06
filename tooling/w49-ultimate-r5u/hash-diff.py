"""Print a hash diff of an r5u set against the round-5 daily: KC, ADT, boot config/args, trust cache, userland CDHashes."""
import csv
import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from release import BASE_ESP, D, INS, PACKAGE, PAD, R5, VARIANT, digest
BASE_PACKAGE = R5 / PAD / "userland-w49-ultimate-r5"

sys.path.insert(0, str(INS))
import pad_userland as user
import pad_userland_gate as gate


def boot_args(esp):
    text = (esp / "unixnu.toml").read_text()
    return hashlib.sha256("\n".join(l for l in text.splitlines() if "args" in l).encode()).hexdigest()


def cdhashes(package):
    out = {}
    for f in user.deployment(package).values():
        for arch, cd in gate.signatures(f.source).items():
            out[f"{f.dest} [{arch}]"] = cd
    return out


rows = [("kernel.macho (KC)", digest(BASE_ESP / "kernel.macho"), digest(D / "kernel.macho")),
        ("kernel.macho.adt", digest(BASE_ESP / "kernel.macho.adt"), digest(D / "kernel.macho.adt")),
        ("unixnu.toml (boot config)", digest(BASE_ESP / "unixnu.toml"), digest(D / "unixnu.toml")),
        ("boot args lines", boot_args(BASE_ESP), boot_args(D)),
        ("kernel.macho.trustcache", digest(BASE_ESP / "kernel.macho.trustcache"), digest(D / "kernel.macho.trustcache"))]
before, after = cdhashes(BASE_PACKAGE), cdhashes(PACKAGE)
for key in sorted(before.keys() | after.keys()):
    rows.append(("CDHash " + key, before.get(key, "-"), after.get(key, "-")))
print(f"### {PAD} {VARIANT}: round 5 daily -> {D.name}")
print("| item | round 5 | r5u | |\n|---|---|---|---|")
for name, old, new in rows:
    print(f"| {name} | `{old[:16]}` | `{new[:16]}` | {'same' if old == new else 'CHANGED'} |")
