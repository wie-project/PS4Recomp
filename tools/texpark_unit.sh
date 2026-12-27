#!/bin/bash
# Host test of PS4_GNM_TEX_VOLATILE (tests/gnmdriver/texpark_unit.mm): word + parked list; --metal also the Metal
# purgeable behaviour the texture cache relies on (needs a GPU; nothing is drawn).
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
D="$ROOT/pkg/runtime/modules/libSceGnmDriver"
clang++ -std=c++20 -fobjc-arc -O1 -g -Wall -Wextra -Werror -I"$D" "$ROOT/tests/gnmdriver/texpark_unit.mm" -framework Metal -framework Foundation -o "$T/u"
"$T/u" "$@"
