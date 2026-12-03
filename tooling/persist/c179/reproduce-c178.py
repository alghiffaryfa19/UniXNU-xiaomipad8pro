#!/usr/bin/env python3
"""Rebuild both archived c17.8 images and record the complete FAT32 and trust diffs."""

import argparse
import difflib
import json
from pathlib import Path
import runpy
import subprocess
import sys
import uuid


ROOT = Path(__file__).resolve().parent
TOOL = ROOT / "mk-esp-c179.py"
ESP = runpy.run_path(str(TOOL))
BINARY_PATHS = (
    "NativeAdrenoMetal", "libvulkan_freedreno.dylib", "piano-osk-watch", "piano-power-settings", "piano-top",
    "PianoMonitor.app/Contents/MacOS/PianoMonitor",
    "PianoTabletSettings.app/Contents/MacOS/PianoTabletSettings",
    "PianoTablet.prefPane/Contents/MacOS/PianoTablet",
)
ARCHIVED = {
    "pad1": {
        "prefix": "esp-pad1-0a0b00c3-",
        "baseline": "c177final-di14",
        "installed": "c178",
        "rollback": "backup-before-c178-r2/esp-before-20261203-101525.img",
        "other": ("c177final", "c177final-full", "c177final-di14-p0fix"),
        "mtime": 1796291064,
        "image_sha256": "0a06b733052ad18baf007bde44e4b4c683a51b4a6bc669d21b180f33cefb1eb3",
    },
    "pad2": {
        "prefix": "esp-pad2-0c0d0093-",
        "baseline": "c177final-triple",
        "installed": "c178-triple",
        "rollback": "backup-before-c178/esp-before-20261203-095358.img",
        "other": ("c177final", "c177final-triple-p0fix"),
        "mtime": 1796291060,
        "image_sha256": "d684f8c1d0e8c7fe6025e13a81d00c19b06263016905ad157bd6b1ce9ddeaf8f",
    },
}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def compare(before, after):
    return {
        "unchanged": sum(before[name] == after[name] for name in before.keys() & after.keys()),
        "changes": {name: {"before": before.get(name), "after": after.get(name)}
                    for name in sorted(before.keys() | after.keys()) if before.get(name) != after.get(name)},
    }


def inspect(common, boot_args, path):
    meta, data = ESP["read_esp"](common, path)
    return {
        "fat32": meta,
        "files": {name: {"sha256": ESP["sha"](body), "bytes": len(body)} for name, body in data.items()},
        "trust": data[ESP["TRUST"]],
        "toml": data[ESP["CONFIG"]].decode().splitlines(),
        "adt_args": boot_args.sets(data[ESP["ADT"]]),
    }


def trust_evidence(data):
    modules, hashes = ESP["parse_trust"](data, "archived trust cache")
    return {
        "sha256": ESP["sha"](data),
        "modules": [{"index": i, "uuid": str(uuid.UUID(bytes=module[4:20])),
                     "hash_count": len(group), "sha256": ESP["sha"](module)}
                    for i, (module, group) in enumerate(zip(modules, hashes), 1)],
        "total_entries": sum(map(len, hashes)),
        "unique_cdhashes": len({digest for group in hashes for digest in group}),
    }


def reproduce(args, common, boot_args, pad, spec):
    def image(suffix):
        return args.archive / pad / f"{spec['prefix']}{suffix}.img"

    base, installed = image(spec["baseline"]), image(spec["installed"])
    output = args.out / pad
    command = [
        sys.executable, "-B", str(TOOL), "--repo", str(args.repo), "--pad", pad, "--base", str(base),
        "--out", str(output), "--archive", str(args.archive), "--fat-mtime", str(spec["mtime"]),
    ]
    for path in BINARY_PATHS:
        command.extend(("--binary", str(args.binaries / path)))
    subprocess.run(command, check=True)

    installed_sha = common.sha(installed)
    require(installed_sha == spec["image_sha256"], f"{pad}: unexpected installed image SHA-256")
    subprocess.run(["cmp", str(installed), str(output / "esp.img")], check=True)
    installed_data = inspect(common, boot_args, installed)
    installed_files = {name: value["sha256"] for name, value in installed_data["files"].items()}
    expect = json.loads((output / "expect-files.json").read_text())
    require(expect == {"files": installed_files}, f"{pad}: expect-files does not match the installed FAT32 files")
    references = {}
    for path in sorted(installed.parent.glob(installed.stem + "*.json")):
        reference = json.loads(path.read_text())
        stated = reference["files"]
        redacted = sorted(name for name, value in stated.items() if value == "private")
        require(stated.keys() == installed_files.keys() and reference["sha256"] == installed_sha
                and all(value == installed_files[name] for name, value in stated.items() if value != "private")
                and (not path.name.endswith("-exact.json") or not redacted),
                f"{path}: archived JSON differs from the installed image")
        references[path.name] = {"matching_hashes": len(stated) - len(redacted), "redacted_paths": redacted}
    require(references, f"{pad}: missing installed JSON")
    built_manifest = json.loads((output / "manifest.json").read_text())
    inputs = [s["cdhash"] for b in built_manifest["binaries"] for s in b["slices"]]
    require(len(inputs) == 9 and {bytes.fromhex(h) for h in inputs} == ESP["C178_HASHES"],
            f"{pad}: source binaries do not account for all nine c17.8 CDHashes")

    old_trust = (args.archive / "trust" / f"kernel.macho.trustcache.{pad}-c177final").read_bytes()
    new_trust = (args.archive / "trust" / f"kernel.macho.trustcache.{pad}-c178").read_bytes()
    require(installed_data["trust"] == new_trust == (output / "kernel.macho.trustcache").read_bytes(),
            f"{pad}: standalone, generated and archived FAT trust cache differ")
    base_modules, _ = ESP["parse_trust"](old_trust, pad + " c17.7-final")
    modules, hashes = ESP["parse_trust"](new_trust, pad + " c17.8")
    require(len(base_modules) == 39 and len(modules) == 40 and modules[1:] == base_modules
            and hashes[0] == sorted(ESP["C178_HASHES"]), f"{pad}: trust modules do not match the release specification")

    comparisons = {}
    rollback = args.archive / pad / spec["rollback"]
    for path in (base, rollback, *(image(tag) for tag in spec["other"])):
        prev = inspect(common, boot_args, path)
        differences = compare(prev["files"], installed_data["files"])
        differences["baseline_esp_trust_module_count"] = int.from_bytes(prev["trust"][:4], "little")
        differences["toml_diff"] = list(difflib.unified_diff(prev["toml"], installed_data["toml"], n=0, lineterm=""))
        differences["adt_boot_args_diff"] = {
            key: list(difflib.unified_diff(prev["adt_args"].get(key, "").split(),
                                           installed_data["adt_args"].get(key, "").split(), n=0, lineterm=""))
            for key in sorted(prev["adt_args"].keys() | installed_data["adt_args"].keys())
        }
        comparisons[str(path.relative_to(args.archive))] = differences
        if path in (base, rollback):
            require(list(differences["changes"]) == [ESP["TRUST"]], f"{path}: expected only a change to trust")
    return {
        "base": built_manifest["base_esp"], "installed_image": str(installed), "image_sha256": installed_sha,
        "byte_identical": True, "matching_files": len(installed_files), "archived_json_verified": references,
        "binaries": built_manifest["binaries"], "c177final_trust": trust_evidence(old_trust),
        "c178_trust": trust_evidence(new_trust), "additive_cdhashes": inputs, "diffs_vs_c178": comparisons,
        "files": installed_data["files"], "fat32": installed_data["fat32"],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, default=ESP["ARCHIVE"],
                        required=ESP["ARCHIVE"] is None, help="read-only c17.7/c17.8 archive")
    parser.add_argument("--binaries", type=Path, required=True, help="directory of eight staged c17.8 binaries")
    parser.add_argument("--repo", type=Path, default=ESP["CHECKOUT"])
    parser.add_argument("--out", type=Path, required=True, help="new directory for rebuilt archives and proof.json")
    args = parser.parse_args()
    args.out = args.out.resolve()
    if args.out.is_relative_to(args.archive.resolve()):
        parser.error("c17.7-final archive is read-only")
    common = ESP["load_helper"]("proof_common", args.repo / "tooling/persist/common.py")
    boot_args = ESP["load_helper"]("proof_boot_args", args.repo / "tooling/adt/boot_args.py")
    args.out.mkdir()
    proof = {pad: reproduce(args, common, boot_args, pad, spec) for pad, spec in ARCHIVED.items()}
    ESP["json_file"](args.out / "proof.json", proof)
    for pad, record in proof.items():
        print(f"{pad}: byte-identical; {record['matching_files']} matching FAT32 files; pinned 39 + 1 modules")


if __name__ == "__main__":
    main()
