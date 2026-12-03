#!/usr/bin/env python3
"""Assemble and verify a c17.9 ESP image on the host."""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid


CHECKOUT = Path(__file__).resolve().parents[3]
ARCHIVE = os.environ.get("PIANO_ESP_ARCHIVE")
PADS = {
    "pad1": (262144, 90139648, "c67435a1f4fdcc8b1cf7f1a38824530aef40e358b9e0ed0bce1d35200393e346"),
    "pad2": (524288, 37187584, "75fdf0fd5c026cf4326b0cc146efac5c067a73a96dcd127c08f381da2a87b536"),
}
PAYLOAD = "EFI/UniXNU/Payloads/k273/"
KC = PAYLOAD + "kernel.macho"
ADT = PAYLOAD + "kernel.macho.adt"
TRUST = PAYLOAD + "kernel.macho.trustcache"
SEED = PAYLOAD + "scratch-data.img"
CONFIG = "EFI/UniXNU/unixnu.toml"
WINDOWS = "EFI/Microsoft/Boot/bootmgfw.efi"
UBUNTU = {"EFI/UniXNU/Payloads/ubuntu/" + name for name in ("Image", "initrd.zst", "piano-boot.dtb")}
BASE_MODULES, MAX_MODULES = 39, 40
DEFAULT_FAT_MTIME = 1262304000  # 2010-01-01 00:00:00 UTC, as in the original ESP.

# Handoff §3, including the two full hashes verified from the fat PianoTablet.
C178_HASHES = {
    bytes.fromhex(value) for value in (
        "4e9ba50b2e08bd6b33cc92e3c32fbd9314e76eca",
        "696939589481ebe7756ca0bb99b1b4bdfe680657",
        "8aa665f16d4867026700a33140faf46aaf2df774",
        "95e5ed2eb905ebc5f1c517885a78fde29b65f59a",
        "b18c52df61eb9b1149c24cd703e1b837f7851094",
        "ba54133cf8079f6a740ea8a06414d76b9f6fb9f1",
        "c0ab4d476a0b816c3715e5d826babf0b317d20ea",
        "f0ac83f95c3cdffb155548a2f84ff256fd5670dc",
        "f4b2a5772538e1a2705f078371c256950b3e05b6",
    )
}

THIN_MAGIC = {
    b"\xce\xfa\xed\xfe": ("<", 28), b"\xcf\xfa\xed\xfe": ("<", 32),
    b"\xfe\xed\xfa\xce": (">", 28), b"\xfe\xed\xfa\xcf": (">", 32),
}
FAT_MAGIC = {
    b"\xca\xfe\xba\xbe": (">", "IIIII"), b"\xca\xfe\xba\xbf": (">", "IIQQII"),
    b"\xbe\xba\xfe\xca": ("<", "IIIII"), b"\xbf\xba\xfe\xca": ("<", "IIQQII"),
}


def load_helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    # Keep imports from the other checkout read-only.
    previous = sys.dont_write_bytecode
    sys.dont_write_bytecode = True
    try:
        spec.loader.exec_module(module)
    finally:
        sys.dont_write_bytecode = previous
    return module


def sha(data):
    return hashlib.sha256(data).hexdigest()


def file_hashes(files):
    return {name: sha(data) for name, data in files.items()}


def read_esp(common, path):
    result = common.fat32_read(path)
    if result["problems"]:
        raise ValueError(f"{path}: FAT32 errors: {result['problems']}")
    files = result.pop("files")
    del result["problems"]
    return result, files


def parse_trust(data, name):
    """Return validated raw v2 modules and the ordered CDHashes in each."""
    if len(data) < 4:
        raise ValueError(f"{name}: missing trust-cache module count")
    count, = struct.unpack_from("<I", data)
    if count > MAX_MODULES:
        raise ValueError(f"{name}: {count} trust-cache modules exceed the limit of {MAX_MODULES}")
    header = 4 + 4 * count
    if not count or len(data) < header:
        raise ValueError(f"{name}: invalid trust-cache offset table")
    starts = struct.unpack_from(f"<{count}I", data, 4)
    if starts[0] != header:
        raise ValueError(f"{name}: invalid first trust-cache module offset")
    modules, hashes = [], []
    for i, (start, end) in enumerate(zip(starts, (*starts[1:], len(data))), 1):
        if not start + 24 <= end <= len(data):
            raise ValueError(f"{name}: invalid bounds for trust-cache module {i}")
        version, _, entries = struct.unpack_from("<I16sI", data, start)
        if version != 2 or end - start != 24 + 24 * entries:
            raise ValueError(f"{name}: invalid v2 trust-cache module {i}")
        modules.append(data[start:end])
        hashes.append([data[at:at + 20] for at in range(start + 24, end, 24)])
    return modules, hashes


def build_trust(builder, original, base_modules, additive):
    trust = builder(sorted(additive), original)
    modules, hashes = parse_trust(trust, "generated trust cache")
    entries = b"".join(digest + b"\x02\x00\x00\x00" for digest in sorted(additive))
    if (len(modules) != MAX_MODULES or modules[1:] != base_modules
            or modules[0][24:] != entries):
        raise ValueError("generated trust cache must prepend one complete, unique SHA-256 module")
    return trust, modules, hashes


def sha256_code_directory(slice_data):
    """Return the SHA-256 CDHash and CPU identity from a single Mach-O slice."""
    magic = bytes(slice_data[:4])
    if magic not in THIN_MAGIC:
        raise ValueError("missing Mach-O header in slice")
    endian, header = THIN_MAGIC[magic]
    if len(slice_data) < header:
        raise ValueError("truncated Mach-O header")
    cpu, subtype = struct.unpack_from(endian + "II", slice_data, 4)
    count, length = struct.unpack_from(endian + "II", slice_data, 16)
    commands_end = header + length
    if commands_end > len(slice_data) or count > length // 8:
        raise ValueError("truncated Mach-O load commands")
    at, signature = header, None
    for _ in range(count):
        if at + 8 > commands_end:
            raise ValueError("truncated Mach-O load command")
        command, size = struct.unpack_from(endian + "II", slice_data, at)
        if not 8 <= size <= commands_end - at:
            raise ValueError("invalid Mach-O load command size")
        if command == 0x1D:  # LC_CODE_SIGNATURE
            if size != 16 or signature is not None:
                raise ValueError("invalid or duplicate LC_CODE_SIGNATURE")
            start, length = struct.unpack_from(endian + "II", slice_data, at + 8)
            if not commands_end <= start <= start + length <= len(slice_data) or length < 12:
                raise ValueError("invalid embedded signature bounds")
            signature = slice_data[start:start + length]
        at += size
    if at != commands_end:
        raise ValueError("Mach-O load commands do not cover sizeofcmds")
    if signature is None:
        raise ValueError("missing CDHash: Mach-O slice is unsigned")
    magic, length, count = struct.unpack_from(">III", signature)
    table_end = 12 + count * 8
    if magic != 0xFADE0CC0 or not table_end <= length <= len(signature):
        raise ValueError("malformed embedded signature")
    hashes = []
    for i in range(count):
        slot, start = struct.unpack_from(">II", signature, 12 + 8 * i)
        if not table_end <= start <= length - 8:
            raise ValueError("invalid embedded signature slot offset")
        magic, size = struct.unpack_from(">II", signature, start)
        if not 8 <= size <= length - start:
            raise ValueError("invalid embedded signature slot length")
        if slot == 0 or 0x1000 <= slot < 0x1005:
            if magic != 0xFADE0C02 or size < 44:
                raise ValueError("malformed CodeDirectory")
            if signature[start + 37] == 2:  # CS_HASHTYPE_SHA256, matching the ESP trust writer.
                hashes.append(hashlib.sha256(signature[start:start + size]).digest()[:20])
    if not hashes:
        raise ValueError("missing CDHash: no SHA-256 CodeDirectory")
    if len(hashes) != 1:
        raise ValueError("duplicate or ambiguous SHA-256 CodeDirectory")
    return cpu, subtype, hashes[0]


def macho_cdhashes(data, name):
    """Extract one SHA-256 CDHash per architecture, refusing any failed slice."""
    try:
        raw = memoryview(data)
        magic = data[:4]
        if magic in THIN_MAGIC:
            return [sha256_code_directory(raw)]
        if magic not in FAT_MAGIC or len(data) < 8:
            raise ValueError("missing CDHash: expected a signed Mach-O")
        endian, layout = FAT_MAGIC[magic]
        entry = struct.Struct(endian + layout)
        count, = struct.unpack_from(endian + "I", raw, 4)
        table_end = 8 + count * entry.size
        if not count or table_end > len(data):
            raise ValueError("invalid fat Mach-O slice table")
        slices = []
        for i in range(count):
            cpu, subtype, offset, length, alignment, *_ = entry.unpack_from(raw, 8 + i * entry.size)
            if (not table_end <= offset < offset + length <= len(data)
                    or alignment > 63 or offset % (1 << alignment)):
                raise ValueError(f"invalid bounds or alignment for fat slice {i + 1}")
            slices.append((offset, offset + length, cpu, subtype))
        slices.sort()
        end, seen, hashes = table_end, set(), []
        for offset, stop, cpu, subtype in slices:
            if offset < end or (cpu, subtype) in seen:
                raise ValueError("overlapping or duplicate fat Mach-O architectures")
            try:
                item = sha256_code_directory(raw[offset:stop])
                if item[:2] != (cpu, subtype):
                    raise ValueError("CPU identity differs from the fat header")
            except ValueError as exc:
                raise ValueError(f"fat slice CPU {cpu:#x}/{subtype:#x}: {exc}") from None
            hashes.append(item)
            seen.add((cpu, subtype))
            end = stop
        return hashes
    except ValueError as exc:
        raise ValueError(f"{name}: {exc}") from None


def regular_file(path):
    path = Path(path).resolve(strict=True)
    if not path.is_file():
        raise ValueError(f"{path}: expected a regular host file")
    return path


def collect_cdhashes(explicit, binaries, base_hashes, *, carry_c178=True):
    declared, records = {}, []

    def add(digest, origin, *, from_binary=False):
        if digest in declared:
            raise ValueError(f"duplicate CDHash {digest.hex()} from {origin} and {declared[digest]}")
        if digest in base_hashes and (carry_c178 or not from_binary):
            raise ValueError(f"duplicate CDHash {digest.hex()} from {origin}: present in the c17.7-final base")
        declared[digest] = origin

    for value in explicit:
        if not re.fullmatch(r"[0-9a-fA-F]{40}", value):
            raise ValueError(f"invalid or missing CDHash {value!r}: expected 40 hexadecimal characters")
        add(bytes.fromhex(value), "--cdhash")
    for source in binaries:
        path = regular_file(source)
        data = path.read_bytes()
        slices = []
        for cpu, subtype, digest in macho_cdhashes(data, path):
            add(digest, f"{path} CPU {cpu:#x}/{subtype:#x}", from_binary=True)
            slices.append({"cpu_type": cpu, "cpu_subtype": subtype, "cdhash": digest.hex()})
        records.append({"path": str(path), "sha256": sha(data), "slices": slices})
    carried = C178_HASHES if carry_c178 else set()
    return carried | (declared.keys() - base_hashes), records


def validate_esp_base(pad, metadata, files, original_modules, base_hashes, additive):
    sectors, hidden, _ = PADS[pad]
    actual = (metadata["sector_bytes"], metadata["total_sectors"], metadata["hidden_sectors"])
    if actual != (4096, sectors, hidden):
        raise ValueError(f"{pad}: wrong ESP geometry (sector bytes, total sectors, hidden sectors): {actual}")
    required = {CONFIG, KC, ADT, TRUST, SEED}
    if pad == "pad2":
        required |= UBUNTU | {WINDOWS}
    missing = sorted(required - files.keys())
    if missing or (pad == "pad1" and WINDOWS in files):
        raise ValueError(f"{pad}: unexpected ESP layout (missing {missing}, Windows present: {WINDOWS in files})")
    modules, hashes = parse_trust(files[TRUST], "ESP base trust cache")
    if modules[-BASE_MODULES:] != original_modules:
        raise ValueError(f"{pad}: ESP base trust cache does not contain the pinned 39 modules")
    if len(modules) == MAX_MODULES:
        embedded_additive = set(hashes[0])
        if len(embedded_additive) != len(hashes[0]) or embedded_additive & base_hashes:
            raise ValueError("duplicate CDHash in the ESP base additive module")
        missing = sorted(h.hex() for h in embedded_additive - additive)
        if missing:
            raise ValueError(f"missing CDHash from the ESP base additive module: {', '.join(missing)}")


def replacement_sources(args, files):
    sources = {}
    for value in args.payload:
        target, sep, source = value.partition("=")
        if (not sep or not source or (target != CONFIG and not target.startswith(PAYLOAD))
                or not all(re.fullmatch(r"[A-Za-z0-9_. +\-]+", part) and part not in (".", "..")
                           for part in target.split("/"))
                or target not in files or target in (KC, ADT, TRUST)):
            raise ValueError(f"{value!r}: expected an existing k273 userland ESP path or boot menu and a host file")
        if target in sources:
            raise ValueError(f"duplicate payload replacement for {target}")
        sources[target] = regular_file(source)
    for target, source in ((KC, args.kc), (ADT, args.adt)):
        if source is not None:
            sources[target] = regular_file(source)
    return sources


def json_file(path, obj):
    path.write_text(json.dumps(obj, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def copy_to_fat(image, target, source, timestamp):
    os.utime(source, (timestamp, timestamp))
    subprocess.run(
        ["mcopy", "-o", "-m", "-i", str(image), str(source), f"::/{target}"],
        check=True, env={**os.environ, "MTOOLSRC": os.devnull, "LC_ALL": "C", "TZ": "UTC"},
    )


def assemble(args):
    base = regular_file(args.base)
    out = args.out.resolve()
    if args.archive and out.is_relative_to(args.archive.resolve()):
        raise ValueError(f"{out}: c17.7-final archive is read-only")
    if out.exists() or args.out.is_symlink():
        raise ValueError(f"{out}: output directory already exists")
    if not 315532800 <= args.fat_mtime <= 4354819198 or args.fat_mtime % 2:
        raise ValueError("--fat-mtime must be an even Unix timestamp from 1980 through 2107")
    if args.base_trust is None and args.archive is None:
        raise ValueError("supply --base-trust or --archive for the pinned trust cache")
    trust_path = regular_file(args.base_trust or args.archive / "trust" / f"kernel.macho.trustcache.{args.pad}-c177final")
    original = trust_path.read_bytes()
    base_modules, base_hash_groups = parse_trust(original, trust_path)
    if len(base_modules) != BASE_MODULES or sha(original) != PADS[args.pad][2]:
        raise ValueError(f"{trust_path}: expected the pinned {args.pad} 39-module c17.7-final trust cache")
    base_hashes = {h for group in base_hash_groups for h in group}
    additive, binaries = collect_cdhashes(args.cdhash, args.binary, base_hashes,
                                           carry_c178=not args.explicit_trust)
    if not additive:
        raise ValueError("supply at least one CDHash outside the pinned base for the additive module")
    if overlap := sorted(h.hex() for h in additive & base_hashes):
        raise ValueError(f"duplicate additive CDHash in the base: {', '.join(overlap)}")
    common = load_helper("esp_common", args.repo / "tooling/persist/common.py")
    builder = load_helper("esp_soft_metal", args.repo / "tooling/k27/stage-soft-metal.py").trust_bundle
    trust, modules, hashes = build_trust(builder, original, base_modules, additive)

    # Publish the complete verified directory in one rename. Stage in the same filesystem.
    with tempfile.TemporaryDirectory(prefix=f".{out.name}.", dir=out.parent) as temporary:
        work = Path(temporary)
        release = work / "release"
        release.mkdir()
        image = release / "esp.img"
        shutil.copyfile(base, image)
        base_sha = common.sha(image)
        metadata, files = read_esp(common, image)
        if image.stat().st_size != metadata["total_sectors"] * metadata["sector_bytes"]:
            raise ValueError("ESP base image length differs from its FAT32 geometry")
        validate_esp_base(args.pad, metadata, files, base_modules, base_hashes, additive)
        expected = file_hashes(files)
        sources = replacement_sources(args, files)
        del files

        trust_file = release / "kernel.macho.trustcache"
        trust_file.write_bytes(trust)
        replacements = {}
        for target in sorted(sources.keys() | {TRUST}):
            before = expected[target]
            if target == TRUST:
                staged = trust_file
                source = trust_path
                digest = sha(trust)
            else:
                source = sources[target]
                staged = work / "payload"
                shutil.copyfile(source, staged)
                digest = common.sha(staged)
                if target == KC:
                    common.check_kc(staged, name=source)
                elif target == ADT:
                    boot_args = load_helper("esp_boot_args", args.repo / "tooling/adt/boot_args.py")
                    if not boot_args.sets(staged.read_bytes()).get("piano-boot-args-macos"):
                        raise ValueError(f"{source}: missing ADT /chosen/piano-boot-args-macos")
                elif target == SEED:
                    common.seed_info(staged)
                else:
                    data = staged.read_bytes()
                    if data[:4] in THIN_MAGIC or data[:4] in FAT_MAGIC:
                        missing = [h.hex() for _, _, h in macho_cdhashes(data, source)
                                   if h not in additive and h not in base_hashes]
                        if missing:
                            raise ValueError(f"{source}: missing CDHash for ESP payload: {', '.join(missing)}")
            expected[target] = digest
            replacements[target] = {"source": str(source), "before_sha256": before, "sha256": digest}
            if before != digest:
                copy_to_fat(image, target, staged, args.fat_mtime)

        actual_metadata, actual_files = read_esp(common, image)
        actual = file_hashes(actual_files)
        if (actual_metadata != metadata or actual != expected or actual_files[TRUST] != trust
                or image.stat().st_size != metadata["total_sectors"] * metadata["sector_bytes"]):
            mismatches = sorted(k for k in actual.keys() | expected.keys() if actual.get(k) != expected.get(k))
            raise ValueError(f"ESP read-back differs from the assembly plan (files: {mismatches})")
        del actual_files
        image_sha = common.sha(image)
        (release / "esp.img.sha256").write_text(f"{image_sha}  esp.img\n", encoding="ascii")
        json_file(release / "expect-files.json", {"files": actual})
        json_file(release / "manifest.json", {
            "pad": args.pad,
            "base_esp": {"path": str(base), "sha256": base_sha},
            "base_trust": {"path": str(trust_path), "sha256": sha(original), "modules": BASE_MODULES},
            "fat32": metadata,
            "fat_mtime_utc_epoch": args.fat_mtime,
            "image": {"path": "esp.img", "sha256": image_sha, "bytes": image.stat().st_size},
            "expect_files": {"path": "expect-files.json", "count": len(actual)},
            "trust": {
                "path": trust_file.name, "sha256": sha(trust), "modules": len(modules),
                "hashes_per_module": [len(group) for group in hashes],
                "unique_cdhashes": len(base_hashes | additive),
                "additive_uuid": str(uuid.UUID(bytes=modules[0][4:20])),
                "additive_cdhashes": [h.hex() for h in hashes[0]],
            },
            "explicit_cdhashes": sorted(value.lower() for value in args.cdhash),
            "binaries": binaries,
            "replacements": replacements,
        })
        if out.exists():
            raise ValueError(f"{out}: output directory already exists")
        release.rename(out)
    print(f"{image_sha}  {out / 'esp.img'} ({len(actual)} files, {len(modules)} trust modules)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pad", required=True, choices=PADS)
    parser.add_argument("--base", required=True, type=Path, help="base ESP image")
    parser.add_argument("--out", required=True, type=Path, help="new output directory under an existing directory")
    parser.add_argument("--kc", type=Path, help="replacement kernel collection")
    parser.add_argument("--adt", type=Path, help="replacement ADT, including the macOS boot-args tail")
    parser.add_argument("--cdhash", action="append", default=[], metavar="HEX", help="add a SHA-256 CDHash, repeatable")
    parser.add_argument("--binary", action="append", default=[], type=Path, help="extract SHA-256 CDHashes, repeatable")
    parser.add_argument("--explicit-trust", action="store_true",
                        help="use only declared hashes and binaries for the additive module")
    parser.add_argument("--payload", action="append", default=[], metavar="ESP_PATH=FILE",
                        help="replace the boot menu or an existing k273 payload, repeatable")
    parser.add_argument("--archive", type=Path, default=ARCHIVE,
                        help="read-only release archive (default: PIANO_ESP_ARCHIVE)")
    parser.add_argument("--base-trust", type=Path, help="override the location of the pinned c17.7-final trust cache")
    parser.add_argument("--fat-mtime", type=int, default=DEFAULT_FAT_MTIME, metavar="EPOCH",
                        help="UTC Unix timestamp for FAT writes (default 2010-01-01 00:00:00)")
    parser.add_argument("--repo", type=Path, default=CHECKOUT, help="checkout containing the existing host helpers")
    args = parser.parse_args()
    try:
        assemble(args)
    except (OSError, ValueError, struct.error, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"error: {exc}\n")


if __name__ == "__main__":
    main()
