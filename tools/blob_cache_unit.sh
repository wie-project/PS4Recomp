#!/bin/bash
# Host test of the compressed copies of cache files (tests/gnmdriver/blob_cache_unit.cpp). No GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
G="$ROOT/pkg/runtime/modules/libSceGnmDriver"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
for S in address,undefined thread; do
  clang++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=$S -I"$G" "$ROOT/tests/gnmdriver/blob_cache_unit.cpp" \
    -lz -o "$T/blob_cache_unit"
  "$T/blob_cache_unit"
done
