#!/bin/bash
# Host test of PS4_GNM_TEX_MIP_SKIP (tests/gnmdriver/mipskip_unit.cpp against
# pkg/runtime/modules/libSceGnmDriver/ps4_gnm_mipskip.h). Pure logic: no Metal, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$ROOT/tests/gnmdriver/mipskip_unit.cpp" -o "$T/mipskip_unit"
"$T/mipskip_unit"
