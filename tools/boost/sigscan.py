#!/usr/bin/env python3
"""Verify every byte signature in src/boost/game_sigs.hpp across all 4 local libminecraftpe.so builds.

Checks:
  - 1.26.70.3: every signature matches EXACTLY ONCE at its expected ELF virtual address,
    and hooked functions (ResizeLambdaRun, FrameBuilderEndFrame) also match uniquely with
    their first 16 bytes wildcarded (tail16) so hook chaining works if another mod hooks first.
  - 1.26.52.3, 1.26.60.4, 1.26.66.1: reports hit counts (0 expected = safe auto-disable on other builds).

Usage:
  python3 tools/boost/sigscan.py [header_path] [re_base_dir]
"""
import re
import sys
from pathlib import Path

EXPECTED_70 = {
    "ResizeLambdaRun": 0x907C930,
    "FrameBuilderEndFrame": 0x1180BAFC,
    "MinecraftGameRefreshSize": 0x8FE1730,
    "FrameBuilderSetResolution": 0x11806D8C,
    "FrameBuilderSetRenderResolution": 0x11807208,
}
TAIL16_SIGS = {"ResizeLambdaRun", "FrameBuilderEndFrame"}

BUILD_DIRS = [
    ("1.26.52.3", "mcpe-1.26.52.3/libminecraftpe.so"),
    ("1.26.60.4", "mcpe-1.26.60.4/libminecraftpe.so"),
    ("1.26.66.1", "mcpe-1.26.66.1/libminecraftpe.so"),
    ("1.26.70.3", "mcpe-1.26.70.3/libminecraftpe.so"),
]


def parse_signatures(header_path: Path) -> dict[str, list[str]]:
    src = header_path.read_text()
    sigs: dict[str, list[str]] = {}
    for m in re.finditer(r'constexpr const char \*(\w+)\s*=\s*((?:\s*"[^"]*")+);', src):
        sigs[m.group(1)] = " ".join(re.findall(r'"([^"]*)"', m.group(2))).split()
    return sigs


def compile_tokens(tokens: list[str]) -> re.Pattern[bytes]:
    return re.compile(
        b"".join(b"." if t == "?" else re.escape(bytes([int(t, 16)])) for t in tokens),
        re.S,
    )


def scan_pattern(data: bytes, pat: re.Pattern[bytes], offset_adjust: int = 0) -> list[int]:
    hits: list[int] = []
    for m in pat.finditer(data):
        addr = m.start() - offset_adjust
        if addr >= 0:
            hits.append(addr)
        if len(hits) >= 4:
            break
    return hits


def main() -> int:
    repo_root = Path(__file__).resolve().parents[2]
    header_path = Path(sys.argv[1]) if len(sys.argv) >= 2 else repo_root / "src/boost/game_sigs.hpp"
    re_base = (
        Path(sys.argv[2])
        if len(sys.argv) >= 3
        else repo_root.parent / "levi-litematica/re"
    )

    sigs = parse_signatures(header_path)
    if not sigs:
        print(f"FAIL: no signatures found in {header_path}", file=sys.stderr)
        return 1

    compiled = {name: compile_tokens(toks) for name, toks in sigs.items()}
    compiled_tail16 = {
        name: compile_tokens(toks[16:])
        for name, toks in sigs.items()
        if name in TAIL16_SIGS and len(toks) > 16
    }

    results: dict[str, dict[str, tuple[list[int], list[int] | None]]] = {}
    for ver, rel in BUILD_DIRS:
        lib_path = re_base / rel
        if not lib_path.is_file():
            print(f"FAIL: missing game library {lib_path}", file=sys.stderr)
            return 1
        data = lib_path.read_bytes()
        ver_res: dict[str, tuple[list[int], list[int] | None]] = {}
        for name in sigs:
            hits = scan_pattern(data, compiled[name], 0)
            thits = scan_pattern(data, compiled_tail16[name], 16) if name in compiled_tail16 else None
            ver_res[name] = (hits, thits)
        results[ver] = ver_res

    print(f"Header: {header_path}")
    print(f"{'Signature':32s} | {'52.3':6s} | {'60.4':6s} | {'66.1':6s} | {'70.3':22s} | Status")
    print("-" * 94)

    failed = False
    for name in sigs:
        c52 = len(results["1.26.52.3"][name][0])
        c60 = len(results["1.26.60.4"][name][0])
        c66 = len(results["1.26.66.1"][name][0])
        hits70, thits70 = results["1.26.70.3"][name]

        ok70 = len(hits70) == 1
        if ok70 and name in EXPECTED_70 and hits70[0] != EXPECTED_70[name]:
            ok70 = False

        tail_ok = True
        tail_str = ""
        if thits70 is not None:
            tail_ok = len(thits70) == 1 and ok70 and thits70[0] == hits70[0]
            tail_str = f" tail16={len(thits70)}"

        ok = ok70 and tail_ok
        if not ok:
            failed = True

        col70 = f"{len(hits70)} ({hex(hits70[0]) if hits70 else '-'}{tail_str})"
        status = "OK" if ok else "FAIL"
        print(f"{name:32s} | {c52:6d} | {c60:6d} | {c66:6d} | {col70:22s} | [{status}]")

    if failed:
        print("\nSIGSCAN FAILED: one or more 1.26.70.3 checks failed.")
        return 1

    print(f"\nALL {len(sigs)} SIGNATURES VERIFIED UNIQUE IN 1.26.70.3 (tail16 verified on hooked targets).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
