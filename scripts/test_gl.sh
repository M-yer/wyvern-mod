#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p scripts/.build/gl-headers
export TMPDIR="$PWD/scripts/.build" MESA_SHADER_CACHE_DIR="$PWD/scripts/.build/mesa"
if [[ -n "${NDK:-}" ]]; then
  cp -R "$NDK"/toolchains/llvm/prebuilt/*/sysroot/usr/include/{GLES2,GLES3,EGL,KHR} scripts/.build/gl-headers/
fi
python3 scripts/embed_shaders.py scripts/.build/gl-headers/turbo_shaders.hpp
"${CXX:-c++}" -std=c++20 -O2 -Wall -Wextra -Werror -Isrc -Iscripts/.build/gl-headers \
  tests/gl_test.cpp src/turbo/{gl,world}.cpp src/loader/{log,metrics}.cpp src/boost/render_scale_math.cpp \
  -Wl,--wrap=glGetString,--wrap=glGetError,--wrap=glGetIntegerv,--wrap=glFenceSync,--wrap=glUseProgram,--wrap=glDrawArrays -l:libEGL.so.1 -l:libGLESv2.so.2 -o scripts/.build/gl_test
export EGL_PLATFORM=surfaceless LIBGL_ALWAYS_SOFTWARE=1
scripts/.build/gl_test
MESA_EXTENSION_OVERRIDE=-GL_EXT_disjoint_timer_query WYVERN_EXPECT_FENCE=1 scripts/.build/gl_test
