import argparse
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest


TOOL = Path(__file__).resolve().with_name("mk-esp-c179.py")
ESP = runpy.run_path(str(TOOL))
ARCHIVE = Path(ESP["ARCHIVE"]) if ESP["ARCHIVE"] else None
NEW_HASH = b"\x12" * 20
ARM64 = 0x0100000C


def thin(subtype, signed=True):
    header = (0xFEEDFACF, ARM64, subtype, 2)
    if not signed:
        return struct.pack("<8I", *header, 0, 0, 0, 0)
    directory = bytearray(44)
    struct.pack_into(">III", directory, 0, 0xFADE0C02, len(directory), 0x20001)
    directory[36:38] = bytes((32, 2))  # hashSize and hashType
    directory[-1] = subtype
    blob = struct.pack(">5I", 0xFADE0CC0, 20 + len(directory), 1, 0, 20) + directory
    return struct.pack("<12I", *header, 1, 16, 0, 0, 0x1D, 16, 48, len(blob)) + blob


def fat(endian, wide, signed=True):
    magic, layout = (0xCAFEBABF, "IIQQII") if wide else (0xCAFEBABE, "IIIII")
    slices = [thin(0), thin(2, signed=signed)]
    raw = bytearray(320 + len(slices[1]))
    struct.pack_into(endian + "II", raw, 0, magic, len(slices))
    for i, (subtype, offset, body) in enumerate(zip((0, 2), (128, 320), slices)):
        values = (ARM64, subtype, offset, len(body), 6)
        if wide:
            values = (*values, 0)
        struct.pack_into(endian + layout, raw, 8 + i * struct.calcsize(endian + layout), *values)
        raw[offset:offset + len(body)] = body
    return bytes(raw)


class ESPTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if ARCHIVE is None:
            raise unittest.SkipTest("set PIANO_ESP_ARCHIVE to the c17.7/c17.8 fixture archive")
        cls.base_path = ARCHIVE / "trust/kernel.macho.trustcache.pad1-c177final"
        cls.base = cls.base_path.read_bytes()
        cls.modules, groups = ESP["parse_trust"](cls.base, cls.base_path)
        cls.hashes = {h for group in groups for h in group}
        cls.builder = staticmethod(ESP["load_helper"](
            "test_esp_soft_metal", ESP["CHECKOUT"] / "tooling/k27/stage-soft-metal.py").trust_bundle)

    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)

    def cli_refuses(self, expected, *options):
        output = self.root / "out"
        result = subprocess.run(
            [sys.executable, "-B", TOOL, "--pad", "pad1", "--base",
             ARCHIVE / "pad1/esp-pad1-0a0b00c3-c177final-di14.img", "--archive", ARCHIVE, "--out", output, *options],
            capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn(expected, result.stderr)
        self.assertFalse(output.exists())

    def test_all_slices_in_both_fat_formats_and_byte_orders(self):
        for endian in (">", "<"):
            for wide in (False, True):
                with self.subTest(endian=endian, wide=wide):
                    hashes = ESP["macho_cdhashes"](fat(endian, wide), "fat fixture")
                    self.assertEqual(hashes, [ESP["macho_cdhashes"](thin(s), "thin fixture")[0] for s in (0, 2)])
                    self.assertNotEqual(hashes[0][2], hashes[1][2])

    def test_unsigned_fat_slice_fails(self):
        binary = self.root / "partly-signed"
        binary.write_bytes(fat(">", True, signed=False))
        self.cli_refuses("fat slice CPU 0x100000c/0x2: missing CDHash", "--binary", binary)

    def test_unsigned_thin_fails(self):
        binary = self.root / "unsigned"
        binary.write_bytes(thin(0, signed=False))
        self.cli_refuses("missing CDHash: Mach-O slice is unsigned", "--binary", binary)

    def test_malformed_cdhash_fails(self):
        for value in ("", "a" * 39, "z" * 40):
            with self.subTest(value=value):
                self.cli_refuses("invalid or missing CDHash", "--cdhash", value)

    def test_missing_binary_fails(self):
        self.cli_refuses("No such file or directory", "--binary", self.root / "missing")

    def test_duplicate_explicit_cdhash_fails(self):
        value = "ca" * 20
        self.cli_refuses("duplicate CDHash", "--cdhash", value, "--cdhash", value.upper())

    def test_duplicate_binary_and_explicit_cdhash_fails(self):
        binary = self.root / "signed"
        binary.write_bytes(thin(0))
        digest = ESP["macho_cdhashes"](binary.read_bytes(), binary)[0][2]
        self.cli_refuses("duplicate CDHash", "--binary", binary, "--cdhash", digest.hex())

    def test_duplicate_in_c177final_fails(self):
        self.cli_refuses("present in the c17.7-final base", "--cdhash", min(self.hashes).hex())

    def test_41_modules_fails(self):
        forty = self.builder(ESP["C178_HASHES"], self.base)
        overflow = self.root / "trust-41"
        overflow.write_bytes(self.builder([NEW_HASH], forty))
        self.cli_refuses("41 trust-cache modules exceed the limit of 40", "--base-trust", overflow)

    def test_40_module_trust_cannot_be_used_as_c177final(self):
        forty = self.root / "trust-40"
        forty.write_bytes(self.builder(ESP["C178_HASHES"], self.base))
        self.cli_refuses("expected the pinned pad1 39-module", "--base-trust", forty)

    def test_wrong_pad_trust_fails(self):
        self.cli_refuses("expected the pinned pad1 39-module", "--base-trust",
                         ARCHIVE / "trust/kernel.macho.trustcache.pad2-c177final")

    def test_missing_prior_additive_cdhash_fails(self):
        trust = self.builder(ESP["C178_HASHES"] | {NEW_HASH}, self.base)
        files = dict.fromkeys((ESP["CONFIG"], ESP["KC"], ESP["ADT"], ESP["SEED"]), b"")
        files[ESP["TRUST"]] = trust
        metadata = {"sector_bytes": 4096, "total_sectors": 262144, "hidden_sectors": 90139648}
        with self.assertRaisesRegex(ValueError, f"missing CDHash from the ESP base additive module: {NEW_HASH.hex()}"):
            ESP["validate_esp_base"]("pad1", metadata, files, self.modules, self.hashes, ESP["C178_HASHES"])

    def test_new_cdhash_is_packed_with_all_nine_in_one_module(self):
        additive, _ = ESP["collect_cdhashes"]([NEW_HASH.hex()], [], self.hashes)
        _, modules, hashes = ESP["build_trust"](self.builder, self.base, self.modules, additive)
        self.assertEqual(len(modules), 40)
        self.assertEqual(modules[1:], self.modules)
        self.assertEqual(hashes[0], sorted(ESP["C178_HASHES"] | {NEW_HASH}))

    def test_explicit_trust_records_base_binary_without_adding_its_hash(self):
        binary = self.root / "base-signed"
        binary.write_bytes(thin(0))
        digest = ESP["macho_cdhashes"](binary.read_bytes(), binary)[0][2]
        additive, records = ESP["collect_cdhashes"](
            [NEW_HASH.hex()], [binary], self.hashes | {digest}, carry_c178=False)
        self.assertEqual(records[0]["slices"][0]["cdhash"], digest.hex())
        _, modules, hashes = ESP["build_trust"](self.builder, self.base, self.modules, additive)
        self.assertEqual(modules[1:], self.modules)
        self.assertEqual(hashes[0], [NEW_HASH])

    def test_payload_can_replace_boot_menu(self):
        menu = self.root / "unixnu.toml"
        menu.write_text('[boot]\ndefault = "macos-27.3"\n')
        target = ESP["CONFIG"]
        args = argparse.Namespace(payload=[f"{target}={menu}"], kc=None, adt=None)
        self.assertEqual(ESP["replacement_sources"](args, {target: b""}), {target: menu.resolve()})

    def test_payload_cannot_override_trust(self):
        args = argparse.Namespace(payload=[f"{ESP['TRUST']}={self.base_path}"], kc=None, adt=None)
        with self.assertRaisesRegex(ValueError, "expected an existing k273 userland ESP path"):
            ESP["replacement_sources"](args, {ESP["TRUST"]: self.base})


if __name__ == "__main__":
    unittest.main()
