#!/usr/bin/env python3
"""Adapt the recorded Pad1 cutover writer to pad-install's writer interface."""

import argparse
import hashlib
import importlib.util
from pathlib import Path
import sys

from pad_esp_transfer import Stop

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--legacy-writer", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--gpt-head", required=True)
    parser.add_argument("--gpt-tail", required=True)
    parser.add_argument("--log", required=True)
    commands = parser.add_subparsers(dest="action", required=True)
    install = commands.add_parser("install")
    install.add_argument("--new", required=True)
    install.add_argument("--new-sha", required=True)
    install.add_argument("--expect-record", type=Path, required=True)
    install.add_argument("--backup-dir", required=True)
    rollback = commands.add_parser("rollback")
    rollback.add_argument("--to", required=True)
    rollback.add_argument("--to-sha", required=True)
    rollback.add_argument("--from-sha", required=True)
    rollback.add_argument("--from-image", required=True)
    args = parser.parse_args()
    spec = importlib.util.spec_from_file_location("piano_pad1_cutover_writer", args.legacy_writer)
    writer = importlib.util.module_from_spec(spec)
    try:
        spec.loader.exec_module(writer)
        pins = []
        gpt_dir = writer.gpt_dir() if hasattr(writer, "gpt_dir") else writer.GPT_DIR
        for part in ("head", "tail"):
            with (gpt_dir / f"final-gpt-{part}.bin").open("rb") as handle:
                pins.append(hashlib.file_digest(handle, "sha256").hexdigest())
    except Stop as error:
        print(f"STOP: {error}", file=sys.stderr)
        return 1
    if pins != [args.gpt_head, args.gpt_tail]:
        parser.error("The cutover writer GPT files differ from the recorded Pad1 pins")

    if args.action == "install":
        record = args.expect_record
        if not record.is_file():
            parser.error("Pad1 current build record is unavailable. Supply --expect-record.")
        argv = ["install", "--new", args.new, "--new-sha", args.new_sha,
                "--expect-files", str(record), "--backup-dir", args.backup_dir]
    else:
        argv = ["rollback", "--to", args.to, "--to-sha", args.to_sha,
                "--from-sha", args.from_sha, "--from-image", args.from_image]
    sys.argv = [str(args.legacy_writer), *argv, "--log", args.log]
    return writer.main()


if __name__ == "__main__":
    sys.exit(main())
