#!/usr/bin/env bash
# PROBE 49, the self-copy test (ROADMAP "PROBE 49 DRAFT", aa616ea; exploration track). PROBE,
# exploratory, not a result.
#
#   tools/probe49.sh <binary> <ticks> <stderr-file>
#
# Order, and any FAIL stops before the runner:
#   md5s     dna/default.toml (n115, the only genome the run reads) and
#            results/ship-n115-before.toml (the second HASH pin).
#   1. HASH  `determinism` on dna/default.toml (n115) and on results/ship-n115-before.toml:
#            dac41f5a48733e52 and ad96f882becbee92, A = B, G1 PASS (the probe rules' pins).
#   then `--experiment probe49self` on dna/default.toml, whose stops are numbered 2-9. Below
#   560,000 ticks it is a smoke (--allow-short; the host then exits 1 by design, and nothing it
#   prints is read or quoted).
set -u
bin=${1:?usage: tools/probe49.sh <binary> <ticks> <stderr-file>}
ticks=${2:?ticks}
errfile=${3:?stderr file for probe49self}
cd "$(dirname "$0")/.." || exit 2
export LC_ALL=C
full=560000
fail() {
  echo "STOP: $*"
  echo "-> nothing runs; PROBE 49 did not start."
  exit 1
}

echo "PROBE 49 run (tools/probe49.sh), $(date)"
echo "binary $bin md5 $(md5sum < "$bin" | cut -c1-32); HEAD $(git rev-parse --short HEAD)," \
  "working tree: $(git status --short core host | wc -l) changed source file(s)"
while read -r f want; do
  got=$(md5sum < "$f" | cut -c1-32)
  [[ $got == "$want" ]] || fail "md5 $f is $got, want $want"
  echo "  md5 $f $got: ok"
done <<'EOM'
dna/default.toml 6a4de3e572a11ec20772b8a9653cca10
results/ship-n115-before.toml fb419735526b1fe189be8264a63f5d95
EOM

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
done <<'EOM'
dna/default.toml dac41f5a48733e52
results/ship-n115-before.toml ad96f882becbee92
EOM

# ---- the runner ----
echo
short=()
[[ $ticks -lt $full ]] && short=(--allow-short)
"$bin" --dna dna/default.toml --experiment probe49self --ticks "$ticks" "${short[@]}" 2> "$errfile"
rc=$?
echo "probe49self exit $rc"
if [[ $ticks -lt $full ]]; then
  echo "(a smoke: --allow-short exits 1 by design; nothing it prints is read or quoted)"
  exit 0
fi
[[ $rc == 0 ]] || fail "probe49self exit $rc"
echo "PROBE 49 run: the runner returned"
