#!/bin/bash
# Host tests of the notice of shader compiles: when it shows what (tests/videoout/compile_notice_unit.c, fake clock), the
# renderer's counters (compile_status_unit.cpp) and how it is drawn (compile_notice_render.m, into an image). No window, no GPU.
# usage: compile_notice_unit.sh [directory for the images]
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
F=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -I"$ROOT/pkg/runtime/modules/libSceVideoOut")
clang "${F[@]}" "$ROOT/tests/videoout/compile_notice_unit.c" -o "$T/compile_notice_unit"
"$T/compile_notice_unit"
clang++ "${F[@]}" -std=c++17 -I"$ROOT/pkg/runtime/modules/libSceGnmDriver" "$ROOT/tests/videoout/compile_status_unit.cpp" \
  -o "$T/compile_status_unit"
"$T/compile_status_unit"
clang "${F[@]}" -fobjc-arc -framework Cocoa -framework QuartzCore -framework ImageIO \
  "$ROOT/tests/videoout/compile_notice_render.m" -o "$T/compile_notice_render"
"$T/compile_notice_render" "$@"
