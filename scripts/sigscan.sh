#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p scripts/.build
export TMPDIR="$PWD/scripts/.build"
"${CXX:-c++}" -std=c++20 -O2 -Wall -Wextra -Werror -UNDEBUG -Isrc tests/sigscan.cpp src/loader/resolve.cpp -o scripts/.build/sigscan
scripts/.build/sigscan "${1:-../levi-litematica/re}"
