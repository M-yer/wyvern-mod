#!/usr/bin/env python3
"""Rebuild the local tester kit from the pack just produced by build.sh."""
import shutil
import sys
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile

pack = Path(sys.argv[1])
kit = Path(__file__).resolve().parents[1] / "tester-kit"
readme = kit / "README.txt"
if pack.name not in readme.read_text(encoding="utf-8"):
    sys.exit("Update the tester instructions to match the built levipack")
copy = kit / pack.name
shutil.copyfile(pack, copy)
archive = kit.parent / "Wyvern-tester-kit.zip"
with ZipFile(archive, "w", ZIP_DEFLATED) as output:
    for item in (readme, copy):
        output.write(item, f"tester-kit/{item.name}")
print(f"Packed {archive.name} ({archive.stat().st_size} bytes)")
