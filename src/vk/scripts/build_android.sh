#!/usr/bin/env bash
# Builds Android arm64-v8a static library `libwyvern_vk.a` and executable `wyvern_vk_selftest`.
# Requires Android NDK r28c: set NDK=/path/to/android-ndk-r28c.
set -euo pipefail
cd "$(dirname "$0")/.."

NDK="${NDK:?Set NDK to your Android NDK r28c directory}"
if [[ ! -f "$NDK/build/cmake/android.toolchain.cmake" ]]; then
  echo "ERROR: Android NDK not found at: $NDK (set NDK=/path/to/android-ndk)" >&2
  exit 1
fi

BUILD_DIR="${BUILD_DIR:-.build/android_arm64}"
cmake -S . -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-28 \
  -DCMAKE_BUILD_TYPE=Release \
  "$@"
cmake --build "$BUILD_DIR" --target wyvern_vk wyvern_vk_selftest -j 4
ls -lh "$BUILD_DIR/libwyvern_vk.a" "$BUILD_DIR/libwyvern_vk_shader.a" "$BUILD_DIR/wyvern_vk_selftest"
