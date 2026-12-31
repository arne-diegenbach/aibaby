#!/usr/bin/env bash
# §116 step 1's acceptance run (ROADMAP "§116 DRAFT", ship track): the build checks for DNA v89's
# `[consolidation] row_step`. A build, not a measurement.
#
#   tools/rowstepchk.sh <binary> <scratch-dir> <rowstepchk-ticks> <rowstepchk-stderr-file>
#
# Order, and any FAIL stops:
#   1. HASH     `determinism` on dna/default.toml (n115) and on results/ship-n115-before.toml:
#               dac41f5a48733e52 and ad96f882becbee92, A = B, G1 PASS. A genome that never names
#               the field builds the same creature.
#   5'. RESUME  stop 5's refusal controls, through the host's own resume path (main.cpp compares
#               the genome inside a snapshot with the one the TOML compiles to): the field
#               creature's snapshot refused by name on n115 and on a genome with row_step 2, and
#               n115's refused on the field genome; beside them, each snapshot resumes on its own
#               genome. Run here, before the runner, because they need the host; stop 5's round
#               trip and reload run inside the runner.
#   2-6.        `--experiment rowstepchk` on dna/default.toml: G-ARM, REFUSALS, SPIKE FOR SPIKE,
#               SNAPSHOT, IDENTITY. Below 3,400,000 ticks it is a smoke (--allow-short; the host
#               then exits 1 by design, and the runner's own last line is read instead).
set -u
bin=${1:?usage: tools/rowstepchk.sh <binary> <scratch-dir> <ticks> <stderr-file>}
scratch=${2:?scratch dir}
ticks=${3:?rowstepchk ticks}
errfile=${4:?stderr file for rowstepchk}
cd "$(dirname "$0")/.." || exit 2
full=3400000
fail() {
  echo "STOP: $*"
  exit 1
}

echo "§116 step 1 acceptance run (tools/rowstepchk.sh), $(date)"
echo "binary $bin md5 $(md5sum < "$bin" | cut -c1-32); HEAD $(git rev-parse --short HEAD)," \
  "working tree: $(git status --short core host | wc -l) changed source file(s)"
md5sum dna/default.toml results/ship-n115-before.toml results/n116-rowstep.toml
[[ $(md5sum < dna/default.toml | cut -c1-32) == 6a4de3e572a11ec20772b8a9653cca10 ]] ||
  fail "G-GENOME: dna/default.toml is not n115"
mkdir -p "$scratch" || fail "no scratch dir"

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

# ---- 5'. the host's resume path ----
echo
echo "  5'. RESUME (stop 5's refusal controls, by the host's resume path)"
F=results/n116-rowstep.toml
N=dna/default.toml
F2=$scratch/n116-rowstep2.toml
sed 's/^row_step = 3\.7416575$/row_step = 2/' "$F" > "$F2"
[[ $(grep -c '^row_step = 2$' "$F2") == 1 && $(grep -c '^row_step' "$F2") == 1 ]] ||
  fail "5'. the row_step 2 genome was not written"
rm -f "$scratch"/field.snap "$scratch"/n115.snap "$scratch"/*-ctl.snap
for x in "field $F" "n115 $N"; do
  read -r tag g <<< "$x"
  "$bin" --dna "$g" --experiment babble --ticks 120000 --save "$scratch/$tag.snap" \
    > "$scratch/$tag-babble.log" 2>&1
  rc=$?
  [[ $rc == 0 && -s $scratch/$tag.snap ]] || fail "5'. no $tag snapshot (babble exit $rc)"
  echo "    made the $tag snapshot (babble 120000 --save, exit 0, $(stat -c %s "$scratch/$tag.snap") bytes)"
done
# resume <genome> <snapshot>: the host's first words, and its exit (124 = still serving at the
# timeout, i.e. it resumed). The journal goes to scratch; a resumed host writes its snapshot back
# on shutdown, so the controls resume copies.
resume() {
  timeout 20 "$bin" --dna "$1" --snapshot "$2" --port 18116 --journal "$scratch/resume.aibj" \
    --snapshot-every 0 > "$scratch/resume.out" 2>&1
  echo "exit $?" >> "$scratch/resume.out"
  sed 's/^/      | /' "$scratch/resume.out" | head -6
}
refused() {  # genome snapshot what
  resume "$1" "$2"
  if grep -q "it was grown from a different genome than $1" "$scratch/resume.out" &&
     grep -q '^exit 1$' "$scratch/resume.out"; then
    echo "    $3: refused by name: ok"
  else
    fail "5'. $3 was not refused by name"
  fi
}
resumed() {  # genome snapshot what
  resume "$1" "$2"
  if grep -q "resumed at *tick 120000" "$scratch/resume.out" &&
     grep -q '^exit 124$' "$scratch/resume.out"; then
    echo "    $3: resumed at tick 120000 and serving: ok"
  else
    fail "5'. $3 did not resume"
  fi
}
refused "$N" "$scratch/field.snap" "the field creature's snapshot on n115"
refused "$F2" "$scratch/field.snap" "the field creature's snapshot on a genome with row_step 2"
refused "$F" "$scratch/n115.snap" "n115's snapshot on the field genome"
cp "$scratch/field.snap" "$scratch/field-ctl.snap"
cp "$scratch/n115.snap" "$scratch/n115-ctl.snap"
resumed "$F" "$scratch/field-ctl.snap" "control: the field creature's snapshot on the field genome"
resumed "$N" "$scratch/n115-ctl.snap" "control: n115's snapshot on n115"
rm -f "$scratch"/*.snap

# ---- 2-6. the runner ----
echo
short=()
[[ $ticks -lt $full ]] && short=(--allow-short)
"$bin" --dna dna/default.toml --experiment rowstepchk --ticks "$ticks" "${short[@]}" 2> "$errfile"
rc=$?
echo "rowstepchk exit $rc"
if [[ $ticks -lt $full ]]; then
  echo "(a smoke: --allow-short exits 1 by design; the runner's own last line is the reading)"
  exit 0
fi
[[ $rc == 0 ]] || fail "2-6. rowstepchk exit $rc"
echo "§116 step 1 acceptance run: every stop passed"
