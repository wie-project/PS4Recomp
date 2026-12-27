#!/bin/bash
# The shader caches end to end: synthetic scenes through the real driver, a process a scene as sessions of a game; what
# one session compiled, recorded or left unfinished, the next must not compile. No window, no game content.
#   RIG=<dir with rig.h, cases.mm, Makefile (tests/gnmdriver/gpu)> tools/gnm_cache_unit.sh [--root CHECKOUT]
# Skips (exit 0) without the rig, the translator's library or a Metal device, and while a game runs.
set -u
HERE="$(cd "$(dirname "$0")/.." && pwd)"; ROOT="$HERE"
[ "${1:-}" = --root ] && ROOT="$(cd "$2" && pwd)"
RIG=${RIG:-$HERE/tests/gnmdriver/gpu}; PLAY=${PLAY:-$HERE/tests/gnm_metal_test/cache_play.mm}; REC=${REC:-$HERE/tools/gnm_record/main.cpp}
skip(){ echo "gnm_cache_unit: SKIP ($*)"; exit 0; }
[ -f "$RIG/rig.h" ] || skip "no test rig $RIG"
G=$ROOT/3rdparty/gcn-recompiler; D=$ROOT/pkg/runtime/modules/libSceGnmDriver
[ -f "$G/libgcn_recompiler.a" ] || skip "no translator library: scripts/build.sh makes it"
{ pgrep -x ps4_app; } >/dev/null && skip "a game is running"
OUT=${OUT:-${TMPDIR:-/tmp}/gnm-cache-unit}; mkdir -p "$OUT"
make -s -j"${JOBS:-2}" -C "$RIG" ROOT="$ROOT" OUT="$OUT" "$OUT/gnm_gpu_unit" > "$OUT/build.log" 2>&1 || { tail -20 "$OUT/build.log"; echo "gnm_cache_unit: FAIL (did not build)"; exit 1; }
F="-framework Metal -framework Foundation -framework Cocoa -framework QuartzCore -framework ImageIO -framework MetalFX -framework CoreVideo"
AUTO=$OUT/auto_stubs.o; [ -f "$AUTO" ] || AUTO= # the rig's stubs for what a newer driver calls
clang++ -fobjc-arc -std=c++20 -O1 -w -I"$RIG" -I"$D" -I"$G/include" "$PLAY" "$OUT"/drv/*.o "$OUT"/rig.mm.o "$OUT"/stubs.mm.o "$OUT"/cases.mm.o $AUTO \
  "$G/libgcn_recompiler.a" "$ROOT/3rdparty/spirv-cross/libspirv-cross.a" $F -lz -Wl,-dead_strip -o "$OUT/cache_play" 2> "$OUT/link.log" || { grep -E "error|ndefined" -A3 "$OUT/link.log" | head -20; echo "gnm_cache_unit: FAIL (did not link)"; exit 1; }
clang++ -std=c++17 -O1 -I"$D" -I"$G/include" "$REC" "$D/ps4_gnm_guest_record.cpp" -o "$OUT/gnm-record" || exit 1

A="draw_rect dispatch_fill primitives order_compute_draw table_gpu_written depth_test depth_sampled target_sampled"
B="order_draw_compute user_data_only dispatch_indirect depth_equal image_store mrt2 indirect_triangles indirect_per_vertex pending_compile"
T=$(mktemp -d "$OUT/run.XXXXXX"); n=0; bad=0
play(){ # <cache dir> <quit|kill|now> <times> <scenes...>: every scene; its gate lines in $T/gates, logs in $T/log
  local dir=$1 how=$2 times=$3; shift 3; mkdir -p "$dir"; : > $T/gates
  for s in "$@"; do HOME="$T" PS4RECOMP_CACHE_DIR="$dir" PS4_TEST_HOOKS=1 "$OUT/cache_play" "$how" "$s" "$times" >> $T/gates 2>> $T/log; done 2>/dev/null
}
sum(){ sed -nE "s/.* $1=([0-9]+) .*/\1/p" $T/gates | awk '{s+=$1} END {print s+0}'; }
scenes(){ grep -c gnm-gate $T/gates; }
# every scene ran to its end (a process that died has no gate line) and nothing was compiled
nothing(){ local got=$(scenes) live=$(sum live); n=$((n+1))
  if [ "$got" = "$2" ] && [ "$live" = 0 ]; then echo "ok    $1"; else echo "FAIL  $1: $live compiled, $got of $2 scenes ran"; bad=1; grep -v "live=0 " $T/gates | head -5; fi; }
check(){ n=$((n+1)); if [ "$2" "$3" "$4" ]; then echo "ok    $1 ($2 $3 $4)"; else echo "FAIL  $1: $2 $3 $4"; bad=1; grep -v "live=0 " $T/gates | head -5; fi; }
rec(){ echo "$1/default/guest.rec"; }
only_record(){ mkdir -p "$2/default" && cp "$(rec $1)" "$(rec $2)"; } # a cache of which nothing is left but the record
NA=$(echo $A | wc -w | tr -d ' '); NB=$(echo $B | wc -w | tr -d ' '); N=$((NA+NB))

play $T/c1 quit 3 $A $B;            check "every scene ran" $(scenes) -eq $N
                                    check "a cold cache compiles" $(sum live) -gt 20; cold=$(sum live)
play $T/c1 quit 3 $A $B;            nothing "the next session compiles nothing" $N
                                    check "and finds its libraries ready" $(sum ready_libs) -gt 20
export PS4_GNM_GUEST_ABI=other;     : > $T/log
play $T/c1 quit 3 $A $B;            nothing "another build compiles nothing" $N
                                    check "having translated the record again" $(grep -c 'recorded shaders translated by this build (0 failed)' $T/log) -ge 1
                                    check "once" $(grep -c 'recorded shaders translated by this build' $T/log) -le 2
unset PS4_GNM_GUEST_ABI
# a build that writes most texts differently: what its first start prepared, the next must find, also past the archive's
# file limit, and though nothing of it was drawn yet (the list of what play drew is put back as it was)
export PS4_GNM_MATH=relaxed
L=$T/c1/default/msl/pipelines.rec; cp "$L" $T/played.rec
: > $T/log; PS4_GNM_PSO_ARCHIVE_MAX_FILES=999 play $T/c1 quit 1 draw_rect
                                    check "texts that changed: their pipelines are prepared" $(grep -cE 'prepared before play: [0-9]+ pipelines' $T/log) -ge 1
cp $T/played.rec "$L"
: > $T/log; PS4_GNM_PSO_ARCHIVE_MAX_FILES=1 play $T/c1 quit 1 draw_rect
                                    check "the archive is over its file limit then" $(grep -c 'oldest files' $T/log) -ge 1
                                    check "and the prepared pipelines are kept" $(grep -cE 'prepared before play: [0-9]+ pipelines' $T/log) -eq 0
unset PS4_GNM_MATH
only_record $T/c1 $T/c2
play $T/c2 quit 3 $A $B;            nothing "with nothing left but the record, play compiles nothing" $N
                                    check "and draws the same things" $(sum ready_libs) -gt 20
play $T/c3 kill 3 $A $B
play $T/c3 quit 3 $A $B;            nothing "sessions that were killed: play compiles nothing" $N
play $T/c4 now 1 $A $B
play $T/c4 quit 3 $A $B;            check "killed within the first frame: less is compiled than cold" $(sum live) -lt $cold
                                    check "and every scene runs" $(scenes) -eq $N
play $T/c4 quit 3 $A $B;            nothing "and then nothing" $N
play $T/a quit 3 $A; play $T/b quit 3 $B
mkdir -p $T/m/default; "$OUT/gnm-record" merge $(rec $T/m) $(rec $T/a) $(rec $T/b) > $T/merge.txt || bad=1
play $T/m quit 3 $A $B;             nothing "two homes merged: play compiles nothing in either's scenes" $N
# a damaged record and damaged libraries cost what they held, no more
only_record $T/c1 $T/d; printf 'damage' | dd of="$(rec $T/d)" bs=1 seek=5000 conv=notrunc 2>/dev/null
play $T/d quit 3 $A $B;             check "a damaged record: less is compiled than cold" $(sum live) -lt $cold
                                    check "and every scene runs" $(scenes) -eq $N
play $T/d quit 3 $A $B;             nothing "and it mends itself" $N
for f in $(ls $T/c3/default/mlib/*/*.mlib | head -3); do printf 'x' | dd of=$f bs=1 seek=200 conv=notrunc 2>/dev/null; done
play $T/c3 quit 3 $A $B;            check "three damaged libraries: the scenes run" $(scenes) -eq $N
play $T/c3 quit 3 $A $B;            nothing "and mend themselves" $N
# two processes on one cache at once
( HOME=$T PS4RECOMP_CACHE_DIR=$T/e PS4_TEST_HOOKS=1 "$OUT/cache_play" quit draw_rect 3; ) > /dev/null 2>&1 & 
play $T/e quit 3 $A; wait
play $T/e quit 3 $A;                nothing "two processes on one cache: play compiles nothing after" $NA
                                    check "the record is whole" "$("$OUT/gnm-record" stat $(rec $T/e) | sed -nE 's/.*damaged_bytes=([0-9]+)/\1/p')" -eq 0
PS4_GNM_NO_GUEST_RECORD=1 play $T/f quit 3 $A; check "PS4_GNM_NO_GUEST_RECORD=1 records nothing" $(ls $T/f/default/guest.rec 2>/dev/null | wc -l) -eq 0
"$OUT/gnm-record" stat $(rec $T/c1)
echo "gnm_cache_unit: $n checks$([ $bad = 0 ] && echo ': passed' || echo ': FAILED')"; exit $bad
