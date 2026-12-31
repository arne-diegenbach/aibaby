#!/usr/bin/env bash
# §116 step 2's run (ROADMAP "§116 STEP 2 REGISTERED", ship track): does the row step raise the
# lesson against n115, on measurement seeds?
#
#   tools/s116benefit.sh <binary> <ticks> <stderr-file>
#
# Order, and any FAIL stops before the runner:
#   2.  G-GENOME (its md5 half): dna/default.toml is n115, md5 6a4de3e572a11ec20772b8a9653cca10.
#   1.  HASH     `determinism` on dna/default.toml (n115) and on results/ship-n115-before.toml:
#                dac41f5a48733e52 and ad96f882becbee92, A = B, G1 PASS.
#   then `--experiment s116benefit` on dna/default.toml (stops 2-12 inside it). Below 3,400,000
#   ticks it is a smoke (--allow-short; the host then exits 1 by design, and nothing it prints is
#   read or quoted).
set -u
bin=${1:?usage: tools/s116benefit.sh <binary> <ticks> <stderr-file>}
ticks=${2:?ticks}
errfile=${3:?stderr file for s116benefit}
cd "$(dirname "$0")/.." || exit 2
full=3400000
fail() {
  echo "STOP: $*"
  echo "-> VOID: a stop failed; no dL is printed or read."
  exit 1
}

echo "§116 step 2 run (tools/s116benefit.sh), $(date)"
echo "binary $bin md5 $(md5sum < "$bin" | cut -c1-32); HEAD $(git rev-parse --short HEAD)," \
  "working tree: $(git status --short core host | wc -l) changed source file(s)"
md5sum dna/default.toml results/ship-n115-before.toml results/n116-rowstep.toml
[[ $(md5sum < dna/default.toml | cut -c1-32) == 6a4de3e572a11ec20772b8a9653cca10 ]] ||
  fail "2. G-GENOME: dna/default.toml is not n115"
echo "  2. G-GENOME md5: dna/default.toml is n115: ok"

# ---- 1. HASH ----
echo
echo "  1. HASH"
while read -r g want; do
  out=$("$bin" --dna "$g" --experiment determinism 2>&1)
  rc=$?
  echo "$out" | sed 's/^/    | /'
  a=$(echo "$out" | grep -E '^\s*final hash A\s+' | awk '{print $NF}')
  b=$(echo "$out" | grep -E '^\s*final hash B\s+' | awk '{print $NF}')
  n=$(echo "$out" | grep -c 'G1 PASS')
  if [[ $rc == 0 && $a == "$want" && $b == "$want" && $n == 1 ]]; then
    echo "  1. HASH $g: A $a = B $b = $want, G1 PASS (exit $rc): ok"
  else
    fail "1. HASH $g: A '$a' B '$b' want $want, G1 PASS lines $n, exit $rc"
  fi
done <<'EOF'
dna/default.toml dac41f5a48733e52
results/ship-n115-before.toml ad96f882becbee92
EOF

# ---- 2-12. the runner ----
echo
short=()
[[ $ticks -lt $full ]] && short=(--allow-short)
"$bin" --dna dna/default.toml --experiment s116benefit --ticks "$ticks" "${short[@]}" 2> "$errfile"
rc=$?
echo "s116benefit exit $rc"
if [[ $ticks -lt $full ]]; then
  echo "(a smoke: --allow-short exits 1 by design; nothing it prints is read or quoted)"
  exit 0
fi
[[ $rc == 0 ]] || fail "2-12. s116benefit exit $rc"
echo "§116 step 2 run: the runner returned"
