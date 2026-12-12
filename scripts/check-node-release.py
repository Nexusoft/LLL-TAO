#!/usr/bin/env python3
"""Check release startup and version using an isolated node data directory."""

import subprocess
import socket
import sys
import tempfile
import time
from pathlib import Path


binary = str(Path(sys.argv[1]).resolve())
expected = sys.argv[2]
noise = len(sys.argv) > 3 and sys.argv[3] == "--noise"
if len(sys.argv) > 3 and not noise:
    raise ValueError(f"Unknown option: {sys.argv[3]}")


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


with tempfile.TemporaryDirectory(prefix="nexus-release-smoke-") as directory:
    work = Path(directory)
    log = work / "node.log"
    with log.open("w+b") as output:
        args = [
            binary, f"-datadir={work}", "-daemon=0", "-testnet=1", "-regtest=1",
            "-nodns=1", "-seedconnect=0", "-manager=0", "-listen=0",
            "-lookup=0", "-sync=0",
        ]
        if noise:
            args += ["-mining=1", "-miningnoise=1",
                     f"-miningport={free_port()}", f"-legacyminingport={free_port()}"]
        else:
            args += ["-mining=0"]
        child = subprocess.Popen(args, stdout=output, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline:
                output.flush()
                text = log.read_text(errors="replace")
                noise_started = "Mining Noise enabled on the mining listeners" in text
                if child.poll() is not None:
                    raise RuntimeError(f"Node exited with {child.returncode}:\n{text}")
                startup_complete = "Started up in " in text
                if expected in text and startup_complete and (not noise or noise_started):
                    print(f"Node startup reported {expected}" + (" with Noise enabled" if noise else ""))
                    break
                time.sleep(0.25)
            else:
                raise RuntimeError(f"Node did not report {expected}:\n{text}")
        finally:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
