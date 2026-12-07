import contextlib
from concurrent.futures import ThreadPoolExecutor
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import re
import socket
import sys
import tempfile
from threading import Barrier
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.request import ProxyHandler, build_opener

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import pad_esp_transfer

HERE = Path(__file__).resolve().parent
MIB = 1 << 20


def sha(data):
    return hashlib.sha256(data).hexdigest()


class FakeMaintenance:
    def __init__(self, image, pins, node, layout, downloads, uploads):
        self.image = bytearray(image)
        self.pins = pins
        self.node = node
        self.layout = layout
        self.downloads = downloads
        self.uploads = uploads
        self.files = {}
        self.fetch_ports = []
        self.http = build_opener(ProxyHandler({}))

    def fetch(self, name, port):
        if getattr(self, "fail_stage", False) and name.startswith("new-"):
            raise pad_esp_transfer.Stop("could not stage the first ESP piece")
        self.fetch_ports.append(port)
        with self.http.open(f"http://127.0.0.1:{port}/{name}", timeout=5) as response:
            self.files[name] = response.read()
        return f"sha256={sha(self.files[name])}"

    def command(self, command, timeout=120):
        if command.startswith(". /etc/piano-network "):
            self.download_port = int(re.search(r"http://\$PIANO_HOST_IP:(\d+)/tablet.sh", command)[1])
            self.downloads.wait(timeout=5)
            self.fetch("tablet.sh", self.download_port)
            return ""
        if command.startswith(("rm -f /run/pp/", "chmod +x /run/pp/maint-fast-io")):
            return ""
        shell, script, action, *args = command.split()
        assert (shell, script) == ("sh", "/run/pp/tablet.sh"), command
        if action == "map":
            return (f"lun0=sda\nlun0_block_size=4096\nlun0_bytes={self.layout.lun0_bytes}\nmounted=0\n"
                    f"esp={self.node} {self.layout.esp_first * 8} {self.layout.esp_blocks * 8}\n"
                    f"macos_data=sda36 {90401792 * 8} {(124552186 - 90401792 + 1) * 8}\n")
        if action == "hash":
            if args[0] == "sda" and args[2] in ("6", "5"):
                return f"sha256={self.pins[args[2] == '5']}"
            return f"sha256={sha(self.image)}"
        if action == "file-sha":
            return f"sha256={sha(self.files[args[0]])}"
        if action == "fetch":
            return self.fetch(args[0], int(args[2]))
        if action == "send":
            assert args[:4] == [self.node, "0", str(self.layout.esp_blocks), "4096"], command
            self.upload_port = int(args[4])
            self.uploads.wait(timeout=5)
            with socket.create_connection(("127.0.0.1", self.upload_port), timeout=5) as connection:
                connection.sendall(self.image)
            return "sent=0"
        if action == "write":
            assert "ESP_WRITE_STARTED" in self.writer_log.read_text()
            name, node, first, block = args
            assert node == self.node, command
            data = self.files[name]
            offset = int(first) * int(block)
            self.image[offset:offset + len(data)] = data
            return ""
        if action == "drop-caches":
            return ""
        raise AssertionError(command)


class FixtureServer(pad_esp_transfer.Server):
    def receive(self, dest, start_cmd, timeout=5):
        return super().receive(dest, start_cmd, timeout=timeout)


class ConcurrentWritersTests(unittest.TestCase):
    def test_both_writers_install_and_restore_with_concurrent_loopback_transfers(self):
        with tempfile.TemporaryDirectory(prefix="esp-transfer-", dir=HERE) as temp:
            root = Path(temp)
            downloads, uploads = Barrier(2), Barrier(2)
            common = ModuleType("common")
            common.DEVICE = root
            common.LBA = 4096
            common.fat32_read = lambda path: {"problems": [], "files": {}}
            with patch.dict(sys.modules, {"common": common, "unit_profile": ModuleType("unit_profile")}):
                with patch.object(sys, "path", sys.path.copy()):
                    writers = [self.load_writer(name) for name in ("esp-write", "esp-write-pad2")]
            with patch.object(pad_esp_transfer, "LISTEN_HOST", "127.0.0.1"), \
                    patch.object(tempfile, "tempdir", temp), contextlib.redirect_stdout(io.StringIO()), \
                    ThreadPoolExecutor(max_workers=2) as pool:
                futures = [pool.submit(self.install_and_restore, writer, root / str(index), index, downloads, uploads)
                           for index, writer in enumerate(writers)]
                ports = [port for future in futures for port in future.result(timeout=20)]
            self.assertEqual(len(set(ports)), 4, ports)
            for port in ports:
                with socket.socket() as connection:
                    connection.settimeout(1)
                    self.assertNotEqual(connection.connect_ex(("127.0.0.1", port)), 0)

    def test_both_writers_stop_on_first_piece_fetch_failure_without_writing(self):
        with tempfile.TemporaryDirectory(prefix="esp-transfer-", dir=HERE) as temp:
            root = Path(temp)
            common = ModuleType("common")
            common.DEVICE = root
            common.LBA = 4096
            common.fat32_read = lambda path: {"problems": [], "files": {}}
            with patch.dict(sys.modules, {"common": common, "unit_profile": ModuleType("unit_profile")}):
                with patch.object(sys, "path", sys.path.copy()):
                    writers = [self.load_writer(name) for name in ("esp-write", "esp-write-pad2")]
            with patch.object(pad_esp_transfer, "LISTEN_HOST", "127.0.0.1"), \
                    patch.object(tempfile, "tempdir", temp), contextlib.redirect_stdout(io.StringIO()):
                for index, writer in enumerate(writers):
                    self.install_and_restore(writer, root / str(index), index, Barrier(1), Barrier(1), fail_stage=True)

    def load_writer(self, name):
        spec = importlib.util.spec_from_file_location(name, HERE.parent / f"{name}.py")
        writer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(writer)
        writer.Server = FixtureServer
        return writer

    def install_and_restore(self, writer, root, index, downloads, uploads, *, fail_stage=False):
        root.mkdir()
        original = bytes([65 + index]) * (2 * MIB)
        update = bytes([97 + index]) * MIB + original[MIB:]
        image = root / "new.img"
        image.write_bytes(update)
        record = root / "installed.json"
        record.write_text(json.dumps({"files": {}, "image": "old.img"}))
        image.with_suffix(".json").write_text(json.dumps({"sha256": sha(update), "image": image.name}))
        writer.TABLET_SH = root / "tablet.sh"
        writer.TABLET_SH.write_bytes(f"tool for {index}".encode())
        writer.GPT_DIR = root
        for part in ("head", "tail"):
            (root / f"final-gpt-{part}.bin").write_text(part)
        pins = sha(b"head"), sha(b"tail")
        layout = SimpleNamespace(lun0_blocks=writer.LUN_BLOCKS if index == 0 else 150_000_000,
                                 esp_number=37 if index == 0 else 40,
                                 esp_first=writer.ESP_LBA if index == 0 else 37187584,
                                 esp_blocks=len(original) // 4096)
        layout.lun0_bytes = layout.lun0_blocks * 4096
        layout.tail_lba = layout.lun0_blocks - 5
        node = f"sda{layout.esp_number}"
        maint = FakeMaintenance(original, pins, node, layout, downloads, uploads)
        writer.ms = maint.command
        maint.fail_stage = fail_stage
        maint.writer_log = root / "writer.log"
        writer.LOG = maint.writer_log
        args = SimpleNamespace(new=image, new_sha=sha(update), expect_files=record, expect_record=record,
                               backup_dir=root / "backup", out=root, gpt_head=pins[0], gpt_tail=pins[1], log=maint.writer_log)
        if index == 0:
            writer.ESP_BLOCKS = layout.esp_blocks
            writer.FAST_IO = root / "maint-fast-io"
            writer.FAST_IO.write_bytes(b"fake helper")
        writer_args = (layout,) if index else ()
        if fail_stage:
            with self.assertRaisesRegex(pad_esp_transfer.Stop, "could not stage the first ESP piece"):
                writer.install(args, *writer_args)
            self.assertEqual(maint.image, original)
            self.assertNotIn("ESP_WRITE_STARTED", maint.writer_log.read_text())
            return
        self.assertEqual(writer.install(args, *writer_args), 0)
        self.assertEqual(maint.image, update)
        backup, = args.backup_dir.glob("*.img")
        self.assertEqual(backup.read_bytes(), original)
        download_port, upload_port = maint.download_port, maint.upload_port
        self.assertEqual(maint.fetch_ports, [download_port] * (2 if index else 3))

        maint.fetch_ports.clear()
        args.to, args.to_sha = backup, sha(original)
        args.from_image, args.from_sha = image, [sha(update)]
        self.assertEqual(writer.rollback(args, *writer_args), 0)
        self.assertEqual(maint.image, original)
        self.assertEqual(maint.fetch_ports, [maint.download_port] * (2 if index else 3))
        return download_port, upload_port


if __name__ == "__main__":
    unittest.main()
