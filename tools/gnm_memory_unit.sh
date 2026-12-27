#!/bin/bash
# Host test of what keeps the GNM renderer's memory down (tests/gnmdriver/memory_unit.mm). Pure logic, and with the
# argument --metal also real Metal archives in a scratch directory (needs a GPU; nothing is drawn).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
D="$ROOT/pkg/runtime/modules/libSceGnmDriver"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -O1 -g -Wall -Wextra -Werror -c "$D/ps4_gnm_membudget.c" -o "$T/membudget.o"
clang++ -std=c++20 -fobjc-arc -O1 -g -Wall -include sys/mman.h -I"$D" -I"$ROOT/pkg/runtime/core" "$ROOT/tests/gnmdriver/memory_unit.mm" \
  "$D/ps4_gnm_pipeline_archive.mm" "$D/ps4_gnm_library_store.mm" "$T/membudget.o" -framework Metal -framework Foundation \
  -o "$T/memory_unit"
clang -O1 -g -Wall -I"$ROOT/pkg/runtime/core" "$ROOT/tests/gnmdriver/vm_release_unit.c" -o "$T/vm_release_unit"
"$T/vm_release_unit"
mkdir "$T/archive"
if [ "${1:-}" = --metal ]; then "$T/memory_unit" "$T/archive"; else "$T/memory_unit"; fi
