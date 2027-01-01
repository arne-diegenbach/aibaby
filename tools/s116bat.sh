#!/usr/bin/env bash
# §116 step 4's run (ROADMAP "§116 STEP 4 REGISTERED", c889634, ship track): Stage 1 on the
# row-step candidate, read by s113_read on the STEP line (against n115) and the TOTAL line
# (against the pre-ship genome, the owner's gate).
#
#   tools/s116bat.sh <binary> <ticks> <stderr-file>
#
# Order, and any FAIL stops before the runner:
#   md5s     every file the run reads: n115, the candidate, the pre-ship genome, and the two
#            borrowed files (the registration's G-GENOME and G-PARSE md5 halves).
#   0. HASH  `determinism` on dna/default.toml (n115) and on results/ship-n115-before.toml:
#            dac41f5a48733e52 and ad96f882becbee92, A = B, G1 PASS.
#   then `--experiment s116bat` on dna/default.toml (stops 1-7 and the reading inside it). Below
#   3,400,000 ticks it is a smoke (--allow-short; the host then exits 1 by design, and nothing it
#   prints is read or quoted).
set -u
bin=${1:?usage: tools/s116bat.sh <binary> <ticks> <stderr-file>}
ticks=${2:?ticks}
errfile=${3:?stderr file for s116bat}
cd "$(dirname "$0")/.." || exit 2
export LC_ALL=C
full=3400000
fail() {
  echo "STOP: $*"
  echo "-> VOID: a stop failed; nothing is read."
  exit 1
}

echo "§116 step 4 run (tools/s116bat.sh), $(date)"
echo "binary $bin md5 $(md5sum < "$bin" | cut -c1-32); HEAD $(git rev-parse --short HEAD)," \
  "working tree: $(git status --short core host | wc -l) changed source file(s)"
while read -r f want; do
  got=$(md5sum < "$f" | cut -c1-32)
  [[ $got == "$want" ]] || fail "md5 $f is $got, want $want"
  echo "  md5 $f $got: ok"
done <<'EOF'
dna/default.toml 6a4de3e572a11ec20772b8a9653cca10
results/n116-rowstep.toml ede9c5106d37dccfd6358797faa5ff62
results/ship-n115-before.toml fb419735526b1fe189be8264a63f5d95
results/s115-bat.err a2b6afc3cc0d3fb6bb16a96281d40ea2
results/n113-stage1.log d465d2a3081ae5046eb54f7dba5029d9
EOF

# ---- 0. HASH ----
echo
echo "  0. HASH"
while read -r g want; do
  out=$("$bin" --dna "$g" --experiment determinism 2>&1)
  rc=$?
  echo "$out" | sed 's/^/    | /'
  a=$(echo "$out" | grep -E '^\s*final hash A\s+' | awk '{print $NF}')
  b=$(echo "$out" | grep -E '^\s*final hash B\s+' | awk '{print $NF}')
  n=$(echo "$out" | grep -c 'G1 PASS')
  if [[ $rc == 0 && $a == "$want" && $b == "$want" && $n == 1 ]]; then
    echo "  0. HASH $g: A $a = B $b = $want, G1 PASS (exit $rc): ok"
  else
    fail "0. HASH $g: A '$a' B '$b' want $want, G1 PASS lines $n, exit $rc"
  fi
done <<'EOF'
dna/default.toml dac41f5a48733e52
results/ship-n115-before.toml ad96f882becbee92
EOF

# ---- 1-7 and the reading: the runner ----
echo
short=()
[[ $ticks -lt $full ]] && short=(--allow-short)
"$bin" --dna dna/default.toml --experiment s116bat --ticks "$ticks" "${short[@]}" 2> "$errfile"
rc=$?
echo "s116bat exit $rc"
if [[ $ticks -lt $full ]]; then
  echo "(a smoke: --allow-short exits 1 by design; nothing it prints is read or quoted)"
  exit 0
fi
[[ $rc == 0 ]] || fail "1-7. s116bat exit $rc"
echo "§116 step 4 run: the runner returned"
