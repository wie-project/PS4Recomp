#!/bin/bash
# Host test of PS4_LOW_MEMORY (low-memory preset) and PS4_GNM_MEMPRESSURE (pressure hold): tests/gnmdriver/lowmem_unit.c
# against pkg/runtime/modules/libSceGnmDriver/ps4_gnm_membudget.c. Pure logic: no Metal, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
D="$ROOT/pkg/runtime/modules/libSceGnmDriver"
clang -std=c11 -O1 -g -Wall -Wextra -Werror -I"$D" "$ROOT/tests/gnmdriver/lowmem_unit.c" "$D/ps4_gnm_membudget.c" -o "$T/lowmem_unit"
"$T/lowmem_unit"
