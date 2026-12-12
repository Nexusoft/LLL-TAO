#!/usr/bin/env python3
"""Include the Noise crate dependency license files and locked versions."""

import json
import shutil
import subprocess
import sys
from pathlib import Path


manifest = Path("src/LLP/mining-noise/Cargo.toml").resolve()
destination = Path(sys.argv[1])
rust_info = subprocess.check_output(["rustc", "-vV"], text=True)
host = next(line.removeprefix("host: ") for line in rust_info.splitlines()
            if line.startswith("host: "))
metadata = json.loads(subprocess.check_output([
    "cargo", "metadata", "--locked", "--format-version", "1",
    "--filter-platform", host, "--manifest-path", str(manifest),
]))
destination.mkdir(parents=True, exist_ok=True)
shutil.copy2(manifest.with_name("Cargo.lock"), destination / "Cargo.lock")
for package in metadata["packages"]:
    if package["id"] == metadata["resolve"]["root"]:
        continue
    source = Path(package["manifest_path"]).parent
    notices = [p for p in source.iterdir() if p.is_file() and
               p.name.upper().startswith(("LICENSE", "LICENCE", "COPYING", "NOTICE"))]
    if package["license_file"]:
        notices.append(source / package["license_file"])
    if not notices:
        raise RuntimeError(f"No license file for {package['name']} {package['version']}")
    target = destination / f"{package['name']}-{package['version']}"
    target.mkdir()
    for notice in set(notices):
        shutil.copy2(notice, target / notice.name)
