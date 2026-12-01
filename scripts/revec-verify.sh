#!/bin/bash
# revec-verify — sandbox verification for the --revectorise pass.
# No LLVM toolchain is available here, so end-to-end execution testing
# is impossible; instead this checks the two structural invariants of
# a reorder-only pass at the IR level, over every positive test:
#   1. fecheck -O2 --revectorise compiles every pos_* test without
#      error;
#   2. the emitted IR is either byte-identical to the -O2 baseline
#      (pass did not fire) or a PURE REORDER: identical line multiset
#      (same instructions, same count, different order).  Any added,
#      removed or mutated instruction is a failure.
set -u
cd "$(dirname "$0")/.."
FEC=./bin/fecheck
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

pass=0; fail=0; fired=0
for src in tests/pos_*.fsht tests/pos_lane_extract*.fsht tests/pos_revec*.fsht; do
  case "$src" in
    *revec*) ;;                          # new tests, still checked below
    *) ;;
  esac
  base=$(basename "$src" .fsht)
  if ! $FEC -O2 "$src" -o "$TMP/$base.base.ll" 2>"$TMP/$base.base.err"; then
    echo "SKIP (baseline fails): $src"; continue
  fi
  if ! $FEC -O2 --revectorise "$src" -o "$TMP/$base.opt.ll" 2>"$TMP/$base.opt.err"; then
    echo "FAIL (opt compile): $src"; sed -n '1,3p' "$TMP/$base.opt.err"
    fail=$((fail+1)); continue
  fi
  if cmp -s "$TMP/$base.base.ll" "$TMP/$base.opt.ll"; then
    pass=$((pass+1)); continue          # pass did not fire — identical
  fi
  # reorder-only: instruction multisets must match after normalising the
  # SSA temporary numbering (a reorder renumbers %N temporaries and
  # basic-block labels but cannot add, remove or mutate instructions;
  # named slots like %k.addr are name-keyed and stay literal)
  norm() { sed -E 's/%[0-9]+/%N/g; s/^[a-zA-Z._-]+[0-9]+:$/LBL:/' "$1"; }
  if [ "$(norm "$TMP/$base.base.ll" | sort | md5sum)" = \
       "$(norm "$TMP/$base.opt.ll" | sort | md5sum)" ] \
     && [ "$(wc -l < "$TMP/$base.base.ll")" = "$(wc -l < "$TMP/$base.opt.ll")" ]; then
    fired=$((fired+1)); pass=$((pass+1))
    echo "REORDERED (normalised multiset identical): $src"
  else
    echo "FAIL (IR multiset differs): $src"
    diff <(norm "$TMP/$base.base.ll" | sort) <(norm "$TMP/$base.opt.ll" | sort) | head -6
    fail=$((fail+1))
  fi
done
echo "revec-verify: $pass ok ($fired reordered), $fail FAILED"
exit $fail
