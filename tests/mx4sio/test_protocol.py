#!/usr/bin/env python3
"""Build and run the MX4SIO protocol test (test_protocol.c) on the host."""
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1]
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "test_protocol"
    subprocess.run(
        ["cc", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
         "-fsanitize=address,undefined",
         "-DPIN_PSX_ACK=16", "-DPIN_PSX_SEL=17", "-DPIN_PSX_CLK=18", "-DPIN_PSX_CMD=19",
         "-DPIN_PSX_DAT=20",
         "-I", str(here / "stubs"), "-I", str(root / "src"), "-I", str(root / "src/mx4sio"),
         str(here / "test_protocol.c"), "-o", str(binary)],
        check=True)
    subprocess.run([str(binary)], check=True)
