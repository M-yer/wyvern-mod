#!/usr/bin/env bash
# Builds scripts/.build/libWyvern.so (arm64) and release/Wyvern-v0.0.12-26.70-arm64.levipack.
# Requires Android NDK r28c: set NDK=/path/to/android-ndk-r28c.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${NDK:?Set NDK to your Android NDK r28c directory}"

mkdir -p scripts/.build
export TMPDIR="$PWD/scripts/.build"
EXTRA_CMAKE=()
# Optional offline source cache (folders fmt-src, nlohmann_json-src, ...); otherwise FetchContent downloads.
DEPS_CACHE="${WYVERN_DEPS_CACHE:-}"
if [[ -n "$DEPS_CACHE" && -d "$DEPS_CACHE/fmt-src" && -d "$DEPS_CACHE/nlohmann_json-src" ]]; then
  DEPS_ABS="$(cd "$DEPS_CACHE" && pwd)"
  EXTRA_CMAKE+=(
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON
    -DFETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON="$DEPS_ABS/nlohmann_json-src"
    -DFETCHCONTENT_SOURCE_DIR_BOOST_PFR="$DEPS_ABS/boost_pfr-src"
    -DFETCHCONTENT_SOURCE_DIR_MAGIC_ENUM="$DEPS_ABS/magic_enum-src"
    -DFETCHCONTENT_SOURCE_DIR_FMT="$DEPS_ABS/fmt-src"
    -DFETCHCONTENT_SOURCE_DIR_LUNASVG="$DEPS_ABS/lunasvg-src"
  )
fi

# Reuse local glslang-15.1.0 source cache when available so builds stay fast & offline.
for _glslang_cand in \
  "${WYVERN_GLSLANG_DIR:-}" \
  "src/vk/.build/glslang-15.1.0" \
  "vendor/glslang"; do
  if [[ -n "$_glslang_cand" && -f "$_glslang_cand/CMakeLists.txt" ]]; then
    GLSLANG_ABS="$(cd "$_glslang_cand" && pwd)"
    EXTRA_CMAKE+=(-DWYVERN_GLSLANG_DIR="$GLSLANG_ABS")
    break
  fi
done

cmake -S . -B scripts/.build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DCMAKE_BUILD_TYPE=MinSizeRel \
  "${EXTRA_CMAKE[@]}" \
  "$@"
cmake --build scripts/.build --target Wyvern wyvern_vk_selftest --parallel "${JOBS:-1}"
pack=release/Wyvern-v0.0.12-26.70-arm64.levipack
python3 scripts/package.py scripts/.build/libWyvern.so manifest.json "$pack"
python3 scripts/tester_kit.py "$pack"
