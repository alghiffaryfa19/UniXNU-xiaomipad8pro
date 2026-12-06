"""Run the release entry point with file-backed ESP and Data fixtures."""
import os
import subprocess

from release import D, SCRIPTS, load

settings = load(D / "install-commands.json")
direction = os.environ.get("R5U7_REPLAY", "from_installed")
command = settings["commands"][0] if direction == "from_installed" else settings[direction]
environment = {**os.environ, **settings["environment"], "PAD_INSTALL_PYTHON": str(SCRIPTS / "dry-driver")}
subprocess.run(command, env=environment, check=True)
