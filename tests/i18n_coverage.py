#!/usr/bin/env python3
"""Every literal passed to i18n::tr() in src/ must have a Chinese entry in i18n.cpp."""
import re
from pathlib import Path

root = Path(__file__).resolve().parent.parent
source = (root / "src/i18n.cpp").read_text(encoding="utf-8")
pairs = re.findall(r'\{\s*"((?:[^"\\]|\\.)*)"\s*,\s*"((?:[^"\\]|\\.)*)"\s*\}', source)

keys = {}
for english, chinese in pairs:
    assert english not in keys, f"duplicate i18n key: {english}"
    assert chinese, f"empty Chinese text for: {english}"
    keys[english] = chinese

used = set()
for path in sorted((root / "src").rglob("*.cpp")):
    if path.name == "i18n.cpp":
        continue
    for match in re.finditer(r'\bi18n::tr\("((?:[^"\\]|\\.)*)"\)', path.read_text(encoding="utf-8")):
        used.add(match.group(1))

missing = sorted(used - keys.keys())
assert not missing, f"i18n keys without Chinese text: {missing}"
print(f"[PASS] i18n coverage: {len(used)} menu strings translated ({len(keys)} entries)")
