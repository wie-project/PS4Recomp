#!/bin/bash
# GPU test of PS4_GNM_MATH=relaxed: a marked text's options, store key and tests for NaN (tests/gnm_metal_test/shader_math.mm).
# Synthetic; a few milliseconds of GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
D="$ROOT/pkg/runtime/modules/libSceGnmDriver"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++20 -fobjc-arc -O1 -Wall -Wno-deprecated-declarations -I"$D" -I"$ROOT/pkg/runtime" -I"$ROOT/pkg/runtime/include" \
  "$ROOT/tests/gnm_metal_test/shader_math.mm" "$D/ps4_gnm_library_store.mm" -framework Metal -framework Foundation -o "$T/unit"
"$T/unit"
