#!/bin/bash
# Host test of the GNM driver's texture-detail report, PS4_GNM_LOD_STATS (tests/gnmdriver/lod_stats_unit.cpp against
# pkg/runtime/modules/libSceGnmDriver/ps4_gnm_lod_stats.h). No GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/tests/gnmdriver/lod_stats_unit.cpp" -o "$T/lod_stats_unit"
"$T/lod_stats_unit"
