#!/bin/bash
# Host test of the GNM driver's quick answers to its per-draw checks (ps4_gnm_quick_checks.h) against
# the full ones. No window, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/tests/gnmdriver/quick_checks_unit.cpp" -o "$T/unit"
"$T/unit"
