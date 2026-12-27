#!/bin/bash
# Host test of what PS4_GNM_MATH=relaxed does to a shader's text (ps4_gnm_shader_math.h). No window, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/tests/gnmdriver/shader_math_unit.cpp" -o "$T/unit"
"$T/unit"
