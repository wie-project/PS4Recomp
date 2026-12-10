#!/bin/bash
# Host test of the CP's waits for the encoder thread (tests/gnmdriver/encoder_sync_unit.cpp against
# pkg/runtime/modules/libSceGnmDriver/ps4_gnm_completion_fence.h). Pure logic and threads: no Metal, no GPU.
# "tsan" as the first argument: under ThreadSanitizer.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
SAN=""; [ "${1:-}" = tsan ] && SAN="-fsanitize=thread"
clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror $SAN -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/tests/gnmdriver/encoder_sync_unit.cpp" -o "$T/encoder_sync_unit" -lpthread
"$T/encoder_sync_unit"
