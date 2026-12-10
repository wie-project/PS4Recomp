#!/bin/bash
# Host test of the GNM renderer's flattened-read hazard rule (tests/gnmdriver/flat_hazard_unit.cpp against
# pkg/runtime/modules/libSceGnmDriver/ps4_gnm_flat_hazard.h). Pure logic: no Metal, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/tests/gnmdriver/flat_hazard_unit.cpp" -o "$T/flat_hazard_unit"
"$T/flat_hazard_unit"
