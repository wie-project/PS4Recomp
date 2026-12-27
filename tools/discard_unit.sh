#!/bin/bash
# Host test of PS4_GUEST_DISCARD (tests/gnmdriver/discard_unit.c): word rule + page drop mechanism. Pure host, no GPU.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
clang -O1 -g -Wall -Wextra -Werror -include sys/mman.h -include string.h -I"$ROOT/pkg/runtime/core" "$ROOT/tests/gnmdriver/discard_unit.c" -o "$T/u"
"$T/u"
