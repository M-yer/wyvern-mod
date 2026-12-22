#!/usr/bin/env bash
# With NDK set, expose only the Vulkan headers to the host compiler and test
# the backend on a local Vulkan ICD as well as the portable shader tests.
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD_DIR="${BUILD_DIR:-.build/host_test}"
mkdir -p "$BUILD_DIR"
export TMPDIR="$(cd "$BUILD_DIR" && pwd)"
EXTRA=()
if [[ -n "${NDK:-}" ]]; then
  mkdir -p "$BUILD_DIR/headers"
  for headers in "$NDK"/toolchains/llvm/prebuilt/*/sysroot/usr/include/{vulkan,vk_video}; do
    if [[ -d "$headers" ]]; then
      cp -R "$headers" "$BUILD_DIR/headers/"
    fi
  done
  EXTRA+=("-DWYVERN_VULKAN_HEADERS=$TMPDIR/headers")
fi
if [[ -n "${WYVERN_GLSLANG_DIR:-}" ]]; then
  EXTRA+=("-DWYVERN_GLSLANG_DIR=$WYVERN_GLSLANG_DIR")
fi
cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release "${EXTRA[@]}" "$@"
cmake --build "$BUILD_DIR" -j "${JOBS:-2}"
ctest --test-dir "$BUILD_DIR" --output-on-failure
