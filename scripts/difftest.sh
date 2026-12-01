#!/usr/bin/env bash
# Differential optimisation testing (optimisation-audit §10.2).
#
# For every positive test program: compile and run the SAME program under
# several optimisation configurations and compare the FULL observable
# stdout — not a checksum.  Any disagreement is a miscompile.
#
#   baseline      -O0                                   (no source passes)
#   default       -O2                                   (fusion/unroll/lane + constfold)
#   noloopts      -O2 --no-loop-opts                    (differential hatch)
#   o3            -O3                                   (full pipeline)
#   phaseD        -O2 --licm --partial-unroll --peel --interchange --tile \
#                     --distribute --unroll-and-jam     (all new transforms)
#   memstage      -O2 --mem-stage --batch-ops --vector-plan \
#                     --smt-interleave                   (mem & vec stage)
#   laneextract   -O2 --lane-extract                     (cross-lane value
#                     hoisting — uniform work computed once per loop)
#   revec         -O2 --revectorise                       (post-reduction
#                     SLP re-alignment of the scalar residue)
#
# usage: scripts/difftest.sh [test files...]   (default: tests/pos_*.fsht)
set -u
cd "$(dirname "$0")/.."
PEN=bin/penstock
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0; skip=0

if [ ! -x "$PEN" ]; then echo "difftest: $PEN not built" >&2; exit 1; fi

files=("$@")
if [ ${#files[@]} -eq 0 ]; then files=(tests/pos_*.fsht); fi

run_cfg() {  # name, flags...
  local name=$1; shift
  if ! $PEN "$@" "$src" -o "$TMP/$name" 2>"$TMP/$name.err"; then
    echo "COMPILE-FAIL($name)"; return
  fi
  "$TMP/$name" 2>/dev/null
}

for src in "${files[@]}"; do
  base=$(basename "$src" .fsht)
  a=$(run_cfg base -O0)
  [ "$a" = "COMPILE-FAIL(-O0)" ] && { skip=$((skip+1)); continue; }
  b=$(run_cfg def -O2)
  c=$(run_cfg noloopts -O2 --no-loop-opts)
  d=$(run_cfg o3 -O3)
  e=$(run_cfg phaseD -O2 --licm --partial-unroll --peel --interchange \
        --tile --distribute --unroll-and-jam)
  f=$(run_cfg memstage -O2 --mem-stage --batch-ops --vector-plan \
        --smt-interleave)
  g=$(run_cfg laneext -O2 --lane-extract)
  h=$(run_cfg revec -O2 --revectorise)
  if [ "$a" = "$b" ] && [ "$a" = "$c" ] && [ "$a" = "$d" ] && [ "$a" = "$e" ] \
     && [ "$a" = "$f" ] && [ "$a" = "$g" ] && [ "$a" = "$h" ]; then
    pass=$((pass+1))
  else
    fail=$((fail+1))
    echo "  DIFF  $base"
    echo "    -O0        : $(echo "$a" | head -2 | tr '\n' ' ')"
    echo "    -O2        : $(echo "$b" | head -2 | tr '\n' ' ')"
    echo "    -O2-noopt  : $(echo "$c" | head -2 | tr '\n' ' ')"
    echo "    -O3        : $(echo "$d" | head -2 | tr '\n' ' ')"
    echo "    -O2-phaseD : $(echo "$e" | head -2 | tr '\n' ' ')"
    echo "    -O2-memstage: $(echo "$f" | head -2 | tr '\n' ' ')"
    echo "    -O2-laneext: $(echo "$g" | head -2 | tr '\n' ' ')"
    echo "    -O2-revec  : $(echo "$h" | head -2 | tr '\n' ' ')"
  fi
done
echo "difftest: passed $pass, differed $fail, skipped $skip"
[ $fail -eq 0 ]
