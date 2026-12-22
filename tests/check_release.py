"""Compare the release, redistributable kit, licence notices and NDK output."""
from hashlib import sha256
from pathlib import Path
from subprocess import check_output
from zipfile import ZipFile

pack = Path("release/Wyvern-v0.0.12-26.70-arm64.levipack")
kit = Path("Wyvern-tester-kit.zip")
lib = Path("scripts/.build/libWyvern.so")
notices = ["third_party/NOTICE.txt", "third_party/asr/MIT.txt", "third_party/sgsr/LICENSE"]
files = ["manifest.json", "config/config.json", "config.schema.json", *notices]
with ZipFile(pack) as archive:
    assert archive.testzip() is None
    assert sorted(archive.namelist()) == sorted(files + [lib.name])
    for path in files:
        assert archive.read(path) == Path(path).read_bytes()
    assert archive.read(lib.name) == lib.read_bytes()
with ZipFile(kit) as archive:
    assert archive.testzip() is None
    assert sorted(archive.namelist()) == ["tester-kit/README.txt", "tester-kit/" + pack.name]
    assert archive.read("tester-kit/" + pack.name) == pack.read_bytes()
    readme = Path("tester-kit/README.txt").read_bytes()
    assert b"MEASURE" in readme and archive.read("tester-kit/README.txt") == readme
assert (Path("tester-kit") / pack.name).read_bytes() == pack.read_bytes()
for path in (lib, Path("scripts/.build/src/vk/wyvern_vk_selftest")):
    assert "AArch64" in check_output(["readelf", "-h", path], text=True)
    headers = check_output(["readelf", "-Wl", path], text=True)
    loads = [line.split() for line in headers.splitlines() if line.strip().startswith("LOAD ")]
    assert loads and all(int(load[-1], 16) >= 16384 for load in loads)
symbols = check_output(["readelf", "-W", "--dyn-syms", lib], text=True)
assert any(" UND " not in line and line.endswith(" PLGetModRegistration") for line in symbols.splitlines())
assert "TEXTREL" not in check_output(["readelf", "-d", lib], text=True)
for path in (pack, kit):
    print(path, path.stat().st_size, sha256(path.read_bytes()).hexdigest())
print("[PASS] arm64, 16 KB LOAD alignment, registration, notices, CRC and kit contents")
