"""P1 (r5u9b): the camera pre-registration kit for the generic Data-store pack (fresh installs only).

Builds a disposable "Data" tree holding the release stage's two signed camera apps (bytes from the pad stage's
piano-camera-apps rows) and that stage's manifest, then runs the pack lane's own prepare step
(tooling/pool/camera_seed.py at b2e478c0 = sol/pad2-camera-sysext be56a1d7..b2e478c0: verify_package + bake-sysext.prepare
against the private approval capture). Writes OUT/: camera-seed.tar (the /Library/SystemExtensions tree as the pack's
seed() lays it down: root:wheel, the capture's modes, db.plist last), camera-seed.json (record + per-file sha256 + modes),
db.plist (a readable copy). Host only, no root: the tar carries uid/gid 0; the packer (run as root) or seed() applies it.
"""
import importlib.util, io, json, os, sys, tarfile, hashlib, shutil
from pathlib import Path

tooling, stage, approval, out = map(Path, sys.argv[1:5])
spec = importlib.util.spec_from_file_location("camera_seed", tooling / "tooling/pool/camera_seed.py")
cs = importlib.util.module_from_spec(spec); spec.loader.exec_module(cs)
data = out / "data-tree"
shutil.rmtree(data, ignore_errors=True)
rows = [l.split("\t") for l in (stage / "manifest.tsv").read_text().splitlines() if l.startswith("piano-camera-apps\t")]
assert len(rows) == 9 and all(r[2] == "1" for r in rows)
for r in rows:
    dest = data / r[8].lstrip("/")
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(stage / r[7], dest)
    os.chmod(dest, int(r[3], 8))
    assert hashlib.sha256(dest.read_bytes()).hexdigest() == r[6]
m = data / cs.MANIFEST
m.parent.mkdir(parents=True, exist_ok=True)
shutil.copyfile(stage / "manifest.tsv", m)
(data / "Library").mkdir(exist_ok=True)
prepared = cs.prepare(data, approval)
assert prepared is not None and cs.empty_registration(data)
tree, modes = prepared["tree"], prepared["modes"]
db = cs.bake.ROOT + "/db.plist"
buf = out / "camera-seed.tar"
with tarfile.open(buf, "w", format=tarfile.PAX_FORMAT) as tar:
    def add_dir(path, mode):
        info = tarfile.TarInfo(path.lstrip("/")); info.type = tarfile.DIRTYPE; info.mode = mode
        info.uid = info.gid = 0; info.uname, info.gname = "root", "wheel"; info.mtime = 0; tar.addfile(info)
    dirs = {k: v for k, v in modes.items() if k not in tree}   # seed(): mode entries outside the tree are directories
    for path in tree:   # parents of staged files that the capture does not list keep 0755
        parent = path.rsplit("/", 1)[0]
        while parent.startswith(cs.bake.ROOT) and parent not in dirs:
            dirs[parent] = 0o755; parent = parent.rsplit("/", 1)[0]
    for path in sorted(dirs, key=lambda p: (p.count("/"), p)):
        add_dir(path, dirs[path])
    for path in sorted(p for p in tree if p != db) + [db]:   # db.plist last, as seed() writes it
        blob, mode = tree[path]
        info = tarfile.TarInfo(path.lstrip("/")); info.size = len(blob); info.mode = mode
        info.uid = info.gid = 0; info.uname, info.gname = "root", "wheel"; info.mtime = 0
        tar.addfile(info, io.BytesIO(blob))
(out / "db.plist").write_bytes(tree[db][0])
record = {"format": 1, "purpose": "PianoCamera CMIO system-extension pre-registration for a FRESH Data store pack",
          "tooling": "tooling/pool/camera_seed.py + tooling/camera/extension/bake-sysext.py at b2e478c0 (sol/pad2-camera-sysext)",
          "approval_capture": str(approval), "stage": str(stage), "stage_manifest_sha256": hashlib.sha256((stage / "manifest.tsv").read_bytes()).hexdigest(),
          "bake": prepared["record"], "dir_modes": {k: oct(v) for k, v in sorted(dirs.items())},
          "file_modes": {k: oct(v[1]) for k, v in sorted(tree.items())},
          "tar_sha256": hashlib.sha256(buf.read_bytes()).hexdigest()}
(out / "camera-seed.json").write_text(json.dumps(record, indent=2, sort_keys=True) + "\n")
shutil.rmtree(data)
print(json.dumps({"tar_sha256": record["tar_sha256"], "staged_cdhash": prepared["record"]["staged_cdhash"],
                  "staged_path": prepared["record"]["staged_path"], "files": len(tree), "dirs": len(dirs)}, indent=1))
