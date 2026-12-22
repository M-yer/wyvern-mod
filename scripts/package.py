#!/usr/bin/env python3
"""Pack the mod only. LeviLauncher provides libpreloader.so."""
import json
import re
import subprocess
import sys
import zipfile
from pathlib import Path

lib, manifest_path, out = map(Path, sys.argv[1:])
manifest = json.loads(manifest_path.read_text())
data = lib.read_bytes()
if data[:6] != b"\x7fELF\x02\x01" or data[16:20] != b"\x03\x00\xb7\x00":
    sys.exit(f"{lib} is not an arm64 ELF shared object")
if (manifest.get("type"), manifest.get("name"), manifest.get("entry")) != (
        "preload-native", "Wyvern", lib.name):
    sys.exit("Incorrect manifest for Wyvern")
symbols = subprocess.check_output(["readelf", "--dyn-syms", "-W", lib], text=True)
if not any(line.endswith(" PLGetModRegistration") and " UND " not in line
           for line in symbols.splitlines()):
    sys.exit("Missing exported PLGetModRegistration")
# A global runtime symbol can bind to the game or preloader on older launchers.
runtime_symbols = re.findall(r"\s(_Z(?:T[ISV])?(?:NK?St6__ndk1|nw|na|dl|da)\S*)$", symbols, re.MULTILINE)
if runtime_symbols:
    sys.exit("Wyvern exposes or imports C++ runtime symbols: " + ", ".join(runtime_symbols))
out.parent.mkdir(parents=True, exist_ok=True)
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as pack:
    pack.write(manifest_path, "manifest.json")
    pack.write(lib, lib.name)
    # LeviLauncher counts every JSON file below config/ as an editable file.
    for name in ("config/config.json", "config.schema.json", "third_party/sgsr/LICENSE",
                 "third_party/asr/MIT.txt", "third_party/NOTICE.txt"):
        pack.write(manifest_path.parent / name, name)
print(f"Packed {out} ({out.stat().st_size} bytes)")
