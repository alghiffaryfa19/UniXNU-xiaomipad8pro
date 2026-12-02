#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the audio extractors with synthetic ACDB and tuning data."""
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent

for name in ("spk-prot-extract.py", "spk-dolby-extract.py", "mic-ns-extract.py"):
    subprocess.run([sys.executable, HERE / name, "--self-test"], check=True)

with tempfile.TemporaryDirectory() as directory:
    for name in ("spk-prot-extract.py", "spk-dolby-extract.py", "mic-ns-extract.py"):
        result = subprocess.run([sys.executable, HERE / name, "check", Path(directory) / "missing.bin"],
                                capture_output=True, text=True)
        assert result.returncode == 1 and result.stderr.startswith("Error:"), result.stderr
