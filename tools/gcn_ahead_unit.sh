#!/bin/bash
# Host test of the read-ahead of cached shader translations and of the guest threads' scheduling classes
# (tests/gnmdriver/gcn_ahead_unit.cpp). No GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
R="$ROOT/pkg/runtime"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
for S in address,undefined thread; do
  clang++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=$S -I"$R/modules/libSceGnmDriver" \
    -I"$R/kernel/threading" "$ROOT/tests/gnmdriver/gcn_ahead_unit.cpp" -o "$T/gcn_ahead_unit"
  "$T/gcn_ahead_unit"
done
