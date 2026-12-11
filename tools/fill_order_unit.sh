#!/bin/bash
# Host test of the GNM driver's order of GPU work around fills nobody waits for (ps4_gnm_fill_order.h).
# No window, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/tests/gnmdriver/fill_order_unit.cpp" -o "$T/unit"
"$T/unit"
