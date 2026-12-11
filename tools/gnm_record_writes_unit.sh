#!/bin/bash
# Host test of the GNM driver's check of indirect records without the encoder thread
# (ps4_gnm_record_writes.h); the cases of
# pkg/hosttest/gnm_record_writes_test.go, without Go. No window, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/pkg/hosttest/testdata/gnm_record_writes/main.cpp" -o "$T/unit"
for c in life noted-before-push randomized threads known fills fill-check page-filter gaps; do "$T/unit" "$c"; done
