"""Exercise the same saved profile in two independent host processes."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as profile:
    env = dict(os.environ, RECOMP_SETTINGS=str(Path(profile) / "settings.toml"), AMPED_KEYBOARD_AXES="1")
    for mode in ("save", "reload"):
        subprocess.run([sys.argv[1], mode], env=env, check=True)
