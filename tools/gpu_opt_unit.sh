#!/bin/bash
# Host test of the GNM renderer's GPU switches (tests/gnmdriver/gpu_opt_unit.cpp against
# pkg/runtime/modules/libSceGnmDriver/ps4_gnm_gpu_opt.h). Pure logic: no Metal, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/tests/gnmdriver/gpu_opt_unit.cpp" -o "$T/gpu_opt_unit"
"$T/gpu_opt_unit"
