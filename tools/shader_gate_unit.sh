#!/bin/bash
# Tests of tools/shader_gate.sh.
set -u
G="$(cd "$(dirname "$0")" && pwd)/shader_gate.sh"; T=$(mktemp -d); n=0; bad=0
check(){ # <what> <expected exit> <expected text> <args...>; the log is $T/log
  local what=$1 rc=$2 text=$3; shift 3; local out; out=$(bash "$G" "$@" 2>&1); local got=$?
  n=$((n+1)); { [ $got = "$rc" ] && printf '%s' "$out" | grep -q -- "$text"; } || { echo "FAIL: $what: exit $got, $out"; bad=1; }
}
P='[gnm-gate] live=0 live_libs=0 live_render=0 live_compute=0 ready_libs=9 skipped_draws=0 compile_ms_in_frames=1 pso_waits=0 pso_waits_met=0 verdict=PASS'
F='[gnm-gate] live=3 live_libs=1 live_render=2 live_compute=0 ready_libs=9 skipped_draws=4 compile_ms_in_frames=50 pso_waits=1 pso_waits_met=1 verdict=FAIL'
printf '%s\n' "x" "$P" > $T/log;                    check "nothing compiled" 0 "PASS live=0" $T/log
printf '%s\n' "$P" "$F" "y" > $T/log;               check "the last line counts" 1 "FAIL live=3" $T/log
printf '%s\n' "$F" > $T/log;                        check "three allowed" 0 "allowed=3" $T/log 3
                                                    check "two allowed" 1 "FAIL" $T/log 2
printf '%s\n' "$F" "$P" > $T/log;                   check "the last line counts here too" 0 "PASS" $T/log
printf '%s\n' "nothing" > $T/log;                   check "no line" 2 "NO RESULT" $T/log
printf '%s\n' "z $P" > $T/log;                      check "a line that only quotes one" 2 "NO RESULT" $T/log
: > $T/log;                                         check "an empty log" 2 "NO RESULT" $T/log
                                                    check "no log" 2 "cannot read" $T/none
printf '[gnm-live-key] library 0123456789abcdef: new program\n[gnm-live-key] library fedcba9876543210: new program\n%s\n' "$F" > $T/log
                                                    check "what was compiled, counted" 1 "2 library: new program" $T/log
printf '\xff\xfe binary\n%s\n' "$P" > $T/log;       check "bytes that are no text" 0 "PASS" $T/log
echo "shader_gate_unit: $n checks$([ $bad = 0 ] && echo ': passed' || echo ': FAILED')"; exit $bad
