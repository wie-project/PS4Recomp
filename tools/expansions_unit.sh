#!/bin/bash
# Host test of the capture and expansion shaders kept across sessions (tests/gnmdriver/expansions_unit.cpp). No GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
for S in address,undefined thread; do
  clang++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=$S -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
    "$ROOT/tests/gnmdriver/expansions_unit.cpp" -o "$T/expansions_unit"
  mkdir "$T/$S"
  "$T/expansions_unit" "$T/$S"
done
