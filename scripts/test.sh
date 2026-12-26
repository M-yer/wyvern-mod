#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p scripts/.build
export TMPDIR="$PWD/scripts/.build"

CXX_BIN="${CXX:-c++}"
FLAGS=(-std=c++20 -O2 -Wall -Wextra -Werror)

"$CXX_BIN" "${FLAGS[@]}" -Isrc \
  tests/proxy_test.cpp src/loader/config.cpp src/boost/boost_config.cpp \
  -o scripts/.build/proxy_test
scripts/.build/proxy_test

"$CXX_BIN" "${FLAGS[@]}" -Isrc \
  tests/adapter_test.cpp src/adapter/frame_walker.cpp \
  -o scripts/.build/adapter_test
scripts/.build/adapter_test

"$CXX_BIN" "${FLAGS[@]}" -Isrc/boost \
  src/boost/tests/boost_tests.cpp \
  src/boost/boost_config.cpp \
  src/boost/boost_log.cpp \
  src/boost/quality_ladder.cpp \
  src/boost/render_scale_math.cpp \
  -o scripts/.build/boost_test
scripts/.build/boost_test

# Preloader headers: local vendor copy, or the one scripts/build.sh fetched.
PL_INC=vendor/preloader-android/include
[[ -d "$PL_INC" ]] || PL_INC=scripts/.build/_deps/preloader_android-src/include
[[ -d "$PL_INC" ]] || { echo "Run scripts/build.sh first (fetches preloader-android headers)" >&2; exit 1; }
MENU_FLAGS=("${FLAGS[@]}" -pthread -Isrc -I"$PL_INC")
MENU_OBJECTS=()
for source in src/menu.cpp src/safemode.cpp src/i18n.cpp src/opt/game_opt.cpp src/loader/{diagnostics,fps_overlay,config,log,metrics}.cpp src/boost/{boost_config,boost_log,render_scale}.cpp; do
  object="scripts/.build/menu-$(basename "$source").o"
  "$CXX_BIN" "${MENU_FLAGS[@]}" -c "$source" -o "$object"
  MENU_OBJECTS+=("$object")
done
for flag in -DNO_MENU -DMOCK_MENU; do
  "$CXX_BIN" "${MENU_FLAGS[@]}" "$flag" tests/menu_test.cpp "${MENU_OBJECTS[@]}" -o scripts/.build/menu_test
  scripts/.build/menu_test
done
python3 tests/menu_schema.py

LIVE_OBJECTS=()
for source in src/menu.cpp src/safemode.cpp src/i18n.cpp src/opt/game_opt.cpp src/loader/{diagnostics,fps_overlay,config,log,metrics}.cpp src/boost/{boost_config,boost_log,boost_init}.cpp; do
  object="scripts/.build/live-$(basename "$source").o"
  "$CXX_BIN" "${MENU_FLAGS[@]}" -c "$source" -o "$object"
  LIVE_OBJECTS+=("$object")
done
"$CXX_BIN" "${MENU_FLAGS[@]}" tests/live_scale_test.cpp "${LIVE_OBJECTS[@]}" -o scripts/.build/live_scale_test
scripts/.build/live_scale_test

"$CXX_BIN" "${FLAGS[@]}" -pthread -Isrc tests/texture_dump_test.cpp -o scripts/.build/texture_dump_test
scripts/.build/texture_dump_test

"$CXX_BIN" "${FLAGS[@]}" -Isrc tests/metrics_test.cpp src/loader/metrics.cpp -o scripts/.build/metrics_test
scripts/.build/metrics_test

"$CXX_BIN" "${FLAGS[@]}" -pthread -Isrc \
  tests/fps_overlay_test.cpp src/loader/fps_overlay.cpp src/loader/diagnostics.cpp src/loader/metrics.cpp src/loader/log.cpp src/loader/config.cpp src/boost/boost_config.cpp \
  -o scripts/.build/fps_overlay_test
scripts/.build/fps_overlay_test

"$CXX_BIN" "${FLAGS[@]}" -pthread -Isrc \
  tests/safemode_test.cpp src/safemode.cpp src/loader/config.cpp src/loader/log.cpp src/boost/boost_config.cpp \
  -o scripts/.build/safemode_test
scripts/.build/safemode_test

"$CXX_BIN" "${FLAGS[@]}" -Isrc tests/uniform_layout_test.cpp -o scripts/.build/uniform_layout_test
scripts/.build/uniform_layout_test

"$CXX_BIN" "${FLAGS[@]}" -Isrc tests/opt_test.cpp -o scripts/.build/opt_test
scripts/.build/opt_test

"$CXX_BIN" "${FLAGS[@]}" -pthread -Isrc \
  tests/i18n_test.cpp src/i18n.cpp src/safemode.cpp src/loader/config.cpp src/loader/log.cpp \
  src/loader/diagnostics.cpp src/loader/metrics.cpp src/boost/boost_config.cpp \
  -o scripts/.build/i18n_test
scripts/.build/i18n_test
WYVERN_UI_LANG=zh scripts/.build/i18n_test
python3 tests/i18n_coverage.py

# With NDK Vulkan headers, also run the actual renderer on a host ICD.
if [[ -n "${NDK:-}" ]]; then
  if [[ -z "${WYVERN_GLSLANG_DIR:-}" && -d ../Wyvern-vkport/src/vk/.build/glslang-15.1.0 ]]; then
    export WYVERN_GLSLANG_DIR="$(cd ../Wyvern-vkport/src/vk/.build/glslang-15.1.0 && pwd)"
  fi
  bash src/vk/scripts/build_host_test.sh
fi
