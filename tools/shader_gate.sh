#!/bin/bash
# Did play compile anything? Reads a run's log (its stderr): the last "[gnm-gate]" line, and what was compiled live.
#   shader_gate.sh <log> [live compiles allowed, default 0]      exit 0 PASS, 1 FAIL, 2 the log has no result
set -u
LOG=${1:?log}; MAX=${2:-0}
[ -r "$LOG" ] || { echo "shader_gate: cannot read $LOG"; exit 2; }
L=$(LC_ALL=C grep -a '^\[gnm-gate\] ' "$LOG" | tail -1)
live=$(printf '%s\n' "$L" | sed -nE 's/^\[gnm-gate\] live=([0-9]+) .*/\1/p')
[ -n "$live" ] || { echo "shader_gate: NO RESULT (no [gnm-gate] line: the run ended before its statistics)"; exit 2; }
[ "$live" -le "$MAX" ] && v=PASS || v=FAIL
echo "shader_gate: $v ${L#\[gnm-gate\] }" | sed "s/ verdict=[A-Z]*$/ allowed=$MAX/"
[ $v = PASS ] && exit 0
LC_ALL=C grep -a '^\[gnm-live-key\] ' "$LOG" | sed -E 's/^\[gnm-live-key\] //; s/ [0-9a-f]{16}//g' | sort | uniq -c | sort -rn | head -20
exit 1
