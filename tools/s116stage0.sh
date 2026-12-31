#!/usr/bin/env bash
# §116 step 3, step A (ROADMAP "§116 STEP 3 REGISTERED", ship track): Stage 0 on the row-step
# candidate, the six checks as §113 ran them, with OFF = n115.
#
#   tools/s116stage0.sh <binary> <scratch-dir>
#
# Logs results/n116-s0-*. The heavy legs (calibrate x2, verify x3, snapshot x2) run side by side;
# nothing in Stage 0 is timed. VOID iff S0-FAST's determinism (A != B), S0-SNAP or S0-REVERT
# fails; any other failed check is named. Exit 0 = CLEAN, 1 = VOID or a named failure, 2 = usage.
set -u
export LC_ALL=C  # sort and join on the census agree on one collation
bin=${1:?usage: tools/s116stage0.sh <binary> <scratch-dir>}
scratch=${2:?scratch dir}
cd "$(dirname "$0")/.." || exit 2
C=results/n116-rowstep.toml
N=dna/default.toml
L=results/n116-s0
pin=dac41f5a48733e52
void=0
named=()
fail_void() { void=1; named+=("$1"); echo "  $1: FAIL (a VOID check)"; }
fail_named() { named+=("$1"); echo "  $1: FAIL (named, not VOID)"; }

echo "§116 step 3, Stage 0 (tools/s116stage0.sh), $(date)"
echo "binary $bin md5 $(md5sum < "$bin" | cut -c1-32); HEAD $(git rev-parse --short HEAD)," \
  "working tree: $(git status --short core host web tools | wc -l) changed file(s) in core/host/web/tools"
md5sum "$N" "$C"
[[ $(md5sum < "$N" | cut -c1-32) == 6a4de3e572a11ec20772b8a9653cca10 ]] || { echo "STOP: $N is not n115"; exit 1; }
[[ $(md5sum < "$C" | cut -c1-32) == ede9c5106d37dccfd6358797faa5ff62 ]] || { echo "STOP: $C is not step 1's candidate"; exit 1; }
mkdir -p "$scratch" || exit 2
# `snaplegs` as a third argument re-runs only S0-SNAP's refusal and control legs and S0-WEB
# (added after the first run, whose driver lost the controls' proof; see the READ).
only=${3:-}
if [[ $only == snaplegs ]]; then
  echo "  SNAPLEGS ONLY: S0-SNAP's refusal and control legs and S0-WEB; every other check is the first run's"
  snap_ok=1
else

# ---- S0-GUARD ----
echo
echo "  S0-GUARD"
G=$L-guard-census.txt
{
  echo "# §116 S0-GUARD census on the ROW-STEP candidate, $(date +%F), source = HEAD ($(git rev-parse --short HEAD)), tools/census_context_rows.py . 'row_step|rs_on|rs_k|ctx_rs'"
  echo "# classification compared row for row with results/n113-s0-guard-census.txt; EXTRA(...) = names the row step"
  python3 -I tools/census_context_rows.py . 'row_step|rs_on|rs_k|ctx_rs'
} > "$G"
cls() { grep -vE '^#|^\(|^$' "$1" | awk '{c = $5; print $3, $1, $2, c}' | sort; }
join -j 1 <(cls results/n113-s0-guard-census.txt) <(cls "$G") > "$scratch/guard.join"
same=$(awk '$2 == $5 && $3 == $6 && $4 == $7' "$scratch/guard.join" | wc -l)
both=$(wc -l < "$scratch/guard.join")
echo "    rows in both censuses: $both; classification identical: $same"
awk '!($2 == $5 && $3 == $6 && $4 == $7) { print "    CHANGED: " $0 }' "$scratch/guard.join"
join -v 2 -j 1 <(cls results/n113-s0-guard-census.txt) <(cls "$G") | sed 's/^/    added since §113: /'
join -v 1 -j 1 <(cls results/n113-s0-guard-census.txt) <(cls "$G") | sed 's/^/    gone since §113: /'
grep -c "EXTRA(" "$G" | sed 's/^/    rows with an EXTRA hit: /'
grep "EXTRA(" "$G" | sed 's/^/    | /'
grep -c "UNRESOLVED" "$G" | sed 's/^/    unresolved rows: /'
if [[ $same == "$both" && $both -gt 0 ]] && ! grep -q UNRESOLVED "$G"; then
  echo "  S0-GUARD: done (every shared row classified as in §113's census; none unresolved)"
else
  fail_named "S0-GUARD (a shared row changed class, or a row is unresolved)"
fi

# ---- the heavy legs, side by side ----
echo
echo "  the heavy legs (calibrate x2, verify x3, snapshot x2), side by side, AIBABY_JOBS=4 each"
declare -A pid
run() {  # tag, then the command
  local tag=$1
  shift
  AIBABY_JOBS=4 "$@" > "$L-$tag.log" 2>&1 &
  pid[$tag]=$!
}
run cal-candidate "$bin" --dna "$C" --experiment calibrate
run cal-shipped "$bin" --dna "$N" --experiment calibrate
run verify-candidate-a "$bin" --dna "$C" --experiment verify
run verify-candidate-b "$bin" --dna "$C" --experiment verify
run verify-shipped "$bin" --dna "$N" --experiment verify
run snap-candidate "$bin" --dna "$C" --experiment snapshot --ticks 1400000
run snap-shipped "$bin" --dna "$N" --experiment snapshot --ticks 1400000
declare -A rc
for tag in "${!pid[@]}"; do
  wait "${pid[$tag]}"
  rc[$tag]=$?
done
for tag in cal-candidate cal-shipped verify-candidate-a verify-candidate-b verify-shipped snap-candidate snap-shipped; do
  echo "    $L-$tag.log: exit ${rc[$tag]}, $(wc -l < "$L-$tag.log") lines"
done

# ---- S0-CAL ----
echo
echo "  S0-CAL"
grep -h "calibrate PASS\|calibrate FAIL" "$L-cal-candidate.log" "$L-cal-shipped.log" | sed 's/^/    | /'
if cmp -s "$L-cal-candidate.log" "$L-cal-shipped.log"; then
  echo "    the candidate's output is byte-identical to n115's"
else
  echo "    the candidate's output DIFFERS from n115's:"
  diff "$L-cal-shipped.log" "$L-cal-candidate.log" | head -40 | sed 's/^/    | /'
fi
if [[ ${rc[cal-candidate]} == 0 ]] && grep -q "calibrate PASS" "$L-cal-candidate.log"; then
  echo "  S0-CAL: PASS"
else
  fail_named "S0-CAL"
fi

# ---- S0-FAST ----
echo
echo "  S0-FAST"
untimed() { grep -vE '\[[a-z0-9_-]+ took [0-9.]+ s\]|^  wall time ' "$1"; }
ha=$(grep -E '^\s*final hash A\s+' "$L-verify-candidate-a.log" | awk '{print $NF}')
hb=$(grep -E '^\s*final hash B\s+' "$L-verify-candidate-a.log" | awk '{print $NF}')
ha2=$(grep -E '^\s*final hash A\s+' "$L-verify-candidate-b.log" | awk '{print $NF}')
hb2=$(grep -E '^\s*final hash B\s+' "$L-verify-candidate-b.log" | awk '{print $NF}')
echo "    run a: final hash A $ha, B $hb; run b: final hash A $ha2, B $hb2"
det=1
[[ -n $ha && $ha == "$hb" && $ha == "$ha2" && $ha == "$hb2" ]] || det=0
for x in a b; do
  grep -E "^\s*pinned hash\s+|experiments\s+[0-9]+ as expected|^\s*verify (PASS|FAIL)" "$L-verify-candidate-$x.log" | sed "s/^/    $x | /"
done
if [[ $det == 0 ]]; then
  fail_void "S0-FAST determinism (A = B in both runs)"
else
  echo "    determinism: A = B = $ha in both runs"
  if [[ $ha == "$pin" ]]; then
    echo "    NAMED: the candidate's hash equals the shipped pin $pin: the fast tier never reaches a row write"
  else
    echo "    the shipped pin $pin fails on the candidate, as it must when the genome moves"
  fi
fi
if diff <(untimed "$L-verify-candidate-a.log") <(untimed "$L-verify-candidate-b.log") > "$scratch/ab.diff"; then
  echo "    runs a and b: identical apart from timing lines"
  ab=1
else
  echo "    runs a and b DIFFER beyond timing:"
  head -20 "$scratch/ab.diff" | sed 's/^/    | /'
  ab=0
fi
echo "    every line of run a that differs from n115's run (timing lines left out):"
diff <(untimed "$L-verify-shipped.log") <(untimed "$L-verify-candidate-a.log") | sed 's/^/    | /'
na=$(grep -cE "experiments\s+[0-9]+ as expected" "$L-verify-candidate-a.log")
nb=$(grep -cE "experiments\s+[0-9]+ as expected" "$L-verify-candidate-b.log")
if [[ $det == 1 && $ab == 1 && $na == 1 && $nb == 1 ]]; then
  echo "  S0-FAST: PASS as registered (both finished; hash recorded; a = b apart from timing)"
else
  [[ $det == 1 ]] && fail_named "S0-FAST (a run did not finish, or a and b differ beyond timing)"
fi

# ---- S0-REVERT ----
echo
echo "  S0-REVERT"
if tools/verify_gate.sh "$L-verify-shipped.log" "$pin" | sed 's/^/    | /'; [[ ${PIPESTATUS[0]} == 0 ]]; then
  echo "  S0-REVERT: PASS (tools/verify_gate.sh at $pin)"
else
  fail_void "S0-REVERT"
fi

# ---- S0-SNAP ----
echo
echo "  S0-SNAP"
snap_ok=1
for tag in snap-candidate snap-shipped; do
  grep -E "ticks before save|checkpoints|snapshot (PASS|FAIL)|sleep passes" "$L-$tag.log" | sed "s/^/    $tag | /"
  n1=$(grep -cE "^\s*checkpoints\s+1400, all identical" "$L-$tag.log")
  n2=$(grep -cE "^\s*checkpoints\s+200, all identical" "$L-$tag.log")
  n3=$(grep -c "^  snapshot PASS" "$L-$tag.log")
  if [[ ${rc[$tag]} == 0 && $n1 == 1 && $n2 == 1 && $n3 == 1 ]]; then
    echo "    $tag: 1400 of 1400 and 200 of 200 identical, snapshot PASS"
  else
    echo "    $tag: NOT exact (1400-leg lines $n1, 200-leg lines $n2, PASS lines $n3, exit ${rc[$tag]})"
    snap_ok=0
  fi
done
fi  # the snaplegs-only mode skips everything above this line back to its `if`
R=$L-snap-refusal.log
{
  echo "§116 S0-SNAP refusal legs and S0-WEB, binary $bin, $(date)"
  F2=$scratch/n116-rowstep2.toml
  sed 's/^row_step = 3\.7416575$/row_step = 2/' "$C" > "$F2"
  echo "--- the finest-grain genome: $C with row_step = 2 ($(grep -c '^row_step = 2$' "$F2") line)"
  rm -f "$scratch"/*.snap
  for x in "n115 $N" "rs2 $F2"; do
    read -r tag g <<< "$x"
    "$bin" --dna "$g" --experiment babble --ticks 120000 --save "$scratch/$tag.snap" > "$scratch/$tag-babble.log" 2>&1
    echo "--- make the $tag snapshot (babble 120000 --save): exit $?, $(stat -c %s "$scratch/$tag.snap" 2>/dev/null) bytes"
  done
  resume() {  # genome snapshot
    timeout 20 "$bin" --dna "$1" --snapshot "$2" --port 18117 --journal "$scratch/resume.aibj" \
      --snapshot-every 0 > "$scratch/resume.out" 2>&1
    local x=$?
    head -5 "$scratch/resume.out"
    # The control's proof is the host's "resumed at tick" line, the 6th or later; the first
    # run's driver kept 5 lines only and so lost it (ROADMAP "§116 STEP 3, STAGE 0 READ").
    grep -m1 "resumed at" "$scratch/resume.out"
    echo "exit $x"
  }
  echo "--- S0-SNAP refusal: n115's snapshot on the candidate"
  resume "$C" "$scratch/n115.snap"
  echo "--- finest-grain leg: the row_step 2 snapshot on the candidate"
  resume "$C" "$scratch/rs2.snap"
  cp "$scratch/n115.snap" "$scratch/n115-ctl.snap"
  cp "$scratch/rs2.snap" "$scratch/rs2-ctl.snap"
  echo "--- control: n115's snapshot on n115"
  resume "$N" "$scratch/n115-ctl.snap"
  echo "--- control: the row_step 2 snapshot on its own genome"
  resume "$F2" "$scratch/rs2-ctl.snap"
  rm -f "$scratch"/*.snap
  echo "--- S0-WEB: the candidate, fresh, live (port 18118; journal in scratch; no snapshot)"
  "$bin" --dna "$C" --fresh --port 18118 --web web --journal "$scratch/web.aibj" --snapshot-every 0 \
    > "$scratch/web.out" 2>&1 &
  wp=$!
  for _ in $(seq 1 60); do
    curl -s -o /dev/null http://127.0.0.1:18118/ && break
    sleep 1
  done
  echo "GET / -> $(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:18118/)"
  echo "GET /app.js -> $(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:18118/app.js)"
  kill "$wp"
  wait "$wp" 2> /dev/null
  echo "server pid $wp stopped"
  head -8 "$scratch/web.out"
} > "$R" 2>&1
sed 's/^/    | /' "$R"
blk() { awk -v h="$1" '$0 ~ "^--- " && index($0, h) { on = 1; next } /^--- / { on = 0 } on' "$R"; }
ref1=$(blk "n115's snapshot on the candidate" | grep -c "it was grown from a different genome than $C")
ref1x=$(blk "n115's snapshot on the candidate" | grep -c '^exit 1$')
ref2=$(blk "the row_step 2 snapshot on the candidate" | grep -c "it was grown from a different genome than $C")
ref2x=$(blk "the row_step 2 snapshot on the candidate" | grep -c '^exit 1$')
ctl1=$(blk "n115's snapshot on n115" | grep -c "resumed at *tick 120000")
ctl1x=$(blk "n115's snapshot on n115" | grep -c '^exit 124$')
ctl2=$(blk "the row_step 2 snapshot on its own genome" | grep -c "resumed at *tick 120000")
ctl2x=$(blk "the row_step 2 snapshot on its own genome" | grep -c '^exit 124$')
echo "    refused by name: n115's on the candidate $ref1/$ref1x, row_step 2's on the candidate $ref2/$ref2x;" \
  "resumed: n115's on n115 $ctl1/$ctl1x, row_step 2's on its own $ctl2/$ctl2x (each pair must be 1/1)"
for v in $ref1 $ref1x $ref2 $ref2x $ctl1 $ctl1x $ctl2 $ctl2x; do [[ $v == 1 ]] || snap_ok=0; done
if [[ $snap_ok == 1 ]]; then
  echo "  S0-SNAP: PASS"
else
  fail_void "S0-SNAP"
fi

# ---- S0-WEB ----
echo
echo "  S0-WEB"
w1=$(grep -c '^GET / -> 200$' "$R")
w2=$(grep -c '^GET /app.js -> 200$' "$R")
w3=$(grep -c "hatched '$C'" "$R")
if [[ $w1 == 1 && $w2 == 1 && $w3 == 1 ]]; then
  echo "  S0-WEB: PASS (hatched fresh; / and /app.js 200)"
else
  fail_named "S0-WEB (/ $w1, /app.js $w2, hatched $w3)"
fi

# ---- the reading ----
echo
if [[ $only == snaplegs ]]; then
  echo "  -> SNAPLEGS ONLY: S0-SNAP's legs $([[ $snap_ok == 1 ]] && echo PASS || echo FAIL)," \
    "S0-WEB $([[ $w1 == 1 && $w2 == 1 && $w3 == 1 ]] && echo PASS || echo FAIL). Not a Stage 0 reading."
  [[ $void == 0 && ${#named[@]} == 0 ]] && exit 0
  exit 1
fi
if [[ $void == 1 ]]; then
  echo "  -> VOID: ${named[*]}. The defect is named; nothing further runs."
  exit 1
elif (( ${#named[@]} > 0 )); then
  echo "  -> NOT CLEAN, named failure(s): ${named[*]} (not a VOID check). Step B waits for the owner."
  exit 1
fi
echo "  -> CLEAN: step B runs, as registered."
exit 0
