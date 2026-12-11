#!/bin/bash
# Host test of the GNM driver's known fills through the recompiler's own pointer walk (gcn-recompiler's
# tests/known_reads.cpp). No window, no GPU. GCN_LIB: the built recompiler; SPIRV_LIB: libspirv-cross.a.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
G="$ROOT/3rdparty/gcn-recompiler"
: "${GCN_LIB:=$G/build/libgcn_recompiler.a}" "${SPIRV_LIB:=$ROOT/3rdparty/spirv-cross/libspirv-cross.a}"
for f in "$GCN_LIB" "$SPIRV_LIB"; do [ -f "$f" ] || { echo "FAIL: no library $f (set GCN_LIB, SPIRV_LIB)"; exit 2; }; done
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang++ -std=c++23 -O1 -DFMT_USE_NONTYPE_TEMPLATE_ARGS=0 -I"$G/src" -I"$G/include" -I"$G/externals/fmt/include" \
  -I"$G/externals/magic_enum/include" -I"$G/externals/boost" -I"$G/externals/sirit/include" \
  -I"$G/externals/sirit/externals/SPIRV-Headers/include" -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" \
  "$G/tests/known_reads.cpp" "$GCN_LIB" "$SPIRV_LIB" -o "$T/unit"
"$T/unit"
