#!/usr/bin/env bash
# PROBE 48, the caregiver echo (ROADMAP "PROBE 48 DRAFT", f45cc5b; exploration track). PROBE,
# exploratory, not a result.
#
#   tools/probe48.sh <binary> <ticks> <stderr-file>
#
# Order, and any FAIL stops before the runner:
#   md5s     the two genomes the run reads: n115 (dna/default.toml) and the test genome
#            (results/probe48-hebb.toml = n115 + hebb 0.05 on both auditory->vocal tracts), and
#            the diff between them is exactly those two lines.
#   0. HASH  `determinism` on dna/default.toml (n115) and on results/ship-n115-before.toml:
#            dac41f5a48733e52 and ad96f882becbee92, A = B, G1 PASS (the probe rules' pins).
#   then `--experiment probe48echo` on dna/default.toml. Below 3,400,000 ticks it is a smoke
#   (--allow-short; the host then exits 1 by design, and nothing it prints is read or quoted).
set -u
bin=${1:?usage: tools/probe48.sh <binary> <ticks> <stderr-file>}
ticks=${2:?ticks}
errfile=${3:?stderr file for probe48echo}
cd "$(dirname "$0")/.." || exit 2
export LC_ALL=C
full=3400000
fail() {
  echo "STOP: $*"
  echo "-> nothing runs; PROBE 48 did not start."
  exit 1
}

echo "PROBE 48 run (tools/probe48.sh), $(date)"
echo "binary $bin md5 $(md5sum < "$bin" | cut -c1-32); HEAD $(git rev-parse --short HEAD)," \
  "working tree: $(git status --short core host | wc -l) changed source file(s)"
while read -r f want; do
  got=$(md5sum < "$f" | cut -c1-32)
  [[ $got == "$want" ]] || fail "md5 $f is $got, want $want"
  echo "  md5 $f $got: ok"
done <<'EOF'
dna/default.toml 6a4de3e572a11ec20772b8a9653cca10
results/probe48-hebb.toml 6701334fa434ff5a691024567ede7e3c
results/ship-n115-before.toml fb419735526b1fe189be8264a63f5d95
EOF
d=$(diff dna/default.toml results/probe48-hebb.toml | grep -c '^[<>]')
l=$(diff dna/default.toml results/probe48-hebb.toml | grep -cE '^(2717|2973)c(2717|2973)$')
h=$(diff dna/default.toml results/probe48-hebb.toml | grep -c '^> hebb = 0.05 ')
[[ $d == 4 && $l == 2 && $h == 2 ]] || fail "the test genome's diff from n115: $d changed line(s), $l at 2717/2973, $h hebb 0.05"
echo "  diff n115 -> test genome: lines 2717 and 2973 only, each hebb 0.0 -> 0.05: ok"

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

# ---- the runner ----
echo
short=()
[[ $ticks -lt $full ]] && short=(--allow-short)
"$bin" --dna dna/default.toml --experiment probe48echo --ticks "$ticks" "${short[@]}" 2> "$errfile"
rc=$?
echo "probe48echo exit $rc"
if [[ $ticks -lt $full ]]; then
  echo "(a smoke: --allow-short exits 1 by design; nothing it prints is read or quoted)"
  exit 0
fi
[[ $rc == 0 ]] || fail "probe48echo exit $rc"
echo "PROBE 48 run: the runner returned"
