// Dispatch, and the two things dispatch is the right place for: how long an
// experiment has to run before its output is a measurement, and what its
// outcome is supposed to be. The experiments themselves are in
// experiments_milestones.cpp and experiments_probes.cpp; the scaffolding they
// share is in experiments_common.h.

#include <chrono>

// The smaller ship check's process pool (ROADMAP "SMALLER SHIP CHECK").
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <iterator>
#include <map>
#include <set>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "experiments_common.h"
#include "host/dna_toml.h"

namespace aibaby_host {
namespace {

// What running this experiment is supposed to produce.
enum class Expect {
  kPass,   // the criterion is met on the shipped genome
  kGuard,  // failing IS the right answer here: the mechanism it watches is
           // switched off in the shipped genome and the guard says so out loud
  kOpen,   // an unmet milestone. Distinct from kGuard: a guard is off on
           // purpose and would be switched on deliberately, whereas this is
           // simply the state of the world and the day it flips is the news
           // the project is waiting for.
  // An INSTRUMENT: it prints a reading and its bool carries no verdict. Its
  // function's only top-level return is an unconditional `return true;`, reached
  // whenever the run completes without an infrastructure failure.
  //
  // WHY THIS CLASS EXISTS. Three states were being asked to do four jobs, and
  // instruments were filed under kOpen. The 2026-10-26 long-tier baseline then
  // printed "a milestone this project has never met just did -- READ THIS ONE"
  // TWENTY-ONE TIMES, with zero regressions: every one of the 21 discrepancies was
  // `expected FAIL (open milestone), got PASS`, and 15 of them were instruments
  // whose PASS could not have been anything else. kOpen on an instrument is
  // unfalsifiable, and it is the loudest line in the gate -- which trains the
  // reader to ignore it, the same way 25 days of a passing gate hid `salience`
  // segfaulting inside kLong.
  //
  // A classifier over all 80 kOpen specs (`tools/classify_open.py`, structural and
  // written without reference to that run) split them 30 instrument / 50 with a
  // real criterion, and of the 21 observed PASSes exactly 15 fell in the
  // instrument set and 6 in the criterion set. The two methods agree.
  //
  // THE RULE FOR NEW EXPERIMENTS: if the function cannot return false for a
  // MEASURED reason, it is kRead. If it can, it is kPass or kOpen depending on
  // whether the criterion is met today. `leakprobe` was written as kPass with a
  // real criterion rather than becoming the 22nd case.
  kRead,
};

enum class Tier {
  kFast,   // seconds to a minute
  kLong,   // minutes — the price of the minimum below
  // Hours. The teaching experiments each raise a creature through several
  // phases of a life at 3.4M-5.6M ticks, and there are now seven of them; left
  // in kLong they turned a half-hour suite into a five-hour one and stopped
  // being run. Split out so `verify-long` is still something you run before a
  // commit, and `verify-teach` is something you start and walk away from.
  kTeach,
  // Run BY NAME ONLY, never inside any `verify*` battery. For powered,
  // pre-registered measurements that pin their own genome, seed range or n
  // (hours each, and some refuse or rewrite dna/ files on the wrong genome).
  // §97 found three of them in kLong: on the shipped genome `calderive` ran
  // ~13 h and rewrote dna/ files, and on another genome they refused. A battery
  // is for regressions, and re-running a registered measurement is not one.
  kManual,
};

// The shortest run whose scored output is a measurement rather than a rumour.
//
// The global --ticks default of 120000 is a trap, and it has cost this project
// more than any single bug. Three separate ways:
//
//   - eligprobe reads its size-matched arcuate positive control at 0.570
//     against a chance of 0.510 there, and at 0.892 at 600k. A whole DNA v26
//     sweep was run at the default and discarded.
//   - g3probe gets 15 probes there, an accuracy step of 0.133, and its
//     condition table then blames vision->central for a loss that is actually
//     downstream. That is not noise, it is pointing at the wrong half of the
//     machine.
//   - sleep cannot complete a cycle and g4 cannot reach a plateau.
//
// In every case the table printed looked completely normal. A warning is not
// enough; the run is refused.
//
// Two kinds of `why` appear below and they are not equally strong. "derived"
// means the number falls out of the experiment's own trial arithmetic — a
// held-out table needs at least 100 trials for its accuracy step to be 0.02 or
// finer, which is the standard g3probe's own guard already applies. "measured"
// means a positive control was watched across lengths and this is where it came
// alive. "no requirement" means exactly that: 120000 is the length every
// recorded result in this project was taken at, and the minimum is there to
// stop a --ticks 5000 number being read as one of them, not because 120000 was
// shown to be enough.
struct Spec {
  const char* name;
  uint64_t min_ticks;
  Expect expect;
  Tier tier;
  const char* why;
};

constexpr uint64_t kDefaultMinimum = 120000;

const Spec kSpecs[] = {
    {"determinism", 120000, Expect::kPass, Tier::kFast,
     "the pinned hash below is recorded at exactly this length"},
    {"audio", kDefaultMinimum, Expect::kPass, Tier::kFast, "no requirement"},
    {"vision", kDefaultMinimum, Expect::kPass, Tier::kFast, "no requirement"},
    {"m2", kDefaultMinimum, Expect::kPass, Tier::kFast, "no requirement"},
    {"babble", kDefaultMinimum, Expect::kPass, Tier::kFast, "no requirement"},
    {"calibrate", kDefaultMinimum, Expect::kPass, Tier::kFast, "no requirement"},
    {"footprint", kDefaultMinimum, Expect::kPass, Tier::kFast,
     "no requirement: it wires one creature and reads it, no session"},
    {"pcprobe", kDefaultMinimum, Expect::kPass, Tier::kFast, "no requirement"},
    {"dwprobe", kDefaultMinimum, Expect::kPass, Tier::kFast, "no requirement"},
    {"v1probe", kDefaultMinimum, Expect::kGuard, Tier::kFast,
     "no requirement; guard — the shipped genome has no visual cortex"},
    {"m3probe", 200000, Expect::kPass, Tier::kFast, "derived: 100 trials at 2000 ticks each"},
    {"shapeprobe", 200000, Expect::kPass, Tier::kFast,
     "derived: 100 frames per bank"},
    {"ctxprobe", kDefaultMinimum, Expect::kPass, Tier::kLong,
     "derived: the m3 teaching protocol, 5 creatures x 3 arms"},
    {"projprobe", 200000, Expect::kPass, Tier::kFast, "derived: 100 trials at 2000 ticks each"},
    {"gazeprobe", 200000, Expect::kPass, Tier::kFast,
     "derived: 100 trials at 2000 ticks each, per scatter arm"},
    {"apicalprobe", 200000, Expect::kGuard, Tier::kFast,
     "derived: 100 trials; guard — the apical compartment ships off"},
    {"oscprobe", 200000, Expect::kGuard, Tier::kFast,
     "derived: 100 trials; guard — the oscillators ship off"},
    {"audprobe", 240000, Expect::kPass, Tier::kFast, "derived: 100 trials at 2400 ticks each"},
    {"relayprobe", 240000, Expect::kGuard, Tier::kFast,
     "derived: 4 arms x 6 conditions, so 10000 ticks each — 20 bursts at the\n"
     "  slowest envelope. Guard: the shipped genome has no relay to probe"},
    {"errprobe", 600000, Expect::kPass, Tier::kLong,
     "derived: 3 arms x 2000-tick trials, so 100 per arm — and the residual is\n"
     "  read as first third against last third, which needs the trials to spend"},
    {"mechverify", kDefaultMinimum, Expect::kPass, Tier::kLong,
     "each variant declares its own length; --ticks is not read. Long because one\n"
     "  mechanism only executes inside a sleep consolidation and needs 1.3M to\n"
     "  reach one"},
    {"tauprobe", 240000, Expect::kPass, Tier::kFast,
     "derived: 4 arms, and the 8x arm needs 8x as long to reach its steady state,\n"
     "  so each arm is read over its own second half"},
    {"ipprobe", 240000, Expect::kPass, Tier::kFast,
     "derived: 4 arms x a silent half and a spoken half, each read after the\n"
     "  regulator has settled into it"},
    {"pruneprobe", kDefaultMinimum, Expect::kPass, Tier::kFast,
     "measured: the weight spread the rule selects on is what waking life builds,\n"
     "  and at 60000 ticks per arm the surviving mean has separated from the null"},
    {"burstprobe", 600000, Expect::kPass, Tier::kLong,
     "derived: 3 arms x 2000-tick trials, so 100 trials per arm. The first run\n"
     "  of this probe used 200000 and got 33, an accuracy step of 0.06 — every\n"
     "  object column was inside its own noise and read as a null"},
    {"stpprobe", kDefaultMinimum, Expect::kPass, Tier::kFast,
     "derived: 3 arms x 6 conditions, so 6666 ticks each — 13 bursts at the slowest\n"
     "  envelope, which is the fewest an average per burst may rest on"},
    {"invprobe", 200000, Expect::kPass, Tier::kLong,
     "derived: 100 trials per scatter arm, x3 creatures x3 upbringings"},
    {"visprobe", 900000, Expect::kRead, Tier::kLong,
     "derived: it IS g3probe's session, so it inherits g3probe's budget -- 141\n"
     "  probes per creature, x5 creatures x2 arms. §49: the creature names what\n"
     "  it HEARS by indexing a bias table off a partition of the auditory code\n"
     "  and cannot name what it SEES; DNA v84 points the same rule at the retina\n"
     "  (context_source = 5). Asks whether the index tracks the OBJECT, which is\n"
     "  NOT g3probe's 0.927 -- that is a supervised per-neuron readout and bounds\n"
     "  this rather than predicting it, per partprobe. RETINA (source 5, object\n"
     "  shown) against EAR (source 4, object hidden and the caregiver speaking),\n"
     "  each sense in the protocol that delivers the condition through it. EAR is\n"
     "  the POSITIVE CONTROL: at its own null the protocol is broken and the\n"
     "  RETINA row is unreadable. kRead because every refusal here prints NO\n"
     "  VERDICT rather than returning false"},
    {"objname", 900000, Expect::kRead, Tier::kLong,
     "derived: g3probe's session again, so g3probe's budget -- 141 probes per\n"
     "  creature. §50 asks the other half of §49: the index is the INPUT to the\n"
     "  per-context bias table, and whether the VOICE then learns a per-object\n"
     "  bias off it is a separate question. No new mechanism -- bias_ctx_ is\n"
     "  already learned by node perturbation keyed on active_ctx_, so §49's arms\n"
     "  ran this table and visprobe never scored it. 12 creatures, not 5:\n"
     "  ctxsrc read 0.754 at 3 and PRINTED A LICENCE, then 0.740 at 9 and\n"
     "  refused. Four arms on ONE code path differing only in index CONTENT --\n"
     "  BASE (table off), RET (derived off the retina), ORACLE (pinned to the\n"
     "  true object) and SHUF (pinned to a drawn one). ORACLE is the ceiling\n"
     "  without which a RET null cannot separate 'the index is too weak' from\n"
     "  'the table cannot express an object-specific voice at all'; SHUF is the\n"
     "  label-destroyed control without which an effect could be mere dropout.\n"
     "  kRead because every branch prints a reading rather than returning false"},
    {"objword", 1800000, Expect::kRead, Tier::kLong,
     "derived: DOUBLE objname's 900k, and the reason is a measured one. §51's\n"
     "  caregiver can only fire on a VOICED frame -- a silent larynx has no\n"
     "  formants -- and delivery-fraction says this creature falls silent as it\n"
     "  trains, so its realised dose is below §50's teacher by an unknown factor.\n"
     "  vocallearn needed 3.4M at a 19x sparser reward clock and recorded density\n"
     "  flipping its own sign. §51 asks how little the teacher has to KNOW: §50's\n"
     "  was idealised twice over, since it saw the toy AND its target was this\n"
     "  creature's own echo axis fitted in Phase A. M1c's caregiver re-pointed at\n"
     "  the word it is SAYING removes both -- it compares two sounds, and\n"
     "  object->word is never a term in the reward. Six arms, n unequal BY A\n"
     "  POWER CALCULATION: §50's paired SD is 0.79, so a half-sized effect reads\n"
     "  1.3 SE at n=12 and 2.2 SE at n=36. The primary contrast runs at 36; the\n"
     "  4th-rung reference, the ceiling, the table-off arm and the yoked floor at\n"
     "  12. kRead because every branch, including four VOIDs, prints a reading"},
    {"wordruler", 450000, Expect::kRead, Tier::kLong,
     "derived: §51's own estimator could not see what its teacher aimed at --\n"
     "  axis_sep = 1.0 is the gap between two echo postures 2 Hz apart on F1, so\n"
     "  worth +0.0008 of a formant separation. §52 re-asks the question on the\n"
     "  FORMANT gap. The budget is a QUARTER of §51's and that is a power\n"
     "  argument, not thrift: the paired SD GROWS with ticks (0.0451 at 150k ->\n"
     "  0.1689 at 450k) because bias_ctx_ is a clamped accumulator whose slots\n"
     "  random-walk apart, so more ticks buy NEGATIVE power. Projected to 1.8M the\n"
     "  2 SE bar would be 0.225, which would not even detect §51's own +0.1889.\n"
     "  Run at 450k AND 900k as a pre-registered dose axis, because one budget is\n"
     "  itself a selection when the SD moves with it. Six arms: T1.ORACLE rises to\n"
     "  n=36 (it was the load-bearing NULL in §51) and gains T1.ORACLE.D, the arm\n"
     "  without which ORACLE's gap cannot be told from what a pinned two-slot\n"
     "  table does alone. Clause 3 prints the RULER FIRST. kRead: every branch,\n"
     "  the four VOIDs included, prints a reading rather than returning false"},
    {"slotdose", 450000, Expect::kRead, Tier::kLong,
     "derived: §52's primary cleared 2 SE mostly because its CONTROL drifted\n"
     "  negative -- 79% of the contrast at 900k -- and a label-destroyed arm\n"
     "  should sit at zero. THE NEXT MOVE IS NOT ANOTHER ARM. The formant gap\n"
     "  decomposes EXACTLY into a SLOT TERM (all a per-context bias table can\n"
     "  produce) and an OBJECT RESIDUAL (which it cannot), so this measures the\n"
     "  estimator on arms already built: instrumentation only, no new mechanism,\n"
     "  no genome field, no core change. H is the UNEQUAL-DOSE ARTEFACT and its\n"
     "  SIGN IS DERIVED: the untaught voice already sits 30% of the way toward\n"
     "  /a/ (G = +0.4950 of 1.6417), so a 50/50 compromise LOWERS G and the\n"
     "  more-written slot is pulled further -- predicting sign(dG) = -sign(d\n"
     "  dose). The primary T-B is a PAIRED SIGN TEST, 26 of 36 (p = 0.0057), so\n"
     "  it assumes no SD; T-A is a bookkeeping self-test on the PINNED arm, whose\n"
     "  cells are diagonal and whose residual must be EXACTLY zero, and a T-A\n"
     "  failure VOIDS the log. Same seed, shift, nuisance and order as wordruler,\n"
     "  so the gap column must reproduce §52's. kRead: every branch prints"},
    {"writerate", 900000, Expect::kRead, Tier::kLong,
     "derived: §53 found the lesson REACHING the correct slot -- write purity\n"
     "  0.658, registration 100% aligned -- and the voice not expressing it. That\n"
     "  evidence is CORRELATIONAL: the derived arm has a wrong-write rate AND\n"
     "  everything else that differs about deriving an index from a retina. This\n"
     "  makes the rate the ONLY manipulated variable: pin_mode 3 is a PERFECT\n"
     "  index whose WRITE slot is corrupted at a known rate, per TRIAL (run\n"
     "  length is exactly what separates an overwriting store from an averaging\n"
     "  one, and §55 is the section that MEASURES it -- §53's `present 1.0000`\n"
     "  was cited here as if it did, and it is liveness, not constancy), on\n"
     "  TEACHING\n"
     "  windows only so the probe still reads where the lesson was written.\n"
     "  AVERAGING predicts (1-2w) of ceiling with w_half = 0.25, PARAMETER-FREE;\n"
     "  OVERWRITE predicts ~1/(wN), gone once w exceeds 1/N. At the derived arm's\n"
     "  MEASURED w = 0.1712 that is 0.657 of ceiling against ~0.00. The primary\n"
     "  is w_half over six levels rather than any one contrast, because the\n"
     "  single-point test runs at only 2.6-3.7 SE. CLAUSE 2 RUNS FIRST and is a\n"
     "  dose MEASUREMENT: the mixture column must return mix_A ~ w, so the knob\n"
     "  verifies itself and a mismatch VOIDS the log. 900k only -- §53's 450k\n"
     "  positive control cleared just 1.4 SE. kRead: every branch prints"},
    {"switchrate", 450000, Expect::kRead, Tier::kLong,
     "derived: §55. §54 imposed wrong writes in TRIAL-LENGTH blocks and found\n"
     "  AVERAGING, leaving SHORT RUNS as the one candidate for the derived\n"
     "  index's 3.3-4.0 SE deficit. `ctx_hist` is accumulated per window and both\n"
     "  consumers take only its ARGMAX, so the histogram's CONCENTRATION -- the\n"
     "  only within-window stability measure the session already produces -- has\n"
     "  been discarded every time since §49. This reads it before imposing\n"
     "  anything. PRIMARY: runlen = sum(live)/(sum(switches)+windows) in ticks,\n"
     "  pooled as a ratio of sums; `pure1` and `purity` are reported and bear on\n"
     "  no verdict, because purity cannot separate a fast flicker from two long\n"
     "  blocks (both read 0.5). Verdict three ways on the 95% CI against the\n"
     "  PROTOCOL's own timescales: >= 450 (half the 900-tick window, so at most\n"
     "  one switch) REFUTES short runs; <= 150 (kFeedbackPeriodTicks, where\n"
     "  reward and slot decouple inside one window) and it SURVIVES; a\n"
     "  straddling CI is NO VERDICT and gets said. CLAUSE 0 is liveness, because\n"
     "  §53's T-A printed PASS twice on an EMPTY SET. Two arms are EXACT\n"
     "  self-tests (pin_mode 1 and 3 pin once per window: 0 switches, runlen\n"
     "  900.0) and three are CALIBRATIONS -- pin_mode 4 re-draws over two slots\n"
     "  every f ticks, and a fair coin leaves the slot alone half the time, so\n"
     "  the estimator must read 2f truncated by the window (19.78 / 94.74 /\n"
     "  225.00) and NOT f. kRead: every branch prints"},
    {"slotdrift", 450000, Expect::kRead, Tier::kLong,
     "derived: §56. §54's corruption was an INDEPENDENT COIN PER TRIAL and §55\n"
     "  bounded short WITHIN-window runs at a quarter of the deficit. What neither\n"
     "  touched is the ARRANGEMENT of the errors ACROSS windows: a marginal rate\n"
     "  of 0.171 is equally consistent with i.i.d. errors and with an index that\n"
     "  is right for long stretches and wrong for others, and `retention` (a\n"
     "  conflicting BLOCK erases) beside §54 (interleaved conflicts average) says\n"
     "  a clamped store treats the two differently. The sequence has been\n"
     "  collected since §50 and §53 reduced it to ONE session-wide modal\n"
     "  assignment, discarding the order; this reads the order. PRIMARY: blocked\n"
     "  = the share of error windows with an error NEIGHBOUR, minus an EXACT\n"
     "  analytic null -- 1-(n-m)(n-m+1)/(n(n-1)) at each creature's own n and m,\n"
     "  which carries no Monte-Carlo variance, with a 64-permutation shuffle\n"
     "  beside it as the check on the formula rather than as the null. Verdict\n"
     "  three ways and SIGNED on the 95% CI against 2/m = +0.0567, the value one\n"
     "  extra adjacent pair would produce, FROZEN at 450k's window count so the\n"
     "  boundary cannot move with the budget. CLAUSE 0 is liveness AND\n"
     "  identification (the primary is undefined at m < 2). pin_mode 1 is an\n"
     "  EXACT self-test (m = 0: the pin IS the label) and pin_modes 3 and 5\n"
     "  bracket the range -- same rate, i.i.d. per trial (primary 0) against runs\n"
     "  of 8 (obs 1.0). THE MINIMUM IS 450000 AND THE VERDICT BUDGET IS 900000:\n"
     "  450k is the comparability run against §53 and §55 and prints every column\n"
     "  with NO VERDICT BY REGISTRATION, because the boundary was derived at 450k's\n"
     "  window count and the power pre-flight wants the budget that halves the SE.\n"
     "  Registered in that order before any number existed. kRead: every branch\n"
     "  prints"},
    {"ctxfreeze", 900000, Expect::kRead, Tier::kLong,
     "derived: §57. §56 found the derived visual index COLLAPSING TWICE and never\n"
     "  inverting -- deg 22/24 in the first eighth, 0/24 through the fourth to\n"
     "  seventh, 16/24 AGAIN in the eighth, with the rate stepping 0.0181 ->\n"
     "  0.3121. The late collapse is keyed to ABSOLUTE ticks and not to the end of\n"
     "  the run: the 450k session's own eighth 8 covers 394k-450k and reads deg\n"
     "  1/24 while the 900k session's eighth 4 covers the same stretch and reads\n"
     "  0/24. SLEEP IS RULED OUT FROM SOURCE -- the creature does not fall asleep\n"
     "  until ~1.04M ticks. Two suspects remain, both read off the kernel: M1 the\n"
     "  prototypes FREEZE, since lr = 1/ctx_wins_[winner] with ctx_proto_tau_ms 0\n"
     "  has no floor, ctx_wins_ is a monotone float32 counter nothing decays or\n"
     "  resets, the context path runs EVERY TICK in Network::step(), and by 900k\n"
     "  the update rounds to zero in float32; M2 the conscience OUTGROWS the object\n"
     "  signal, since cdscale = ctx_dsum_/ctx_dn_ is a lifetime mean with no decay\n"
     "  and gate 2 feeds the conscience-ADJUSTED distance back into it, a positive\n"
     "  feedback which is why a threshold crossing looks like a STEP. PRIMARY: the\n"
     "  ratio R = margin/pen per eighth with the two sides summed SEPARATELY, so\n"
     "  the run says WHICH side moved -- M2 if the denominator rose, M1 if the\n"
     "  numerator fell, NEITHER if R never crosses 1, which refutes both and is a\n"
     "  result. TAU300K's floor binds only after ~300k wins, so it doubles as the\n"
     "  WIRING check (a DNA scalar must not re-roll the wiring) and the vacuity\n"
     "  arm. The underflow share is MEASURED against the stored value after the\n"
     "  write, never predicted from eps, because |x-proto| at this operating point\n"
     "  is exactly what is unknown. kRead: every branch prints"},
    {"slotwin", 900000, Expect::kRead, Tier::kLong,
     "derived: §58. §53's EXACT arms, budget and genome -- 120 sessions -- with its\n"
     "  primary scored over a PRE-REGISTERED WINDOW instead of the whole session.\n"
     "  §53 read the derived index's slot term as +0.0081 +- 0.0170 against a\n"
     "  pinned ceiling of +0.1293 and closed the expression route. §54 then refuted\n"
     "  overwrite and left AVERAGING standing, which gives (1-2w) of ceiling -- and\n"
     "  at the derived arm's MEASURED w = 0.1712 that is +0.0850, which §53's\n"
     "  figure misses by 4.53 SE. That contradiction is already in the archive and\n"
     "  has never been stated. §56 supplies the candidate reason: the derived index\n"
     "  is THREE PHASES, degenerate in 22 and 18 of 24 creatures over the first two\n"
     "  eighths and 16 of 24 in the last, but PERFECT in all 24 through e4-e7 at a\n"
     "  quarter of the pooled error rate -- so §53's null was measured partly over\n"
     "  windows in which there was NO INDEX AT ALL. In CLEAN (w 0.0326) averaging\n"
     "  predicts +0.1209, 93.5% of the ceiling, so the two models sit 5.02 SE apart\n"
     "  and §53's own arm sizes resolve them. PRIMARY: the SLOT TERM, which is\n"
     "  object-conditioned BY CONSTRUCTION since (n_0s - n_1s) is the label\n"
     "  difference -- not a margin (§57's defect). Five-way, every boundary 2 SE\n"
     "  from one of the two competing models, plus a sixth branch that REFUSES when\n"
     "  they sit closer than 4 SE. Clause 0 rebuilds cell_g/cell_n from the new\n"
     "  per-probe vector and must reproduce §53's published table to four decimals\n"
     "  INCLUDING the SE; clause 1 re-earns the pinned residual == 0 in every\n"
     "  eighth; clause 2 puts the vacuity gate on the arm that is KNOWN to express,\n"
     "  because the question is whether a 17-probe window can carry a slot term at\n"
     "  all; clause 3 TESTS the phase cut's transfer from §56's pin_mode 5 arm\n"
     "  rather than assuming it. No core change, no new genome field, no RNG draw,\n"
     "  so the pinned hash cannot move. kRead: every branch prints"},
    {"slotmat", 900000, Expect::kRead, Tier::kLong,
     "derived: §59a. THE RULER, AND IT CARRIES NO PRIMARY. §58 named a re-score on\n"
     "  its expression ramp as the next test, and §58's OWN LOG says that is\n"
     "  underpowered: one eighth reads SE 0.0338 and FOUR read 0.0297, so quadrupling\n"
     "  the window width buys 12% -- the between-creature component is a floor near\n"
     "  0.029 that width does not touch, which is the same quantity that made §58's\n"
     "  projection 23% low. A two-eighth window is therefore ~0.031 against an\n"
     "  averaging prediction of +0.1228, a separation of 3.96 SE, UNDER sw_classify's\n"
     "  own A >= 4E gate: the named test would return UNDEFINED. Nor can the power\n"
     "  come from a longer session, because the sleep prune is first reachable at\n"
     "  ~1.04M ticks and would turn a mechanism ON inside the comparison. So this run\n"
     "  MEASURES the slot term's SE over every one of the 36 contiguous eighth-windows\n"
     "  and sizes §59b from the one the pre-registration fixed in advance (e6-e7, from\n"
     "  the ramp's plateau, with e5-e7 the single declared fallback and a 96-creature\n"
     "  affordability limit stated first) -- a separate run from the test precisely so\n"
     "  the window is not chosen from the data it is then tested in. SECOND PRODUCT,\n"
     "  and it is §58's item 2: one new per-probe byte splits what probe_g_ok\n"
     "  conflates, so `no voiced frame` and `index never live` are counted apart. §58\n"
     "  found T1.ORACLE -- PINNED, whose index CANNOT collapse -- scoring n 1 of 12 in\n"
     "  e8, and G2 derives from source that a pinned probe sets pin_context_oracle, so\n"
     "  dark MUST read 0 on it: with that gate passed the e8 ledger says whether the\n"
     "  late failure is SILENCE or a dark index, three-way and registered. G0 proves\n"
     "  the per-eighth cells additive against a one-pass accumulation AND against the\n"
     "  live cell_g/cell_n, which is what licenses re-deriving any window offline from\n"
     "  the dumped matrix. G3 reproduces §58's four published phase windows to four\n"
     "  decimals INCLUDING their SEs from an independently written scorer. No core\n"
     "  change, no new genome field, no RNG draw. kRead: every branch prints"},
    {"overlapgate", 290000, Expect::kRead, Tier::kLong,
     "derived: §68, stage 0 of §67's lead. A GATE on a genome change, not the\n"
     "  change. §67 proposes DEPRESSION on `auditory->vocal`, where §64's two\n"
     "  carriers meet, so that delivered(B) = weight x resources left by A -- a\n"
     "  multiplicative conjunction at the synapse, needing no new population and\n"
     "  no XOR. Its one precondition is that the two words drive DISTINCT\n"
     "  synapses. Depletion is SIMULATED from measured presynaptic spike counts\n"
     "  (d = 1-(1-U)^n is EXACT for a Tsodyks-Markram resource with no recovery\n"
     "  inside the word), so NO GENOME CHANGE and NO KERNEL CHANGE. The bar is\n"
     "  DERIVED: 2*Phi^-1(0.650) = 0.7706. It also predicts stage 2's tau_rec\n"
     "  dose-response, and a flat predicted curve means stage 2 is not run."},
    {"echopred", 672000, Expect::kRead, Tier::kLong,
     "derived: §66. A GATE on a genome change, not the change. §65 named a\n"
     "  combiner as the next build; this prices the one the architecture can\n"
     "  cheaply support. DNA v15's rectified per-channel subtraction already\n"
     "  exists in hear(); what was refuted is its prediction SOURCE (central\n"
     "  carries no linear information about the sound at any tract density), and\n"
     "  the shipped previous-frame predictor sees only silence across the gap.\n"
     "  So the prediction is sourced from an efference copy of the creature's own\n"
     "  posture, which §63 measured holding the first word at 0.7727. Rendered\n"
     "  host-side through a second VowelSource and a second Cochlea: NO GENOME\n"
     "  CHANGE. A refusal is the useful outcome and kills the combiner cheaply."},
    {"samediff", 672000, Expect::kRead, Tier::kLong,
     "derived: §63, M6 run one. Word A, a gap, word B, and a held-out readout\n"
     "  asked whether B was the SAME word as A -- the smallest operation that\n"
     "  cannot be done without holding something. A and B come from a BALANCED\n"
     "  four-cell list, so 'same' is 50/50 and B's identity carries nothing about\n"
     "  the label by construction. One round is 16800 ticks (four gaps: 200, 800,\n"
     "  2000, 5000 ms), and 40 rounds is the floor for a held-out split at every\n"
     "  gap. §61's decay gate is demoted to INTERPRETIVE here: the readout is a\n"
     "  linear nearest-centroid and same/different is XOR, which a linear readout\n"
     "  of a superposition cannot produce -- so a surviving trace of A does not\n"
     "  make the milestone trivial. §61's larynx-silenced arm is renamed\n"
     "  ACOUSTIC-silenced: quietecho took the voiced fraction 0.773 -> 0.000 with\n"
     "  the articulator echo UNMOVED, so the knob cuts the self-heard loop only.\n"
     "  §69 ADDS FOUR DOSE ARMS and they are the first that move something other\n"
     "  than `voicing_threshold`: `stp_use` 0.20 and `stp_recover_ms` on a\n"
     "  100/300/1000/3000 ms ladder, patched into the auditory->vocal projections\n"
     "  of the SESSION'S BLOB COPY. `dna/default.toml` is never written and the\n"
     "  shipped hash must not move. The dose is the MERGED tract because the\n"
     "  kernel keys STP by the (source, target) module pair; §68 priced that\n"
     "  substitution at 1.2744 against the excitatory limb's 1.3076. §69's\n"
     "  primary MOVES to `vocal`: depression here does not feed `central`.\n"
     "  §70 ADDS NO ARM AND NO TICK. It adds four FEATURE SPACES on the same\n"
     "  trials, because §68 measured 153.5 SE in the delivered drive and §69\n"
     "  measured 0.8 SE in the vocal spikes and nothing said what lies between:\n"
     "  the MEASURED delivered drive `w*u*R/U` read from the live kernel at the\n"
     "  moment of transmission (excitatory and signed), §68's own arithmetic\n"
     "  `1-(1-U)^n` on the same trial's spike counts, and the vocal MEMBRANE.\n"
     "  The primary is the PREMISE CHECK -- §68 simulated depletion host-side\n"
     "  with no within-word recovery over pairs that never physically occurred,\n"
     "  the kernel runs the real Tsodyks-Markram recursion, and nobody had\n"
     "  compared them. Here A and B are one trial, so the comparison is PAIRED\n"
     "  on identical spikes. §69's own columns must reproduce EXACTLY: nothing\n"
     "  added here draws a random number or touches kernel state.\n"
     "  §71 ADDS FOUR ARMS ON FRESH CREATURES (seed offset 12), because samediff\n"
     "  is deterministic and re-reading §70's own trials to confirm a cell that\n"
     "  §70's ladder selected would be circular. The probe is 60 ms of kWords[0]'s\n"
     "  formants, 60 ms of silence, 60 ms of kWords[1]'s, placed in the 400 ms\n"
     "  scoring window that was SILENCE in §63/§69/§70 — IDENTICAL on every trial,\n"
     "  so it carries no label by construction. Its shape is forced by the\n"
     "  synthesiser: VowelSource renders a two-formant vowel, not a click, and\n"
     "  kWords[0]/[1] are the CORNER pair, so no single probe overlaps both. The\n"
     "  derived one-tailed prediction is that |part1 - part2| is LARGER for SAME,\n"
     "  because depletion is concave. `n71 ref+probe` is the MECHANISM NULL: with\n"
     "  stp_use 0 there is no depletion, so a probe can carry nothing."},
    {"hushgate", 900000, Expect::kRead, Tier::kLong,
     "derived: §62. §60's successor, and it corrects §60. §60 reported the larynx's\n"
     "  MODULE-WIDE mean rate and threshold; the voicing gate reads neither --\n"
     "  `voicing = group_activity_[1] > voicing_threshold`, where group 1 is one of\n"
     "  nine contiguous slices of the vocal module and the reading is its FAST rate\n"
     "  over `rate_norm_hz`. From the genome alone: 0.42 x 10.0 Hz means the glottis\n"
     "  opens only above 4.2 Hz, while the vocal `target_rate_hz` is 5.0 -- THE GATE\n"
     "  SITS 16% BELOW THE HOMEOSTAT'S OWN SETPOINT, so the creature is voiced only\n"
     "  while IP has not yet finished. That inverts `silence-is-the-homeostat`: IP\n"
     "  may silence the larynx by SUCCEEDING rather than by running out of range.\n"
     "  Scored on 64 bins. An identity gate checks that frames above the gate equal\n"
     "  §60's voiced-frame count exactly, since that is voicing's definition.\n"
     "  Measures only: no arm moves a genome constant."},
    {"hush", 900000, Expect::kRead, Tier::kLong,
     "derived: §60. WHAT CLOSES THE LARYNX? §59a found every arm losing 55-80% of\n"
     "  its probes between e7 and e8, keyed to ABSOLUTE ticks, with the PINNED arms\n"
     "  -- whose index cannot collapse -- falling silent hardest. It read the cause\n"
     "  off `probe_why == 1` and published \"no voiced frame at all\". But that flag\n"
     "  is `probe_fn == 0`, and `probe_fn` counts frames that are BOTH voiced AND\n"
     "  above kAmplitudeFloor: a gate that never opened and a voice too quiet to\n"
     "  score are different mechanisms, and the published reading asserts one\n"
     "  conjunct of two. The primary splits them -- q = QUIET / (SIL + QUIET) in e8,\n"
     "  bounds 0.20 and 0.80 fixed before the run, 8.1 SE of binomial headroom.\n"
     "  Secondary 1 asks whether the larynx threshold has reached its clamp, as\n"
     "  `ipctx` measured at 3.4M on another protocol, and records up front that NOT\n"
     "  SATURATED refutes only the saturation story and not the homeostat.\n"
     "  INSTRUMENTATION ONLY: seven per-probe vectors and two pure reads. `ip_rate`\n"
     "  is a refused knob and no arm here touches it. The free control hardcodes\n"
     "  §59a's ledger and checks 160 integers, so any perturbation breaks the run."},
    {"repdrift", 900000, Expect::kRead, Tier::kLong,
     "derived: §59c. IS THE REP INDEX EXCHANGEABLE? `seed = dna.seed + r * 7919` is\n"
     "  injective, so creature r is an independent draw and the rep index must carry\n"
     "  NO information about anything. §59b's archived per-creature matrix says\n"
     "  otherwise for exactly ONE arm: T1.RET.D -- the label-destroyed control that\n"
     "  §53, §58, §59a and §59b all lean on -- drifts UPWARD with r in 30 of its 36\n"
     "  windows, every one positive, while T1.RET, T1.ORACLE.D and T1.ORACLE read\n"
     "  5 / 1 / 0 on identical windows with identical nesting. It is present in e1\n"
     "  ALONE (t +2.77), where no lesson has accumulated, so it is not learning; the\n"
     "  object-presentation imbalance is refuted as the cause (the drift survives the\n"
     "  imb x Gbar correction at 2.53 SE) and so is a weak coin (the generator is\n"
     "  xoshiro256++ seeded through splitmix64, whose low bits are sound). If r really\n"
     "  carries information then every comparison this project has made BETWEEN REP\n"
     "  RANGES is confounded, §53's `the drawn arm is pushed negative by unequal\n"
     "  dose` is a low-rep value rather than a property of the arm, and §59b's clause\n"
     "  5a was evaluated where that arm happens to sit near zero.\n"
     "  THE PRIMARY is the OLS slope of T1.RET.D's e1-e8 slot term on r over\n"
     "  r 96..287 -- 192 creatures no section has scored -- against a null slope of\n"
     "  zero, which is what exchangeable creatures must give. Buying LEVER ARM rather\n"
     "  than creatures is deliberate: a contrast against §53's archived constant is\n"
     "  capped at 2.75 SE by that constant's own SE however many creatures run, so\n"
     "  the first design proposed for this was unrunnable and was replaced BEFORE any\n"
     "  code existed. GATE A comes first and needs no statistics: the per-creature\n"
     "  dump prints `%a`, so this run and a second over a DIFFERENT range must agree\n"
     "  BITWISE on every overlapping creature. A single differing creature is a\n"
     "  harness defect touching every experiment, not a fact about this arm.\n"
     "  AIBABY_REPDRIFT_LO / _HI set the fresh range, _G0 and _ARM2 switch off the\n"
     "  transfer gate and the comparison arm for a Gate A half. Instrumentation only:\n"
     "  core/ untouched, no genome field, no RNG draw, the scorer is §59a's and the\n"
     "  session call is §53's argument for argument.\n"
     "  kRead: all four verdicts are results and the exit status encodes none of"},
    {"slotexp", 900000, Expect::kRead, Tier::kLong,
     "derived: §59b. THE TEST §58 NAMED AND §59a SIZED. Does the derived visual index\n"
     "  express a conditional lesson on §58's expression RAMP PLATEAU (e6-e7), where\n"
     "  §56 proves the index is clean AND §58 found the lesson has had time to land?\n"
     "  §53 read NULL pooled over a session whose first two eighths have no index at\n"
     "  all, and §58 read NULL over a window cut from §56's DEGENERACY profile --\n"
     "  which says where an assignment EXISTS, not where the lesson has LANDED, and\n"
     "  those differ by most of the window. The primary is T1.RET's e6-e7 slot term\n"
     "  against averaging's prediction A = (1 - 2w) x 0.1293 = +0.12280, read by §58's\n"
     "  five-way sw_classify REUSED AS CODE, with its A >= 4E refusal branch intact.\n"
     "  THE SAMPLE IS THE DESIGN'S FIRST CONSTRAINT: §59a's log carries this cell for\n"
     "  r = 0..35, so the answer is already known on those creatures, and rep seeds\n"
     "  are seed + r*7919. Every arm therefore runs r = 0..79 split into three roles\n"
     "  fixed in advance -- r < arch is ARCHIVE and feeds G0 alone, r >= 36 is the\n"
     "  PRIMARY (44 run to score the 40 §59a's formula asked for, since its n counts\n"
     "  creatures that SCORED), and the union is a secondary that says in the log that\n"
     "  it contains the discovery sample. G0 reproduces §53's whole-session table and\n"
     "  §58's phase windows -- thirteen windows, all four arms, four decimals\n"
     "  INCLUDING the SEs -- so a failure means this is a different experiment from\n"
     "  §53's and nothing below it is readable. Clause 5 reads BOTH label-destroyed\n"
     "  arms: T1.RET.D voids the primary if it clears +2E, and T1.ORACLE.D qualifies\n"
     "  it, which is §58's own unresolved caution promoted to a registered branch.\n"
     "  Five secondaries are declared before the run, the first of them AGAINST the\n"
     "  exciting outcome: averaging evaluated at the window-matched ceiling rather\n"
     "  than §53's pooled one. No core change, no new genome field, no RNG draw.\n"
     "  kRead: all five verdicts are results and the exit status encodes none of"},
    {"cpprobe", 600000, Expect::kGuard, Tier::kLong,
     "derived: two 300 s phases. Expected to FAIL, and the failure is the current\n"
     "  finding: its own positive control says 300 s of praise does not measurably\n"
     "  shift the observable, so the protocol cannot yet ask its question. This\n"
     "  flipping to PASS means someone made it teach, which is news"},

    {"m3", kDefaultMinimum, Expect::kOpen, Tier::kLong,
     "no requirement; G3 is the open milestone, so FAIL is the current answer"},
    // §82. Both return G-LIVE, which is a property of the DREAM GATE and not of
    // the creature's separation: PASS means the sleeping larynx reached the
    // sleeping ear on arms 1 and 2 and did not on arm 0. The separation contrast
    // they print is kOpen by nature and is read from the table, not the verdict.
    // Registered at 1,600,000 because first sleep is at ~1040 s and a shorter run
    // dreams not at all.
    {"dreamsmoke", 1600000, Expect::kPass, Tier::kLong,
     "G-LIVE only: the gate fires on arms 1 and 2 and not on arm 0. Three"
     " creatures cannot read a sign"},
    {"dreamprobe", 1600000, Expect::kPass, Tier::kLong,
     "G-LIVE only. The separation contrast is OPEN and is read from the paired"
     " table with its own SE, never from this verdict"},
    // §82 stage 1. PASS means it produced a readable paired contrast, NOT that
    // the creature deteriorated: the direction is two-tailed and lives in the
    // table. kOpen would be wrong here because a run with no usable creature is
    // a genuine failure of the instrument, not an open question.
    // §83 G-INTERO. PASS means the sawtooth gate held and a reading was formed;
    // the DIRECTION is two-tailed and lives in the table. On a genome with no
    // enteric module it reports structural zeros, which is the control.
    {"interoprobe", 300000, Expect::kPass, Tier::kFast,
     "PASS means r(hunger,time) stayed under 0.9 so the primary is identifiable"},
    {"sleepdecay", 1600000, Expect::kPass, Tier::kLong,
     "PASS means a readable paired before/after contrast on at least two"
     " creatures. The DIRECTION is two-tailed and is never read from the verdict"},
    // §84. PASS means every gate held and a reading was formed; the DIRECTION
    // is two-tailed and lives in the printed branch, never in the verdict.
    // 1680000 is samediff's own operating point: a shorter run never sleeps
    // and measures another creature (§81).
    {"facilprobe", 1680000, Expect::kPass, Tier::kLong,
     "PASS means the gates held on all three arms; the direction is two-tailed"
     " and read from the printed branch"},
    // §85. §84's three arms with the self-voice silenced, on fresh seeds.
    // Same verdict semantics: PASS is the gates, the reading is the branch.
    {"facilquiet", 1680000, Expect::kPass, Tier::kLong,
     "PASS means the gates held with the self-voice silenced; whether §84's"
     " membrane gain survives is read from the printed branch"},
    // §87 stage 2. Needs a genome with a `comparator` module; the shipped
    // genome has none, so it refuses there, and that refusal is the guard.
    {"comprobe", 1680000, Expect::kGuard, Tier::kLong,
     "§87 stage 2: the M6 ladder read at a comparator module. Run on"
     " dna/comparator.toml; refuses on a genome without one"},
    {"comnoise", 1680000, Expect::kGuard, Tier::kLong,
     "§87 stage 3: a noise ladder on the comparator, with and without the"
     " dose. Run on dna/comparator.toml; refuses on a genome without one"},
    {"comquiet", 1680000, Expect::kGuard, Tier::kLong,
     "§88: the noiseless comparator under a relation criterion fixed before the"
     " run. Run on dna/comparator.toml; refuses on a genome without one"},
    {"comcount", 1680000, Expect::kGuard, Tier::kLong,
     "§89: is the comparator's relation a 1-D population count? Run on"
     " dna/comparator.toml; refuses on a genome without one"},
    {"novpre", 1680000, Expect::kGuard, Tier::kLong,
     "§90 stage 0: prices the novelty-answer readout on arm C; its numbers are"
     " never results. Run on dna/comparator.toml; refuses on a genome without one"},
    {"novans", 1680000, Expect::kGuard, Tier::kLong,
     "§90 stage 1: does the creature answer a new word differently from a repeat?"
     " Run on dna/comparator_wired.toml from the repo root; refuses otherwise"},
    {"novonset", 1680000, Expect::kGuard, Tier::kLong,
     "§91: does the creature answer a new word SOONER? Onset latency and the"
     " 0-200 ms answer. Run on dna/comparator_wired.toml from the repo root"},
    {"shipcost", 1680000, Expect::kGuard, Tier::kLong,
     "§92 stage 2: what shipping the comparator costs — sleep onset, asleep"
     " fraction and the answer, default vs candidate. Run on dna/comparator_ship.toml"},
    {"shipcost_op", 1680000, Expect::kGuard, Tier::kLong,
     "§94 -> §92 stage 2: the same price, on the operating-point candidate."
     " Run on dna/comparator_op.toml"},
    {"calseedspre", 120000, Expect::kGuard, Tier::kLong,
     "§95 stage 0: SD(P - D) of calibrate's free-running rates on 24 disjoint seeds, and"
     " the n stage 1 runs at. Its numbers are never results. Run on dna/comparator_op.toml"},
    {"calseeds", 120000, Expect::kGuard, Tier::kLong,
     "§95 stage 1: is the candidate's calibrate failure a shift or a draw? Seed-paired"
     " free-running rates, margin 0.10 Hz. Run on dna/comparator_op.toml"},
    {"calmean", 120000, Expect::kGuard, Tier::kLong,
     "§96: a seed-mean calibrate on 96 held-out seeds, margin verdict against +-0.25 Hz."
     " Reported, not gated; any genome"},
    {"calmeanfresh", 120000, Expect::kGuard, Tier::kLong,
     "§97 stage 1: calmean on FRESH held-out seeds r = 3000..3095. Any genome"},
    {"calderive", 120000, Expect::kGuard, Tier::kManual,
     "§97 stage 0: seed-mean targets by fixed-point iteration on 768 derivation seeds;"
     " writes dna/default_seedmean.toml. Run on dna/default.toml"},
    {"echopowpre", 900000, Expect::kGuard, Tier::kManual,
     "§97 stage 3b, stage 0: G-REPRO on r 0-4, SD of the paired echo difference on 24"
     " pairs, and the n stage 1 runs at. Never results. Run on dna/default.toml"},
    {"echopow", 900000, Expect::kGuard, Tier::kManual,
     "§97 stage 3b: the calibration echo, D against C, paired, margin 0.025, two"
     " protocols. Run on dna/default.toml"},
    {"g2condpowpre", 3400000, Expect::kRead, Tier::kManual,
     "§98 stage 0 pre-flight: g2cond on 12 seeds (r 0-11), echo term removed; the"
     " SD of L and the cost per session fix stage 0's n. Never results"},
    {"g2condpow", 3400000, Expect::kRead, Tier::kManual,
     "§98 stage 0: g2cond at power on fresh seeds r 5000+, L = (heard+swap)/2 -"
     " random paired on seed, margin 0.05, two-tailed"},
    {"g2poolpre", 3400000, Expect::kRead, Tier::kManual,
     "§98 stage 1 pre-flight: g2cond's random arm on r 0-11 with a read-only tap;"
     " G-REPRO proves the tap changes nothing, the SD fixes n. Never results"},
    {"g2pool", 3400000, Expect::kRead, Tier::kManual,
     "§98 stage 1: is the heard word on the F1 group's plastic afferents (vocal"
     " outside F1) at action time? PRESENT/WEAK/ABSENT against M1b's 0.75"},
    {"g2mixpre", 3400000, Expect::kGuard, Tier::kManual,
     "§98 stage 1b pre-flight: six reservoir doses on r 0-11, a registered rule picks"
     " one and n. Never results. Run on dna/mixing.toml"},
    {"g2mix", 3400000, Expect::kGuard, Tier::kManual,
     "§98 stage 1b: does a read-only reservoir hold the word to action time? W_mix"
     " and D vs the baseline dose, paired. Run on dna/mixing.toml"},
    {"g2s2pre", 3400000, Expect::kGuard, Tier::kManual,
     "§98 stage 2 pre-flight: reservoir -> vocal tract plastic, g2cond x {base, L300W24}"
     " on r 0-11; SD fixes n. Never results. Run on dna/stage2.toml"},
    {"g2s2", 3400000, Expect::kGuard, Tier::kManual,
     "§98 stage 2: with the word held to the act, is the map learned? L(dose) paired,"
     " D_L vs base, word reward share (Fremaux 2010). Run on dna/stage2.toml"},
    {"pwbpre", 3400000, Expect::kGuard, Tier::kManual,
     "§99 DRAFT pre-flight: praise centred {global, perword} x g2cond at stage 2's dose,"
     " G-INERT/G-CENTRE, SD fixes n. Refuses at full length until registered. dna/stage2.toml"},
    {"pwb", 3400000, Expect::kGuard, Tier::kManual,
     "§99 DRAFT: centred per word (an oracle), is the map learned? L(perword), D_B vs global."
     " Refuses at full length until registered. Run on dna/stage2.toml"},
    {"g2nullpre", 3400000, Expect::kGuard, Tier::kManual,
     "§100 pre-flight: stage 2's design on the FIXED random draw, r 0-11; G-DRAW, G-INERT vs"
     " g2s2pre's rows, paired random new-old; SD fixes n. Never results. dna/stage2.toml"},
    {"g2null", 3400000, Expect::kGuard, Tier::kManual,
     "§100: stage 2's question against a true null. L(dose) paired, D_L, L(base), fresh r"
     " 10000+. Refuses until kS100N is set. Run on dna/stage2.toml"},
    {"g2nullread", 1, Expect::kGuard, Tier::kManual,
     "§100's registered reading driven through every branch on synthetic summaries; no"
     " session runs. PASS iff each case takes the path the ROADMAP table names"},
    {"g2centrepre", 3400000, Expect::kGuard, Tier::kManual,
     "§101 DRAFT pre-flight: praise centred {global, perword} on the FIXED draw, r 0-11;"
     " G-DRAW, G-INERT vs g2nullpre (48 values), G-CENTRE; SD(D_B) fixes n. Refuses at full"
     " length until registered. dna/stage2.toml"},
    {"g2centre", 3400000, Expect::kGuard, Tier::kManual,
     "§101 DRAFT: does a per-word baseline (an oracle) change what is learned? D_B paired,"
     " L(perword), fresh r 11000+. Refuses at full length until registered. dna/stage2.toml"},
    {"g2centreread", 1, Expect::kGuard, Tier::kManual,
     "§101's draft reading driven through every branch on synthetic summaries; no session"
     " runs. PASS iff each case takes the path the ROADMAP table names"},
    {"g2tractpre", 3400000, Expect::kGuard, Tier::kManual,
     "§102 DRAFT pre-flight: mixing -> vocal tract {plastic, frozen} at the base dose, r 0-11;"
     " G-DRAW, G-INERT vs g2nullpre's base rows (48 values), G-FREEZE (kernel counters);"
     " SD(D_T) fixes n. Refuses at full length until registered. dna/stage2.toml"},
    {"g2tract", 3400000, Expect::kGuard, Tier::kManual,
     "§102 DRAFT: does the plastic tract carry the learning without a hold? D_T paired,"
     " margin 0.025, L(frozen), fresh r 12000+. Refuses at full length until registered."
     " dna/stage2.toml"},
    {"g2tractread", 1, Expect::kGuard, Tier::kManual,
     "§102's draft reading driven through every branch on synthetic summaries; no session"
     " runs. PASS iff each case takes the path the ROADMAP table names"},
    {"g2ctractpre", 3400000, Expect::kGuard, Tier::kManual,
     "§103 DRAFT pre-flight: tract {plastic, frozen} in the PER-WORD-CENTRED dose creature,"
     " r 0-11; G-DRAW, G-INERT vs §101's pre-flight perword rows (48 values), G-FREEZE,"
     " G-CENTRE and G-HOLD on both arms; SD(D_C) fixes n. Refuses at full length until"
     " registered (only if §101 reads HELPS). dna/stage2.toml"},
    {"g2ctract", 3400000, Expect::kGuard, Tier::kManual,
     "§103 DRAFT: in the centred creature, does the tract carry the learning? D_C paired,"
     " margin half of §101's L(perword) (floor 0.025), fresh r 13000+. Refuses at full length"
     " until registered. dna/stage2.toml"},
    {"g2ctractread", 1, Expect::kGuard, Tier::kManual,
     "§103's margin rule on constructed L(perword) values, then its draft reading through"
     " every branch on synthetic summaries; no session runs. PASS iff each takes the"
     " registered path"},
    {"g2criticpre", 3400000, Expect::kGuard, Tier::kManual,
     "§104 DRAFT pre-flight: praise centred {global, critic} at L300W24, r 0-11; the critic is"
     " NLMS on auditory's spikes during the word, no label. G-DRAW, G-INERT (the global arm vs"
     " §101's pre-flight global rows, 48 values), G-CRITIC, G-LEAK; SD(D_K) fixes n. Refuses at"
     " full length until registered (only if §101 reads HELPS). dna/stage2.toml"},
    {"g2critic", 3400000, Expect::kGuard, Tier::kManual,
     "§104 DRAFT: can the creature's own ear replace §101's oracle? D_K = L(critic) - L(global)"
     " paired, margin 0.05, fresh r 14000+. Refuses at full length until registered."
     " dna/stage2.toml"},
    {"g2criticread", 1, Expect::kGuard, Tier::kManual,
     "§104's critic nesting identities (perfect separation = §101's per-word rule, silence ="
     " a global EMA at alpha/2) to 1e-12, the draft's power table, then every reading branch;"
     " no session runs. PASS iff each check passes"},
    {"g2shippre", 3400000, Expect::kGuard, Tier::kManual,
     "§106 DRAFT pre-flight: praise {off = the shipped praise path, perword = §101's oracle} at"
     " L300W24, r 0-11. G-DRAW, G-INERT (off vs g2nullpre's dose rows and perword vs §101's"
     " pre-flight perword rows, 96 values), G-CENTRE (b) (off delivers raw exactly); SD(D_P)"
     " fixes n. Refuses at full length until registered. dna/stage2.toml"},
    {"g2ship", 3400000, Expect::kGuard, Tier::kManual,
     "§106 DRAFT: does per-word praise beat the shipped praise path? D_P = L(perword) - L(off)"
     " paired, margin 0.05, no secondary, fresh r 16000+. Refuses at full length until"
     " registered. dna/stage2.toml"},
    {"g2shipread", 1, Expect::kGuard, Tier::kManual,
     "§106's reading through every branch on synthetic summaries, G-CENTRE (b) on forged rows"
     " (its FAIL branch, NaN and vacuity), and the draft's power table recomputed; no session"
     " runs. PASS iff each check passes"},
    {"g2ctxpre", 3400000, Expect::kGuard, Tier::kManual,
     "§109 pre-flight (registered 2026-12-05): g2cond's contingency on the shipped genome, {off,"
     " ctx = context_slots 2 + context_source 4 (the ear's rate-EMA index)}, r 0-11, AMENDED to"
     " the within-pair word shuffle. G-PATCH, G-DRAW, G-ORDER, G-PRESENT, G-INDEX (held-out"
     " slot->word agreement in each of 4 pair cells); SD(D_C) fixes n. dna/default.toml"},
    {"g2ctx", 3400000, Expect::kGuard, Tier::kManual,
     "§109 (registered 2026-12-05): does praise teach a word-dependent response when the ear"
     " supplies the context? Within-pair word shuffle (amended). D_C = L(ctx) - L(off) paired,"
     " margin 0.05, fresh r 30000+. Refuses"
     " until kS109N is set by the pre-flight's rule. dna/default.toml"},
    {"g2ctxread", 1, Expect::kGuard, Tier::kManual,
     "§109's G-INDEX score on forged counts (chance, monopoly, flipped and reversed maps,"
     " unmapped slots, vacuity; by cell: current-word, alternating and previous-word indexes,"
     " empty cells; gc_label) and every reading branch on synthetic summaries; no session"
     " runs. PASS iff each check passes"},
    {"d2count", 3400000, Expect::kRead, Tier::kManual,
     "D2 draft's desk count (read-only, unregistered): the arcuate's plastic synapses and each"
     " context's assembly share (a rate() proxy for the private prototypes) on §109's ctx"
     " creature, 3 seeds, against the bias table's per-context parameters. dna/default.toml"},
    {"criticinert", 900000, Expect::kGuard, Tier::kManual,
     "§107 A2, behind a flag: a creature never praised, through a sleep with replay, with the"
     " kernel critic's switch (neuromod.pad) off and on. Network state hash and reward state"
     " bit-identical at 5 checkpoints; a sabotage arm (one praise of 0.01) must differ. VACUOUS"
     " until §105's critic is built. dna/default.toml"},
    {"criticspot", 300000, Expect::kGuard, Tier::kManual,
     "§107 A3, behind a flag: turntake (M1d), imitate (M1b), samediff (M6), which never call"
     " praise(), with the switch off and on; stdout captured in-process, byte-identical."
     " VACUOUS until §105's critic is built. dna/default.toml"},
    {"criticreplay", 900000, Expect::kGuard, Tier::kManual,
     "§107 B-REPLAY, behind a flag: a praised creature through its first sleep, switch off,"
     " on, and sabotage. R1: the critic's bouts and ear do not move asleep. R2: a bit-exact"
     " ledger of every write into the reward channel balances at every cash-in, and every"
     " replayed slot is what was recorded. The sabotage arm must fail both. dna/default.toml"},
    {"critbatpre", 3400000, Expect::kGuard, Tier::kManual,
     "§107 DRAFT pre-flight: A2, A3, then class B (g2, teachsound, vocallearn, retain, g4,"
     " snapshot) on 6 seeds per row, critic off/on; prices n per row from SD(Delta), or the"
     " decorrelated bound while the switch is dead. Refuses at full length until registered."
     " dna/default.toml"},
    {"critbat", 3400000, Expect::kGuard, Tier::kManual,
     "§107 DRAFT: the shipping battery. Paired non-inferiority (Lo > -0.25 x the OFF effect)"
     " on every class-B row, an intersection-union gate; G-REACH VOIDs while the switch is"
     " dead. Refuses at full length until registered. dna/default.toml"},
    {"critbatread", 1, Expect::kGuard, Tier::kManual,
     "§107's machinery as unit tests: the switch's byte offset, the in-process capture, the"
     " byte comparator, every reading branch on forged rows, and the power arithmetic. No"
     " creature is raised. PASS iff each check passes"},
    {"eibatpre", 3400000, Expect::kRead, Tier::kManual,
     "§110 Stage 1 pre-flight (REGISTERED 2026-12-07): the ear-index ship battery. G-GENOME,"
     " G-ARM (ON == results/n110-candidate.toml byte for byte), G-FIDELITY (quietecho's shipped"
     " cell reproduces the §80 row), then nine rows (§107's six, turntake, imitate, quietecho)"
     " on 6 seeds per row, index off/on; prices n per row at P(NI | 0) >= 0.98. Its Delta are"
     " never read. dna/default.toml"},
    {"eibat", 3400000, Expect::kRead, Tier::kManual,
     "§110 Stage 1: paired non-inferiority (Lo > -0.25 x the OFF effect) on nine rows, the"
     " ear index off/on, intersection-union. Refuses until kS110N is set from eibatpre at the"
     " owner's call. dna/default.toml"},
    {"eibatread", 1, Expect::kRead, Tier::kManual,
     "§110 Stage 1's logic as unit tests: the arm's bytes, G-ARM against the real candidate and"
     " one-byte forgeries, every reading branch on forged rows, the 0.98 rung arithmetic and its"
     " edge. No creature is raised. PASS iff each check passes"},
    {"eibatreprice", 3400000, Expect::kRead, Tier::kManual,
     "§110 re-pricing (REGISTERED 2026-12-07) on the TABLE candidate"
     " (results/n110-candidate.toml): teachsound and retain on 12 paired seeds, r = 41000 +"
     " 100 x row + i; G-GENOME, G-ARM, G-REPRO (i = 0..5 reproduce the amended pre-flight's"
     " OFF and ON), G-REACH, completeness; prices n on {12..768}. Its Delta are never"
     " printed or read. Runs only if §111's measurement reads other than BETTER CANDIDATE"
     " or VOID. dna/default.toml"},
    {"eibatrepricefac", 3400000, Expect::kRead, Tier::kManual,
     "§110 re-pricing (REGISTERED 2026-12-07) on the FACTORED candidate"
     " (results/n111-factored.toml): as eibatreprice, but G-REPRO checks the 12 OFF values"
     " only (ON is new by construction). Runs only if §111's measurement reads BETTER"
     " CANDIDATE. dna/default.toml"},
    {"eibatreprice7", 3400000, Expect::kRead, Tier::kManual,
     "§110 re-pricing of the seven rows (REGISTERED 2026-12-10, the owner's go) on the"
     " FACTORED candidate (results/n111-factored.toml): g2, vocallearn, g4, snapshot (exact,"
     " no n rule), turntake, imitate, quietecho on 12 paired seeds, r = 41000 + 100 x row +"
     " i; G-GENOME, G-ARM, G-REPRO (OFF on i = 0..5 against the amended pre-flight),"
     " G-REACH, completeness, snapshot OFF; prices n on {12..192}. Its Delta are never"
     " printed or read. dna/default.toml"},
    {"eibatfid", 5600000, Expect::kPass, Tier::kManual,
     "§110 amendment check: one retain OFF cell (r 41300) on the fixed binary must reproduce"
     " the VOID pre-flight's OFF value +0.1847 exactly, or nothing is re-run."
     " dna/default.toml"},
    {"g2facpre", 3400000, Expect::kRead, Tier::kManual,
     "§111 pre-flight (registered 2026-12-07): g2cond on §109's frame (fixed draw, within-pair"
     " shuffle) with three arms paired on seed, off | table (slots 2, source 4) | factored"
     " (+ consolidate.pad 1), r 0-11. G-GENOME, G-ARM, G-PATCH, G-DRAW, G-INERT-109 (off and"
     " table reproduce §109's amended pre-flight, parsed from its log), G-ORDER, G-PRESENT,"
     " G-INDEX by cell per index arm, G-N, G-POS, G-SPLIT. Prices n for both primaries; its"
     " D_F, R and L are never results. dna/default.toml"},
    {"g2fac", 3400000, Expect::kRead, Tier::kManual,
     "§111 (registered 2026-12-07): P1 D_F = L(factored) - L(off) MATERIAL, P2 R ="
     " fixedG2(factored) - fixedG2(table) RECOVERS; joint VOID / BETTER CANDIDATE / TRADE NOT"
     " WORTH IT / NO GAIN / NOT A CANDIDATE. Fresh r 70000+. Refuses until kS111N is set by the"
     " owner's go. dna/default.toml"},
    {"g2facread", 1, Expect::kPass, Tier::kManual,
     "§111's logic as unit tests: the three arms' bytes, G-ARM on the real files and one-byte"
     " forgeries, the G-INERT-109 log parser on forged and real logs, every reading branch,"
     " and the n rule's rung edges. No creature is raised. PASS iff each check passes"},
    {"probe2tau", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 2 (exploration track, not a result): §109's frame, index on, gate 0; the index"
     " feature's time constant: control = rate_ema_ (1000 ms) vs ctx_feat_tau_ms 300 and 3000 (a"
     " context-only EMA), paired on r 90100-90111. Prints L, agreement, occupancy, agree+occ and"
     " correct-slot fraction by word x window half. No gates, no verdict. dna/default.toml"},
    {"probe3slots", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 3 (exploration track, not a result): §109's frame, index on, gate 0, FACTORED cash-in on every arm (the note's BETTER clause; §111 read BETTER 2026-12-10);"
     " context_slots 2 (control) vs 3 and 4, paired on r 90200-90211. Prints L, fixedG2,"
     " held-out agreement, live slots (the vacuity column), slot shares, each word's stray"
     " share and correct-slot fraction by word x window half. No gates, no verdict; exits"
     " non-zero only on its own tap self-check. dna/default.toml"},
    {"probe4soft", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 4 (exploration track, not a result): §109's frame, index on, source 4, gate 0,"
     " 2 slots; ctx_param 0 (the table + factored, control: the note's BETTER clause) vs 2 (soft index, D_eff 1) and 3 (soft,"
     " D_eff D), paired on r 90300-90311. Prints L, fixedG2, agreement, word 1's stray share,"
     " the soft-live share and max-p (the vacuity columns), and the right word's slot's"
     " responsibility when the argmax is right and when it is wrong. No gates, no verdict;"
     " exits non-zero only on its own checks (tap self-check, argmax, soft liveness, table"
     " untouched). dna/default.toml"},
    {"probe5row", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 5 (exploration track, not a result): §109's frame, index on, source 4, gate 0,"
     " 2 slots; ctx_param 5 (the table with the per-row traces kept as an instrument, control)"
     " vs 4 (per-row cash-in: each row takes the trace of the perturbations delivered while"
     " it was expressed), paired on r 90400-90411. Prints L, fixedG2, agreement, word 1's"
     " stray share, and the mismatch share (unweighted and |r|-weighted). No gates, no"
     " verdict; exits non-zero only on its own checks (traces live, trace split sums to"
     " perturb_, control never cashes in per row, per-row arm does). dna/default.toml"},
    {"probe7collapse", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 7 (exploration track, not a result): the collapse census. §109's frame, index on,"
     " source 4, gate 0, 2 slots, FACTORED cash-in (probe 6's control arm). Stage A: r"
     " 90600-90799, mode 0; a read-only tap records every 50 trials each slot's share of"
     " present ticks, per-slot wins (first presence and first window with both slots live as markers). Stage B: each collapser (held-out"
     " occupancy >= 0.99) and the next non-collapsing seed in modes 1-3. No gates, no verdict;"
     " exits non-zero only if the tap saw no window or no seed had both slots live."
     " dna/default.toml"},
    {"probe8seed", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 8 PART 0 (exploration track, not a result): why the minority slot is lost. Probe 7's"
     " creature, mode 0, on collapsers r 90507 90687 90758 90776 and matched r 90508 90688 90759"
     " 90777; a read-only tap logs every episode in trials 0-249 (winner, |x|^2 rebuilt from the"
     " prototype update, raw distances, dscale) through the kernel's read-only ctx_proto accessors."
     " Identity against probe 7's six mode-0 rows first; then the draft's branches RAMP / STRANDED"
     " NOT RAMP / NOT STRANDED / MIXED. Exits non-zero if identity fails or the log is dead."
     " dna/default.toml"},
    {"probe9level", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 9 (exploration track, not a result): the level account, read-only, no fix arm."
     " Probe 8's creature, session, seeds and tap (with its bit-exact self-check), plus each"
     " commit's x and prototypes, episode start and word. Stops on identity (probe 7's rows,"
     " Part 0's table lines byte for byte), the self-check or the decomposition check; then Q1"
     " (split along the drive), Q2 (collapsers' minority left behind by level), Q3 (level vs"
     " word, label-permuted control), each with the draft's branches. dna/default.toml"},
    {"probe10split", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 10 (exploration track, not a result): Stage 1's vocallearn harm split into the"
     " index's presence and where the cash-in lands. Arms off / shared (consolidate.pad 2, a"
     " probe switch: index runs, whole step to bias_) / factored (Stage 1's ON) / table"
     " (§109's candidate), 12 pairs r 91000-91011, through Stage 1's own row function. Stops"
     " on G-GENOME, G-ARM, pad 2's guards, identity (Stage 1's r 44000 pair), S0 (off vs"
     " shared bit-identical spike hash; VACUOUS stops) and liveness; then I = shared - off,"
     " C = factored - shared, labels ROUTING / INDEX / BOTH / NEITHER RESOLVED; occupancy"
     " printed only. dna/default.toml"},
    {"probe11centre", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 11 (exploration track, not a result): the centred cash-in (consolidate.pad 3, a"
     " probe switch: the row takes half of the step's deviation from a per-neuron running"
     " mean, bias_ the rest). Arms off / factored (Stage 1's ON) / centred; vocallearn on r"
     " 92000-92011 (the cost) and the g2 cell's L and fixedG2 on r 92100-92111 (the benefit)."
     " Stops on G-GENOME, G-ARM, pad 3's guards, identity (probe 10's r 91000 pair), S0"
     " (centred at alpha 0 bit-identical to factored; live centred must differ), G-TAU and"
     " liveness; labels RECOVERS / PARTLY / NO RECOVERY SHOWN / WORSE and KEEPS / LOWER /"
     " HIGHER / LOSES. dna/default.toml"},
    {"probe12fixed", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 12 (exploration track, not a result): fixedG2 as the primary. Probe 11's arms"
     " off / factored / centred, the g2 cell's fixed mode only, fresh r 93000-93011;"
     " F = fixedG2(centred) - fixedG2(factored), labels FIXED UP / FIXED DOWN / NOT SHOWN /"
     " NO EVIDENCE at 2 SE two-tailed. Stops on G-GENOME, G-ARM, identity (probe 11's"
     " r 92100 mode-0 sessions), G-TAU and liveness. dna/default.toml"},
    {"probe13leak", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 13 (exploration track, not a result): the difference leak (consolidate.pad 4/5,"
     " probe switches: the factored cash-in, then every row pulled toward the rows' mean by"
     " lambda 1/100 or 1/100,000). Arms off / factored / leakS / leakE on vocallearn r"
     " 94000-94011; factored / leakE on the g2 cell r 94100-94111. Stops on G-GENOME, G-ARM,"
     " guards, identity (probe 11's vocallearn r 92000), S0 (leakE at lambda 0 bit-identical"
     " to factored; live leak arms must differ), G-DOSE and liveness; labels DIVERGENCE"
     " CARRIES SOME / NOT SHOWN / WORSE, RECOVERS / NO RECOVERY SHOWN / WORSE, and KEEPS /"
     " LOWER / HIGHER / LOSES. dna/default.toml"},
    {"probe14leak", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 14 (exploration track, not a result): a weaker difference leak (consolidate.pad"
     " 6, a probe switch: the factored cash-in, then every row pulled toward the rows' mean"
     " by lambda 3e-6). Arms factored / leakW on vocallearn r 95000-95011 and on the g2 cell"
     " r 95100-95111. Stops on G-GENOME, G-ARM, guards, identity (probe 13's vocallearn r"
     " 94000, factored and leakE), S0 (leakW at lambda 0 bit-identical to factored; live leakW"
     " must differ), G-DOSE and liveness; labels RECOVERS / NO RECOVERY SHOWN / WORSE, KEEPS"
     " / LOWER / HIGHER / LOSES, and NEARER SNR / NEARER SIZE / NOT SEPARATED / NEITHER."
     " dna/default.toml"},
    {"probe15readout", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 15 (exploration track, not a result): a calibration of vocallearn's readout."
     " Arms off / factored / leakS on r 96000-96011; five readouts (V0 shipped, V1 fixed"
     " alone, V2 log form, V3 fit over tenths, V4 fit fixed alone; D the yoke alone,"
     " diagnostic) scored on the same sessions against A = factored - off and B = leakS -"
     " factored. Stops on G-GENOME, G-ARM, identity (probe 13's r 94000 as V0), liveness"
     " and CALIBRATION SIGN; labels READOUT FOUND / NO BETTER READOUT. dna/default.toml"},
    {"probe16split", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 16 (exploration track, not a result): the evidence-gated split (consolidate.pad"
     " 7): the row takes g/2 of each step, g the creature's own pooled split-half reliability"
     " (Spearman-Brown, positive part) of its steps' word-dependence. Arms off / factored /"
     " eb on vocallearn r 97000-97011; factored / eb on the g2 cell r 97100-97111. Stops on"
     " G-GENOME, G-ARM, guards, identity (probe 13's r 94000, off and factored), S0 (g forced"
     " 1 == factored, g forced 0 == off, bit for bit) and liveness; prints g by quarter;"
     " labels RECOVERS / NO RECOVERY SHOWN / WORSE, COST REMAINS / NO COST SHOWN / ABOVE OFF,"
     " KEEPS / LOWER / HIGHER / LOSES, and BOTH / A TRADE / NEITHER. dna/default.toml"},
    {"probe17fixed", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 17 (exploration track, not a result): probe 16's control. The fixed arm is the eb"
     " genome (pad 7) with g forced to 0.112 (row share 0.056, the pooled session mean of"
     " probe 16's g), on probe 16's seeds, paired against its printed per-seed values. Stops"
     " on G-GENOME, G-ARM, identity (probe 16's r 97000 and r 97100 re-run), FORCE and"
     " liveness; labels FIXED HIGHER / FIXED LOWER / NO DIFFERENCE SHOWN per row, and SAME"
     " PATTERN / EVIDENCE CARRIES SOME / FIXED BETTER / ANOTHER POINT. dna/default.toml"},
    {"probe18ladder", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 18 (exploration track, not a result): the share ladder. Fixed row shares rho"
     " 0.028 / 0.056 / 0.112 (probe 17's branch, g forced to 2 rho) with off and factored"
     " anchors on vocallearn r 98000-98011, and the shares on the g2 cell r 98100-98111. Stops"
     " on G-GENOME, G-ARM, identity (probes 16-17 re-run), FORCE, liveness and the positive"
     " control (factored - off below 0); labels per share COST SHOWN / NO COST SHOWN / ABOVE"
     " OFF, CHEAPER / DEARER THAN HALF / NOT BOUNDED, KEEPS / NOT SHOWN ABOVE ZERO / BELOW"
     " ZERO, and A SHARE KEEPS L CHEAPLY / NONE SHOWN. dna/default.toml"},
    {"probe19upper", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 19 (exploration track, not a result): the upper share ladder. Fixed row shares"
     " rho 0.168 / 0.224 / 0.336 (probe 17-18's branch, g forced to 2 rho) with off and"
     " factored anchors on vocallearn r 99000-99011, and the shares and factored on the g2"
     " cell r 99100-99111. Stops on G-GENOME, G-ARM, identity (probe 18 re-run), FORCE,"
     " liveness and two positive controls (factored - off below 0; L(factored) above 0);"
     " labels per share COST SHOWN / NO COST SHOWN / ABOVE OFF, CHEAPER / DEARER THAN HALF /"
     " NOT BOUNDED, MORE / LESS THAN HALF / NOT BOUNDED (L against half of factored's), and"
     " ABOVE THE STRAIGHT LINE / NONE SHOWN. dna/default.toml"},
    {"probe20sep", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 20 (exploration track, not a result): the separation instrument. Routing held"
     " fixed (pad 7, g forced to 0 = shared or 0.224 = share 0.112); per unit S2 (the reliable"
     " word-specific fraction of the creature's own steps), S1 (eta^2 of the cash-in reward by"
     " slot) and S0 (probe 16's g), on g2 modes 0-3 and vocallearn, r 96100-96111. Stops on"
     " G-GENOME, G-ARM, a planted SELF-TEST, identity (probe 18 re-run; forced 0 == pad 2"
     " spike for spike), FORCE and liveness; labels SEPARATES / REVERSED / NOT SHOWN per"
     " statistic and route, and A STATISTIC SEPARATES / NONE SHOWN. dna/default.toml"},
    {"rowsharechk", 3400000, Expect::kPass, Tier::kManual,
     "DNA v86 build checks for the fixed row share ([consolidation] row_share, pad 8): the"
     " shipped genome untouched, the two test genomes (results/n112-share0112/0168.toml)"
     " against the patched arms byte for byte, the kernel's and the loader's refusals beside"
     " controls, pinned creatures equal to the forced pad-7 branch bit for bit, an exact"
     " snapshot round trip, and at full length probe 18's and 19's share rows to the digit"
     " plus pad 8 == forced pad 7 spike for spike. Reads no learning. dna/default.toml"},
    {"s112share", 3400000, Expect::kRead, Tier::kManual,
     "§112 (registered 2026-12-15, ship track): the fixed row share 0.168 (genome field, pad"
     " 8) against off and factored. vocallearn r 72000-72099 (three arms), the g2 cell r"
     " 72200-72299 (share, factored). Stops on G-GENOME, G-ARM, identity (probe 19's rows),"
     " liveness and branch, G-N; P1 B CHEAPER / DEARER THAN HALF / NOT BOUNDED, P2 K MORE /"
     " LESS THAN HALF / NOT BOUNDED; VOID / NOT SHOWN / NOT A CANDIDATE AT 0.168 / A SHARE"
     " CANDIDATE. dna/default.toml"},
    {"s112read", 1, Expect::kPass, Tier::kManual,
     "§112's labels and reading order as unit tests, plus the n rule's arithmetic. No"
     " creature runs. dna/default.toml"},
    {"s113price", 3400000, Expect::kRead, Tier::kManual,
     "§113 step B (ship track): every §110 row re-priced at 12 pairs (r 41000 + 100 row + i)"
     " on the share candidate results/n112-share0168.toml; G-GENOME, G-ARM, G-REPRO (OFF vs"
     " the amended pre-flight), G-REACH, completeness, snapshot OFF; n by the extended ladder"
     " {12..768}; VOID / PRICED / ONE OR MORE UNPRICEABLE, and the Stage 1 cost against the"
     " owner's 48 h cap. No Delta read. dna/default.toml"},
    {"s113bat", 3400000, Expect::kRead, Tier::kManual,
     "§113 step C (ship track): §110 Stage 1 on the share candidate, fresh r 60000 + 1000 row"
     " + i, n from step B (refuses until kS113N is set), read by the learning-row rule"
     " (453fc37): VOID / HARMS / NOT SHOWN SAFE / STAGE 1 NON-INFERIOR with any priced costs."
     " dna/default.toml"},
    {"s113read", 1, Expect::kPass, Tier::kManual,
     "§113's learning-row rule as unit tests: the row set, each label at its boundaries, guard"
     " and exact rows unchanged, whole readings, a row moved to Stage 2, and the old rule"
     " untouched. No creature runs. dna/default.toml"},
    {"probe21crit", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 21 (exploration track, not a result): the critical period. Context presence held"
     " false before an onset age T (experiment-only switch), the plain table after it; T1"
     " 677,600 (g2's baseline end) and T2 1,355,200, with off and table anchors on vocallearn"
     " r 95500-95511, and table / T1 / T2 on the g2 cell r 95600-95611. Stops on G-GENOME,"
     " G-ARM, identity (probes 10/18 and §111 re-run), GATE, liveness and the positive control"
     " (table - off below 0); labels per onset RECOVERS, COST SHOWN, CHEAPER THAN HALF, KEEPS,"
     " MORE THAN HALF, and AN ONSET KEEPS L CHEAPLY / NONE SHOWN. dna/default.toml"},
    {"probe22zero", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 22 (exploration track, not a result): the zero-sum row. Under the plain table the"
     " shared bias takes each step whole, the active row +rho*v and the other -rho*v"
     " (experiment-only switch). Arms off / factored / Z25 / Z50 on vocallearn r 95700-95711,"
     " factored / Z25 / Z50 on the g2 cell r 95800-95811. Stops on G-GENOME, G-ARM, identity"
     " (probes 18/21 and §111 re-run), S0 (rho 0 == pad 2 at every block hash), ZERO-SUM,"
     " liveness and the positive control (factored - off below 0); labels per arm RECOVERS,"
     " COST SHOWN, KEEPS, MORE THAN HALF, and A ZERO-SUM ROW KEEPS L CHEAPER THAN FACTORED /"
     " NONE SHOWN. dna/default.toml"},
    {"probe23vs", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 23 (exploration track, not a result): zero-sum against the parked share. Probe"
     " 22's experiment-only zero-sum row at rho 0.25 and 0.125 against the fixed share 0.168"
     " (results/n112-share0168.toml); vocallearn r 95900-95911 (off / factored / share / Z25 /"
     " Z12.5) and the g2 cell r 96300-96311 (share / Z25 / Z12.5). Stops on G-GENOME, G-ARM,"
     " identity (probes 19/22 re-run), ZERO-SUM, liveness and the positive control (factored -"
     " off below 0); P = Z - share on a margin of 0.25 x OFF (BETTER / WITHIN MARGIN / WORSE /"
     " NOT BOUNDED), M = L(Z) - L(share) (MORE / LESS / NOT SHOWN), and ZERO-SUM BEATS THE"
     " PARKED SHARE / NONE SHOWN. dna/default.toml"},
    {"s115census", 3400000, Expect::kRead, Tier::kManual,
     "§115 step 2 (ship track; ROADMAP \"§115 STEP 2 REGISTERED\"): share + REPL"
     " (results/n115-share0168-repl1096.toml, the field at M 1096) against the parked share"
     " 0.168 on fresh r 76000-76499. Mode 0: share + REPL on all 500, the share where it fired"
     " plus 14 silent seeds; modes 1-3, both arms, on fired U MISSED. Stops on G-GENOME, G-ARM,"
     " IDENTITY (r 99100 fixedG2 +0.2651), INERT + PREFIX (modes 0-3), LIVENESS / G-N (495)."
     " P1 FEWER / MORE COLLAPSES (exact two-sided sign test), P2 WORDS RETURN / WORSE (dL on the"
     " share collapsers, 2 SE), the healthy guard G; VOID / TOO FEW COLLAPSERS TO READ / NOT A"
     " BETTER CANDIDATE / A BETTER CANDIDATE THAN THE SHARE / NOT SHOWN. dna/default.toml"},
    {"s115census2", 3400000, Expect::kRead, Tier::kManual,
     "§115 step 2 run 2 (ship track; ROADMAP \"§115 STEP 2 RUN 2 REGISTERED\"): s115census as"
     " registered, on 1000 fresh seeds r 76500-77499 (the owner's amendment); G-N VOID below 990"
     " complete. Read on its own collapsers, never pooled with run 1. dna/default.toml"},
    {"s115bat", 3400000, Expect::kRead, Tier::kManual,
     "§115 step 3 (ship track; ROADMAP \"§115 STEP 3 REGISTERED\"): §110's battery on share +"
     " REPL (results/n115-share0168-repl1096.toml) by replay of §113's Stage 1: the ON arm only on"
     " §113's seeds and n; OFF and §113's ON parsed by content from results/n113-stage1.log."
     " Stops G-GENOME, G-ARM, G-PARSE, G-REPRO, REPLAY IDENTITY, LIVENESS; s113_read unchanged."
     " Fires per row and the fired creatures' change printed only. dna/default.toml"},
    {"probe29idle", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 29 (exploration, PROBE, not a result; ROADMAP \"PROBE 29 DRAFT\"): why share + REPL"
     " fires on healthy creatures in teachsound and retain (one word). Share vs share + REPL"
     " (M 1096), 12 pairs per row on teachsound r 93500-, retain r 93600-, the census word"
     " session r 93700-. Per-session ear-index counters at Session destruction. Stops G-GENOME,"
     " G-ARM, SESSIONS, COUNTER SELF-CHECK, FIRE IDENTITY, OK. No verdict words. dna/default.toml"},
    {"probe30gate", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 30 stage A (exploration, PROBE, not a result; ROADMAP \"PROBE 30 DRAFT\"): what a"
     " second-sound gate (Geary's ratio on a split half of each 1096-commit window) would say,"
     " with the rule off, on the share: probe 29's one-word seeds and probe 27's five collapsers."
     " Stops G-GENOME, G-ARM, ESTIMATOR SELF-CHECK, SESSIONS, COUNTER SELF-CHECK + GATE MOMENTS,"
     " IDENTITY (probe 29 and probe 27 logs by content), OK. dna/default.toml"},
    {"probe31drift", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 31 (exploration, PROBE, not a result; ROADMAP \"PROBE 31 DRAFT\"): is drift inside"
     " the 1096-commit window why probe 30 stage A's gate opened on one-word creatures? Geary's"
     " ratio after removing 8 time-block means of the same projection, stage A's bound unchanged;"
     " stage A's rows and seeds. Stops G-GENOME, G-ARM, ESTIMATOR SELF-CHECK, SESSIONS, COUNTER"
     " SELF-CHECK + GATE MOMENTS, IDENTITY (all of stage A's moments by content), OK."
     " dna/default.toml"},
    {"probe32push", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 32 (exploration, PROBE, not a result; ROADMAP \"PROBE 32 DRAFT\"): Cheung's RPCCL"
     " rival push (no free rate) on top of share + REPL, paired against share + REPL on probe 29's"
     " seeds (teachsound, retain, the census word session) and probe 27's five collapsers. Stops"
     " G-GENOME, G-ARM, RULE SELF-CHECK, SESSIONS, LIVENESS, IDENTITY (the control against probe"
     " 29's and probe 27's logs by content), OK. dna/default.toml"},
    {"probe33listen", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 33 (exploration, PROBE, not a result; ROADMAP \"PROBE 33 DRAFT\"): the own-voice"
     " hold. The ear index's per-tick read on a listening copy of rate_ema_ that skips the ticks"
     " the creature can hear itself (glottis open, or closed for fewer than G ticks), against the"
     " same creature recording the copy without reading it; share + REPL (n115) underneath;"
     " vocallearn r 97200-97211 (off, C, T) and g2 r 97300-97311 (C, T, four modes). Stops"
     " G-GENOME, G-ARM, SELF-CHECKS (REFUSE, GUARD, INERT, LIVE), IDENTITY, VACUITY, LIVENESS,"
     " SESSIONS; dose printed per arm; patterns R2, R3, R1, R4 in that order. dna/default.toml"},
    {"probe34self", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 34 (exploration, PROBE, not a result; ROADMAP \"PROBE 34 DRAFT\"): the ear index's"
     " per-tick read on a copy of rate_ema_ updated ONLY on the ticks the creature can hear"
     " itself (probe 33's switch, mode 3), against the same creature recording probe 33's copy"
     " (C); share + REPL (n115) underneath; g2 r 97300-97311, four modes, probe 33's seeds (C"
     " must equal probe 33's C seed by seed). Stops G-GENOME, G-ARM, SELF-CHECKS (REFUSE, GUARD,"
     " INERT, LIVE), IDENTITY, VACUITY, LIVENESS, SESSIONS; patterns S2, S1, S3, S4 in that"
     " order. dna/default.toml"},
    {"probe35three", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 35 (exploration, PROBE, not a result; ROADMAP \"PROBE 35 DRAFT\"): a third word,"
     " /u/ (kWords[2]), for the ear index. Share + REPL (n115) with the listen switch off: C two"
     " words, two slots (probe 33's C re-run, seed by seed its identity); W3 three words, three"
     " slots (context_slots 3); M2 three words, two slots (the forced merge). g2 r 97300-97311,"
     " four modes. Primary dkappa = kappa(W3) - kappa(C), kappa the chance-corrected held-out"
     " right-slot share. Stops G-GENOME, G-ARM, ORDER, SCORER, IDENTITY, DIFFER, LIVENESS,"
     " SESSIONS; patterns K1, K2, K3, K4 in that order. A smoke adds r 97300's four C sessions"
     " at full length. dna/default.toml"},
    {"probe35run2", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 35 RUN 2 (exploration, PROBE, not a result; ROADMAP \"PROBE 35 RUN 2 DRAFT\"): run"
     " 1's three-word question, read on its own (arms C, W3, M2, all n115 with the listen switch"
     " off; primary dkappa = kappa(W3) - kappa(C); patterns K1, K2, K3, K4 in that order) on 12"
     " fresh seeds, g2 r 97400-97411, four modes; plus 16 identity sessions at full length (r"
     " 97300's C: probe 33's L and fixedG2; W3 at r 97305, 97308 and 97311: run 1's per-seed"
     " kappa). Printed only: the trial of every REPL firing, marked when it is a held-out test"
     " trial; the slip tables; descriptions R0-R3; run 1 and run 2 pooled. Stops G-GENOME,"
     " G-ARM, ORDER, SCORER, IDENTITY, DIFFER, LIVENESS (with the counter's self-check),"
     " SESSIONS. A smoke runs six seeds plus the 16 identity sessions."
     " results/ship-n115-before.toml"},
    {"probe36lesson", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 36 (exploration, PROBE, not a result; ROADMAP \"PROBE 36 DRAFT\"): the three-word"
     " lesson, each word against the other two in turn (Regime::odd_word). Arms W3 (three"
     " slots) and M2 (the shipped two-slot baby), n115 with the listen switch off, on 12 fresh"
     " seeds, g2 r 97500-97511; per seed and arm mode 0, mode 3 and modes 1 and 2 for each odd"
     " word. Primary dL = mean-over-lessons L(W3) - L(M2); patterns T1, T2, T3, T4 in that"
     " order. Stops G-GENOME, G-ARM, WANT, ORDER, LESSON, IDENTITY (4 sessions of probe 35 run"
     " 2 at full length), DIFFER, LIVENESS (with the counter's self-check), SESSIONS. A smoke"
     " runs six seeds plus the 4 identity sessions. results/ship-n115-before.toml"},
    {"probe36run2", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 36 RUN 2 (exploration, PROBE, not a result; ROADMAP \"PROBE 36 RUN 2 DRAFT\"): run"
     " 1's three-word lesson at the same size, read on its own, on 12 fresh seeds, g2 r"
     " 97600-97611 (arms W3 and M2; primary dL; patterns T1, T2, T3, T4 in that order; no pool"
     " with run 1). IDENTITY: 8 of run 1's row sessions at r 97507 at full length (W3's lesson"
     " with the odd word /u/ and M2's with /i/: their L and REPL trials). The other stops as in"
     " run 1. A smoke runs six seeds plus the 8 identity sessions."
     " results/ship-n115-before.toml"},
    {"probe37voice", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 37 (exploration, PROBE, not a result; ROADMAP \"PROBE 37 DRAFT\"): the new voice."
     " The shipped two-word baby (probe 35's C: n115, two slots, the listen switch off) taught"
     " as always; per seed and mode three sessions identical through the last training trial,"
     " differing only in the voice of the held-out test trials (Regime::test_voice): A as"
     " taught (the control), X with the two words' pitches exchanged, N a lower talker (pitch"
     " x0.6, formants x0.85). Modes 1-3 on 12 fresh seeds, g2 r 97700-97711. Primaries"
     " DX = L(X) - L(A) and DN = L(N) - L(A), patterns X1-X4 and N1-N4. Stops G-GENOME, G-ARM,"
     " VOICE, IDENTITY (probe 33's C L at r 97300, modes 1-3 at full length), TRAINING"
     " IDENTICAL, DIFFER, LIVENESS (with the counter's self-check), SESSIONS. A smoke runs six"
     " seeds plus the 3 identity sessions. results/ship-n115-before.toml"},
    {"probe38pitch", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 38 (exploration, PROBE, not a result; ROADMAP \"PROBE 38 DRAFT\"): one pitch. The"
     " shipped two-word baby (probe 35's C: n115, two slots, the listen switch off) in two arms"
     " per seed and mode, the same words in the same trials and the same lesson: T taught as"
     " always (the control, probe 37's A), P with both words at 220 Hz in every trial, the"
     " formants kept (Regime::teach_voice 1). The arms differ from the first trial. Modes 1-3 on"
     " 12 fresh seeds, g2 r 97800-97811. Primary DP = L(P) - L(T), line 0.20, patterns P1-P4."
     " Stops G-GENOME, G-ARM, VOICE, IDENTITY (probe 33's C L at r 97300, modes 1-3 at full"
     " length), SAME WORDS, DIFFER, LIVENESS (with the counter's self-check), SESSIONS. A smoke"
     " runs six seeds plus the 3 identity sessions. results/ship-n115-before.toml"},
    {"probe39pair", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 39 (exploration, PROBE, not a result; ROADMAP \"PROBE 39 DRAFT\"): the neighbouring"
     " pair. The shipped two-word baby (probe 35's C: n115, two slots, the listen switch off) in"
     " two arms per seed and mode, both with every word at 220 Hz in every trial (Regime::"
     "teach_voice 1), the same trials and the same lesson: A says /a/ and /i/ (the control,"
     " probe 38's P), E says /e/ in /a/'s place (Regime::e_for_a 1), /i/ unchanged. The arms"
     " differ from the first trial. Modes 1-3 on 12 fresh seeds, g2 r 97900-97911. Primary DE ="
     " L(E) - L(A), line 0.20, patterns E1-E4. Stops G-GENOME, G-ARM, WORDS, IDENTITY (probe"
     " 33's C L at r 97300 as always; probe 38's P L at r 97800 in arm A; modes 1-3 at full"
     " length), SAME ORDER, DIFFER, LIVENESS (with the counter's self-check), SESSIONS. A smoke"
     " runs six seeds plus the 6 identity sessions. results/ship-n115-before.toml"},
    {"probe40voices", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 40 (exploration, PROBE, not a result; ROADMAP \"PROBE 40 DRAFT\"): several voices."
     " The shipped two-word baby (probe 35's C: n115, two slots, the listen switch off) taught"
     " probe 39's neighbouring pair, /e/ and /i/, in two arms per seed and mode, the same trials"
     " and the same lesson: S in one voice, every word at 220 Hz in every trial (the control,"
     " probe 39's E), and V with each pair of teaching trials said by one of nine talkers, pitch"
     " x0.8, x1 or x1.25 crossed with formants x0.9, x1 or x1/0.9 (Regime::talkers 1); V's"
     " baseline and held-out test are S's voice. Modes 1-3 on 12 fresh seeds, g2 r 98200-98211."
     " Primary DV = L(V) - L(S), line 0.20, patterns V1-V4. Stops G-GENOME, G-ARM, VOICES,"
     " IDENTITY (probe 33's C L at r 97300 as always; probe 39's E L at r 97900 in arm S; modes"
     " 1-3 at full length), SAME ORDER, BASELINE IDENTICAL, DIFFER, LIVENESS (with the counter's"
     " self-check), SESSIONS. A smoke runs six seeds plus the 6 identity sessions."
     " results/ship-n115-before.toml"},
    {"probe41sorter", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 41 (exploration, PROBE, not a result; ROADMAP \"PROBE 41 DRAFT\"): the word sorter."
     " The shipped two-word baby (probe 35's C: n115, two slots, the listen switch off) taught"
     " probe 39's two pairs, every word at 220 Hz in every trial, in four arms per seed and mode,"
     " the same trials and the same lesson: the corner pair /a/ and /i/ and the neighbouring pair"
     " /e/ and /i/, each with the baby's own ear index (A-ear, E-ear: probe 39's A and E) and"
     " with PROBE 6's oracle pin on in every trial (A-pin, E-pin: Regime::oracle_pin 1, the heard"
     " word's slot expressed and present on every tick). Modes 1-3 on 12 fresh seeds, g2"
     " r 98300-98311. Primary GP = L(E-pin) - L(A-pin), line 0.10, patterns W1-W4; GE, H_A, H_E"
     " and the interaction printed only. Stops G-GENOME, G-ARM, WORDS, IDENTITY (probe 33's C L"
     " at r 97300 as always; probe 39's E L at r 97900 in arm E-ear; modes 1-3 at full length),"
     " PIN AT LENGTH (arm A-pin at r 97300, modes 1-3 at full length, its L above +0.20; added"
     " after the first smoke), SAME ORDER, DIFFER (four ways), PIN ACTS, LIVENESS (with the"
     " counter's self-check), SESSIONS, PIN TEACHES. A smoke runs six seeds plus the 9"
     " full-length identity and pin-check sessions. results/ship-n115-before.toml"},
    {"probe42price", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 42 (exploration, PROBE, not a result; ROADMAP \"PROBE 42 DRAFT\"): the sorter's"
     " price. The shipped two-word baby (probe 35's C: n115, two slots, the listen switch off)"
     " taught the corner pair /a/ and /i/ at 220 Hz in every trial (probe 39's A) in two arms per"
     " seed and mode, the same trials and the same lesson: ear, the baby's own ear index (probe"
     " 41's A-ear), and pin, PROBE 6's oracle pin on in every trial (probe 41's A-pin). Modes 1-3"
     " on 12 fresh seeds, g2 r 98400-98411. Primary H = L(pin) - L(ear), line 0.10, patterns"
     " S1-S4; a collapsed ear seed named and H printed without it. Printed only: the profile of"
     " the ear's sorting through a trial (100-tick bins to 1700, then 1700-2800; teaching and"
     " test; a change of word and a repeat; per trial all right, all wrong or mixed), gated by"
     " PROFILE COUNTS and PIN PROFILE, which never gate the primary. Stops G-GENOME, G-ARM,"
     " WORDS, IDENTITY (probe 33's C L at r 97300 as always; probe 41's A-ear and A-pin Ls at"
     " r 98300 in arms ear and pin; modes 1-3 at full length), SAME ORDER, DIFFER, PIN ACTS,"
     " LIVENESS (with the counter's self-check), SESSIONS. A smoke runs six seeds plus the 9"
     " full-length identity sessions. results/ship-n115-before.toml"},
    {"probe43sleep", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 43 (exploration, PROBE, not a result; ROADMAP \"PROBE 43 DRAFT\"): the sleeping"
     " baby. The shipped two-word baby (probe 35's C: n115, two slots, the listen switch off)"
     " taught the corner pair /a/ and /i/ at 220 Hz in every trial in two arms per seed and mode,"
     " the same trials and the same lesson: ear, the baby's own ear index (probe 42's ear), and"
     " wake, the wake pin (Regime::oracle_pin 3: the trial's word pinned before each step while"
     " the baby is awake, the pin cleared while it sleeps). Modes 1-3 on 12 fresh seeds, g2"
     " r 98500-98511. A tick's sleep state is its state before its step. Two readings, neither"
     " gating the other: the sleep check Z, read first (per seed, the share of the ear's held-out"
     " whole-trial misroutes whose scoring window lay wholly in sleep; line 0.90; Z1-Z3), and the"
     " primary H_w = L(wake) - L(ear) (line 0.10; A1-A4). Printed only: the sleep per arm, the"
     " trials by sleep, the awake routing, the routing, the ear's awake profile (gated by PROFILE"
     " COUNTS). Stops G-GENOME, G-ARM, WORDS, IDENTITY (probe 33's C at r 97300; the ear arm, the"
     " pin and the wake arm at r 98300, the last checked by the gate against the smoke's), SAME"
     " ORDER, DIFFER, WAKE PIN ACTS, SLEEP SEEN, SLEEP UNPINS, LIVENESS (with the counter's"
     " self-check), SESSIONS. A smoke runs six seeds plus the 12 full-length identity sessions."
     " results/ship-n115-before.toml"},
    {"probe44slot", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 44 (exploration, PROBE, not a result; ROADMAP \"PROBE 44 DRAFT\"): the sleeping"
     " slot. The shipped two-word baby (probe 35's C: n115, two slots, the listen switch off)"
     " taught the corner pair /a/ and /i/ at 220 Hz in every trial in two arms per seed and mode,"
     " the same trials and the same lesson: ear, the baby's own ear index (probe 43's ear), and"
     " blank (Regime::sleep_blank 1: before each step the kernel's experiment-only blank is set"
     " from the baby's sleep state, so while it sleeps no context is present and the cash-in's"
     " step lands on the shared bias). Modes 1-3 on 12 fresh seeds, g2 r 98600-98611. Two"
     " readings, neither gating the other: the primary H_b = L(blank) - L(ear) (line 0.10; A1-A4)"
     " and the gap D_g = G(blank) - G(ear), g the sleep word's held-out error minus the other"
     " word's, the sleep word read from the ear session's asleep teaching ticks (line 0.10;"
     " G1-G4). Printed only: each word's error, the sleep, the sleeping slot, the rows in sleep,"
     " the awake routing, REPL. Stops G-GENOME, G-ARM, WORDS, IDENTITY (probe 33's C at r 97300;"
     " the ear arm, the wake arm and the blank arm at r 98300, the last checked by the gate"
     " against the smoke's), SAME ORDER, DIFFER, BLANK ACTS, BLANK LIFTS, SLEEP SEEN, ROWS STILL,"
     " COUNTS, LIVENESS (with the counter's self-check), SESSIONS. A smoke runs six seeds plus"
     " the 12 full-length identity sessions. results/ship-n115-before.toml"},
    {"probe45long", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 45 (exploration, PROBE, not a result; ROADMAP \"PROBE 45 DRAFT\"): the longer"
     " lesson. The shipped two-word baby (probe 35's C: n115, two slots, the listen switch off)"
     " taught the corner pair /a/ and /i/ at 220 Hz in every trial in two arms per seed and mode:"
     " ear, probe 44's ear (the shipped cell: 730 teaching trials, then the 242-trial held-out"
     " test), and long (Regime::teach_extra 730: 1460 teaching trials, then the same test, word"
     " for word and want for want; one creature with the ear arm until the end of trial 971)."
     " Modes 1-3 on 12 fresh seeds, g2 r 98700-98711. The primary H_L = L(long) - L(ear) (line"
     " 0.10; A1-A4). Printed only: the parts, each word's error, a learning curve per block of"
     " teaching from the feedback events, the sleep, the routing, REPL. Stops G-GENOME, G-ARM,"
     " WORDS (with teach_extra's refusals), IDENTITY (probe 33's C at r 97300; the ear arm and"
     " the long arm at r 98300, the last checked by the gate against the smoke's), PLAN, ONE"
     " CREATURE, LENGTHS, DIFFER, SLEEP SEEN, LIVENESS (with the counter's self-check),"
     " SESSIONS. A smoke runs six seeds plus the 9 full-length identity sessions."
     " results/ship-n115-before.toml"},
    {"probe46pause", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 46 (exploration, PROBE, not a result; ROADMAP \"PROBE 46 DRAFT\"): the pause. The"
     " shipped two-word baby (probe 35's C: n115, two slots, the listen switch off) taught the"
     " corner pair /a/ and /i/ at 220 Hz in every trial in three arms per seed and mode, one"
     " creature until the end of trial 971: ear and long, probe 45's exactly, and pause, the"
     " long arm with Regime::quiet_extra 1 (no praise or scold in its 730 extra trials; the same"
     " words, wants and test). Modes 1-3 on 12 fresh seeds, g2 r 98800-98811. Two primaries,"
     " each with the line 0.10: H_T = L(long) - L(pause) (T1-T4) and H_P = L(pause) - L(ear)"
     " (P1-P4); H_L printed only. Printed only: the parts, each word's error, a scored curve per"
     " block on L's scale (the on_score hook), the sleep by phase, REPL. Stops G-GENOME, G-ARM,"
     " WORDS (with quiet_extra's refusals and its 60-trial control), IDENTITY (probe 33's C at r"
     " 97300; the ear, long and pause arms at r 98300, the last checked by the gate against the"
     " smoke's), PLAN, ONE CREATURE, QUIET, SCORE AGREES, LENGTHS, DIFFER, SLEEP SEEN, LIVENESS"
     " (with the counter's self-check), SESSIONS. A smoke runs six seeds plus the 12"
     " full-length identity sessions. results/ship-n115-before.toml"},
    {"probe47step", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 47 (exploration, PROBE, not a result; ROADMAP \"PROBE 47 DRAFT\"): the row step. The"
     " shipped two-word baby (probe 35's C: n115, two slots, the listen switch off) taught the"
     " corner pair /a/ and /i/ at 220 Hz in every trial on the ear-length cell in three arms per"
     " seed and mode, one creature until the first row step: rows (the kernel's row-step switch"
     " at factor 1, the shipped baby bit for bit), rows-k (each word's row takes sqrt(14) times"
     " its step, the shared half as shipped) and gains-k (the same row step into nine gains per"
     " word by mode 1's projection; the drive reads gain x ramp). Modes 1-3 on 12 fresh seeds,"
     " g2 r 98900-98911. Two primaries, each with the line 0.10: H_R = L(rows-k) - L(rows)"
     " (R1-R4) and H_N = L(gains-k) - L(rows-k) (N1-N4); H_S printed only. Printed only: the"
     " parts, each word's error, a scored curve per block on L's scale, the sleep, the first"
     " row step, the switch's counters, the F1 projection at the end of the teaching, REPL."
     " Stops G-GENOME, G-ARM, WORDS (with the switch's refusals and its 60-trial controls),"
     " IDENTITY (probe 33's C at r 97300; the three arms at r 98300, the rows arm against probe"
     " 41's, the other two checked by the gate against the smoke's), PLAN, ONE CREATURE BEFORE"
     " THE FIRST ROW STEP, DOSE, SWITCH ACTS, SCORE AGREES, LENGTHS, DIFFER, SLEEP SEEN, LIVENESS"
     " (with the counter's self-check), SESSIONS. A smoke runs six seeds plus the 12"
     " full-length identity sessions. results/ship-n115-before.toml"},
    {"probe47run2", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 47 RUN 2 (exploration, PROBE, not a result; ROADMAP \"PROBE 47 RUN 2 DRAFT\"): the"
     " same row-step question as probe47step, one body with it, on 12 fresh seeds, g2 r"
     " 99200-99211, read on its own and never pooled with run 1. The same arms, primaries, line"
     " 0.10, patterns and stops, except: IDENTITY checks all four to the digit (probe 33's C at"
     " r 97300 +0.8300; at r 98300 rows +0.7408, rows-k +0.8679 and gains-k +0.8725, the last"
     " two run 1's), and WORDS runs at run 1's seed r 98900, so its section is run 1's line for"
     " line. A smoke runs six seeds plus the 12 full-length identity sessions."
     " results/ship-n115-before.toml"},
    {"rowstepchk", 3400000, Expect::kPass, Tier::kManual,
     "DNA v89 build checks for the row step ([consolidation] row_step; §116 step 1, ship track):"
     " the test genome (results/n116-rowstep.toml) against n115 byte for byte, the kernel's and"
     " the loader's refusals beside controls (pads 0/1/7/9; 1, 0.5, -1, NaN and the infinities;"
     " the readers the switch refuses), the switch refused on a field creature; in probe 47's cell"
     " at r 98300 the field == probe 47's switch spike for spike (the draft's 700,000 ticks and the"
     " whole session), the house snapshot round trip, an in-place reload past the first sleep that"
     " must equal the uninterrupted creature (and a planted defect that must differ), and at full"
     " length the field's L +0.8679 and n115's +0.7408 to the digit. Stop 1 and the host's resume"
     " refusals: tools/rowstepchk.sh. dna/default.toml"},
    {"s116benefit", 3400000, Expect::kRead, Tier::kManual,
     "§116 STEP 2 (ship track; ROADMAP \"§116 STEP 2 REGISTERED\"): n115 against the candidate"
     " (results/n116-rowstep.toml, the row step through the genome field) in probe 47's cell on"
     " measurement seeds r 78000-78059, modes 1-3, plus identity r 98300 (n115 +0.7408, the"
     " candidate +0.8679). dL = L(candidate) - L(n115), mean +- 2 SE over seeds complete in both"
     " arms; VOID / RAISES (Lo > 0 and the lesson modes' part above 0) / LOWERS / NOT SHOWN."
     " Stops HASH and G-GENOME's md5 in tools/s116benefit.sh. dna/default.toml"},
    {"s116price", 3400000, Expect::kRead, Tier::kManual,
     "§116 STEP 3, STEP B (ship track; ROADMAP \"§116 STEP 3 REGISTERED\"): §113's re-pricing with"
     " OFF = n115 and ON = results/n116-rowstep.toml, nine rows x 12 pairs on r 41000 + 100 row +"
     " i, plus 18 OFF creatures at r 60000 + 1000 row + i (i = 0, 1) for G-REPRO against"
     " results/s115-bat.err (status and 4 decimals). A pre-flight: no Delta printed, parsed or"
     " read. VOID / ONE OR MORE UNPRICEABLE / PRICED. dna/default.toml"},
    {"s116bat", 3400000, Expect::kRead, Tier::kManual,
     "§116 STEP 4 (ship track; ROADMAP \"§116 STEP 4 REGISTERED\"): Stage 1 on"
     " results/n116-rowstep.toml at kS116N on r 60000 + 1000 row + i, OFF = n115 (results/"
     "s115-bat.err below kS113N, fresh beyond), PRE = the pre-ship genome (results/"
     "n113-stage1.log below kS113N, fresh beyond); s113_read twice: the STEP line (vs n115) and"
     " the TOTAL line (vs the pre-ship genome, the owner's gate). VOID / STEP HARMS / STEP NOT"
     " SHOWN SAFE / TOTAL NOT PASSED / STAGE 1 NON-INFERIOR ON BOTH LINES. HASH and the md5s in"
     " tools/s116bat.sh. dna/default.toml"},
    {"probe48echo", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 48 (exploration, PROBE, not a result; ROADMAP \"PROBE 48 DRAFT\"): the caregiver"
     " echo. A life of 3,400,000 ticks in which she answers each babble (100 ticks of voicing)"
     " with her nearest vowel, /a/ or /i/ by a median split of ln F1 - ln F2, then"
     " imitate_on_session 560,000 ticks on the same creature. Arms ECHO and YOKED (her word a"
     " fair coin) on results/probe48-hebb.toml (n115 + hebb 0.05 on both auditory->vocal"
     " tracts), SHIPPED (n115) with the contingent caregiver; r 94700-94711. Primary G, the"
     " echo's vowel gain in ln F1 and ln F2, ECHO - YOKED paired by seed; quietecho's cell on"
     " both genomes as the arcuate's guard. HASH and md5s in tools/probe48.sh. dna/default.toml"},
    {"probe49self", 560000, Expect::kRead, Tier::kManual,
     "PROBE 49 (exploration, PROBE, not a result; ROADMAP \"PROBE 49 DRAFT\"): the self-copy"
     " test. imitate_on_session as the imitate row runs it (a newborn, 560,000 ticks) with the"
     " two words' render values overridden; five arms on n115, r 94900-94911: A SHIPPED, B"
     " FAR-OWN (her formants at its own pitch), C NEAR-OWN (its own quiet-tail babble extremes"
     " at its own pitch), D NEAR-HER (C's formants at her pitches), E MID-OWN (halfway in ln)."
     " G = <De, Ds> / <Ds, Ds> in ln F1 and ln F2; primary D1 = G(C) - G(A), level G(C)."
     " Stops G-GENOME, G-PATH, G-ESTIMATOR, G-ARM, G-TRIALS, COMPLETE, G-HEARD, NEAR SPREAD;"
     " HASH in tools/probe49.sh. dna/default.toml"},
    {"replacechk", 3400000, Expect::kPass, Tier::kManual,
     "DNA v88 build checks for dead-slot replacement ([exploration] ctx_replace_m; §115 step 1):"
     " the shipped genome untouched, the test genome (results/n115-share0168-repl1096.toml)"
     " against the patched share arm byte for byte, the kernel's and the loader's refusals"
     " beside controls, an exact snapshot round trip, the field == probe 27's switch spike for"
     " spike on r 90851 (fired) and r 90800 (silent), an in-place snapshot reload before the"
     " first replacement that must equal the uninterrupted creature (and a planted defect that"
     " must differ), and at full length probe 27's REPL rows to the digit. dna/default.toml"},
    {"zerosumchk", 3400000, Expect::kPass, Tier::kManual,
     "DNA v87 build checks for the zero-sum row ([consolidation] zero_sum, pad 9): the shipped"
     " genome untouched, the test genome (results/n114-zerosum0125.toml) against the patched"
     " arm byte for byte, the kernel's and the loader's refusals beside controls, pinned"
     " creatures equal to probe 22's switch bit for bit at 0.125 and 0.25 with rows summing to"
     " exactly 0, an exact snapshot round trip, and at full length probe 23's Z12.5 rows and"
     " probe 22's Z25 r 95700 to the digit plus the field == the switch spike for spike. Reads"
     " no learning. dna/default.toml"},
    {"s114zs", 3400000, Expect::kRead, Tier::kManual,
     "§114 (ship track): zero-sum 0.125 (genome field, pad 9) against the parked share 0.168."
     " vocallearn r 74000-74076 (off / factored / share / Z12.5), the g2 cell r 74200-74276"
     " (share, Z12.5). Stops on G-GENOME, G-ARM, identity (probe 23's rows), ZERO-SUM, liveness"
     " and branch, G-N; P1 D = V(Z) - V(share) CHEAPER / DEARER THAN THE SHARE / NOT BOUNDED,"
     " P2 M = L(Z) - L(share) on 0.25 x L(share) L KEPT / L LOST / NOT SHOWN; VOID / NOT A"
     " BETTER CANDIDATE / A BETTER CANDIDATE THAN THE SHARE / NOT SHOWN. dna/default.toml"},
    {"s114read", 1, Expect::kPass, Tier::kManual,
     "§114's labels and reading order as unit tests, plus the n and G-N rules' arithmetic. No"
     " creature runs. dna/default.toml"},
    {"probe24kpp", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 24 (exploration track, not a result): k-means++ seeding for the ear index. The"
     " first N episodes are pooled and the slots seeded by D^2 weighting (Arthur & Vassilvitskii"
     " 2007; experiment-only switch). Arms control / K8 / K64 on probes 6-8's factored frame,"
     " seeds 90507 90687 90758 90776 (collapsers) + 90508 90688 90759 90777 90600-90603, modes"
     " 0-3. Stops on IDENTITY (probes 6/7), PAIRING, POOL LIVE, liveness; lines NEW COLLAPSE /"
     " NO COLLAPSER CHANGES / UN-COLLAPSES j OF 4 with COST / GAIN / NO COST SHOWN on the"
     " non-collapsers. dna/default.toml"},
    {"probe25dies", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 25 (exploration track, not a result): why the seeded slot dies. Probe 24's 36"
     " mode-0 sessions again with a read-only trace of every ear-index commit; per death the"
     " reach ratio rho = (d_dead - d_live) / (2 dscale gain) (NEAR THE EDGE / BETWEEN / FAR),"
     " the exact level/direction split of d_dead (MOSTLY LEVEL / MOSTLY DIRECTION) and"
     " LOUDER / QUIETER; seeded and origin deaths read separately. Stops on HASH (separate),"
     " IDENTITY (probe 24's rows), TRACE SELF-CHECK, LIVENESS. dna/default.toml"},
    {"probe26repl", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 26 (exploration track, not a result): dead-slot replacement on a usage floor. A"
     " slot that has won none of the last M ear-index commits takes the episode just"
     " committed (1 win; nothing else moves). Stage 0 measures M = ceil(2 P), P the longest"
     " healthy no-win run, on fresh r 91100-91103 x 4 modes; stage 1 runs control | REPL on"
     " probe 24's 12 seeds x 4 modes (UN-COLLAPSES j OF 4 / NEW COLLAPSE / FIRES ON"
     " NON-COLLAPSERS, dL two-tailed at 2 SE). Stops on HASH (separate), COUNTER SELF-CHECK,"
     " SCALE, IDENTITY (probe 24's rows), REACH, LIVENESS, INERT WHEN SILENT + PREFIX, LIVE."
     " dna/default.toml"},
    {"probe27census", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 27 (exploration track, not a result): probe 26's dead-slot replacement at M 1096"
     " (carried) on the parked share 0.168, 200 fresh seeds r 90800-90999, mode 0. REPL on"
     " all 200, the control only where it fired plus 14 silent seeds. Lines: NEW COLLAPSE /"
     " NO FRESH COLLAPSER / UN-COLLAPSES j OF C with MISSED; FIRES ON HEALTHY k OF H with a"
     " two-tailed dfixedG2 label. Stops on HASH (separate), IDENTITY (r 99100 fixedG2"
     " +0.2651), LIVENESS, INERT WHEN SILENT + PREFIX. dna/default.toml"},
    {"probe28clear", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 28 (exploration track, not a result): REPL | REPL + CLEAR (zero the revived"
     " slot's row and bank at every replacement) on probe 26's frame at M 1096, its 4"
     " collapsers x modes 0-3, 32 sessions. VACUITY first (NOTHING TO CLEAR); else"
     " RE-COLLAPSES / NO COLLAPSE CHANGES and dL, dfixedG2 two-tailed at n = 4. Stops on HASH"
     " (separate), IDENTITY (probe 26's REPL rows), LIVENESS, PREFIX, CONSISTENCY."
     " dna/default.toml"},
    {"probe6oracle", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 6 (exploration track, not a result): §109's frame, index on, source 4, gate 0,"
     " 2 slots, FACTORED cash-in on every arm (the amended note); Regime.oracle_pin 0 (the"
     " ear index, control) vs 1 (the heard word's slot pinned by the host for the whole"
     " trial: the ceiling) vs 2 (the pin flipped for whole trials at q_0 0.03, q_1 0.26 from"
     " §109's read cells), paired on r 90500-90511. Prints L, fixedG2, agreement, presence,"
     " occupancy, per-word correct-slot fraction, the matched draw's realised flip shares,"
     " and oracle - control / matched - control / oracle - matched. No gates, no verdict;"
     " exits non-zero only if the oracle arm does not read agreement and presence 1.000."
     " dna/default.toml"},
    {"probe2ident", 300000, Expect::kPass, Tier::kManual,
     "Probe 2's build identity check: ctx_feat_tau_ms 1000 on the separate EMA reproduces the"
     " control arm's session values exactly (2 seeds x 4 modes), and 300 differs on every one."
     " PASS iff both hold and every session saw an index. dna/default.toml"},
    {"probe1cons", 3400000, Expect::kRead, Tier::kManual,
     "PROBE 1 (exploration track, not a result): §109's frame, index on, control = ctx_proto_gate"
     " 0 vs cons = gate 2 + conscience gain 2, paired on r 90000-90011. Prints L, held-out index"
     " agreement and slot occupancy per arm and paired. No gates, no verdict. dna/default.toml"},
    {"factorchk", 200000, Expect::kPass, Tier::kManual,
     "§111 build checks for the factored cash-in (consolidate.pad / factored_cashin): the"
     " arm's bytes against the §110 candidate, the loader's refusals beside controls, the"
     " branch arithmetic on oracle-pinned creatures (bias_ == row 0 bit for bit), and an"
     " exact snapshot round trip with the switch on. Reads no learning. dna/default.toml"},
    {"g2kcriticpre", 3400000, Expect::kGuard, Tier::kManual,
     "§105 DRAFT pre-flight: the KERNEL value critic (neuromod value_critic) against the creature"
     " as it ships, {shipped, global, kernel} x g2cond's 4 modes, r 0-11. G-DRAW, G-INERT (96"
     " values vs §101's pre-flight), G-SHARE, G-BOUT, G-CRITIC, G-LEAK; SD(D_S) fixes n. Runs"
     " unregistered (disjoint seeds; its numbers are never results). dna/stage2.toml"},
    {"g2kcritic", 3400000, Expect::kGuard, Tier::kManual,
     "§105 DRAFT: does the creature carrying the kernel critic learn the map better than the"
     " creature as it ships? D_S = L(kernel) - L(shipped) paired, margin 0.05; D_G picks HELPS's"
     " clause. Fresh r 15000+. Refuses at full length until registered. dna/stage2.toml"},
    {"g2kcriticread", 1, Expect::kGuard, Tier::kManual,
     "§105's kernel critic as unit tests: float vs §104's double critic in lockstep, the bout"
     " latch at the derivation's edges, the gate on a live creature, a snapshot round trip with"
     " the critic on, every reading branch. PASS iff each check passes. dna/stage2.toml"},
    {"g2nowpre", 4080000, Expect::kRead, Tier::kManual,
     "§98 timing stage T2 pre-flight: every voiced frame in 100-900 ms scored, test 1/3; while the"
     " word plays, r 0-11; SD and cost fix n. Never results"},
    {"g2now", 4080000, Expect::kRead, Tier::kManual,
     "§98 timing stage T2: can the creature learn the word-dependent map when the word"
     " is present at the act? L paired, margin 0.05, two-tailed"},
    {"calcmp", 1680000, Expect::kGuard, Tier::kLong,
     "§93: does the comparator keep the relation once its target is calibrated?"
     " Three genomes, paired. Run on dna/comparator_ship.toml"},
    {"calop", 1680000, Expect::kGuard, Tier::kLong,
     "§94: does the comparator carry the relation with its genome at the operating point"
     " (threshold 0.20)? Three genomes, paired, margin 0.55. Run on dna/comparator_ship.toml"},
    // §82 stage 1 at 352 creatures, seeds 48-399 so the sample that chose the n
    // is not re-tested. Same verdict semantics as `sleepdecay`.
    {"sleepdecaylong", 1600000, Expect::kPass, Tier::kLong,
     "stage 1 re-powered on DISJOINT seeds; same semantics as sleepdecay"},
    {"g2", kDefaultMinimum, Expect::kPass, Tier::kLong, "no requirement"},
    {"snapshot", kDefaultMinimum, Expect::kPass, Tier::kLong, "no requirement"},
    {"thrpatch", kDefaultMinimum, Expect::kRead, Tier::kLong,
     "PRE-FLIGHT for `thrfork`, and a CODE question not a science one: can a\n"
     "  snapshot be resumed with a PATCHED per-module genome, and does the patch\n"
     "  TAKE EFFECT? load_snapshot rebuilds from the snapshot's OWN genome, so\n"
     "  the route is editing the blob embedded in a copy of the bytes. The knob\n"
     "  is vocal's ip_wake_scale/ip_sleep_scale, NOT the global ip_rate. Checks\n"
     "  TWO things, because loading is not taking effect: the resume status, and\n"
     "  that the larynx threshold then CLIMBS in the shipped arm and stays FLAT\n"
     "  in the patched one. Minutes; it gates 2.6 h"},
    {"retain", 5600000, Expect::kPass, Tier::kTeach,
     "derived: 60% of it is the teaching phase, which needs teachsound's 3.4M to\n"
     "  produce something worth retaining; the rest is a full fatigue cycle so the\n"
     "  sleeping arm can sleep, and a window to re-measure in. It passes when the\n"
     "  teaching phase moved far enough to have something to retain; the three\n"
     "  retention figures are the finding and are not gated"},
    {"capacity", 5600000, Expect::kPass, Tier::kTeach,
     "derived: the same three-phase budget retain uses, because the teaching\n"
     "  phase is teachsound's and the gap has to be long enough for a second\n"
     "  lesson to land if one can. It refuses rather than nulls in three ways:\n"
     "  UNDERPOWERED if lesson A never landed, VOID if the A+B arm cannot hold\n"
     "  both targets at once, YOKED if F2 moves without ever being taught.\n"
     "  Measured on 3 seed families: A keeps 0.84 of its gain while an\n"
     "  ORTHOGONAL second lesson lands, against 0.22 for retain's conflicting\n"
     "  one. The ratios are the finding; the verdict line is a reading aid"},
    {"metaprobe", 5600000, Expect::kPass, Tier::kTeach,
     "derived: credit's budget, because it is credit's session with the oracle\n"
     "  replaced by DNA v41. Refuses rather than nulls if a gate froze lesson A\n"
     "  or blocked lesson B. Measured on 6 seed families: the commitment gate\n"
     "  moves retention +0.21 on average and on 5 of 6, at 14% of the learning\n"
     "  rate; the moment-ratio gate is REFUTED at -0.13"},
    {"topoprobe", kDefaultMinimum, Expect::kGuard, Tier::kLong,
     "DNA v43. Asks whether a travelling wave reaches the voice GIVEN a wave,\n"
     "  by supplying the trigger as an oracle: two arms on one genome differing\n"
     "  only in whether central's chain head is kicked. Expected to REFUSE on the\n"
     "  shipped genome, which has chain_weight = 0 and no topographic projection\n"
     "  — that refusal is the point, since running it there would print a clean\n"
     "  null about the genome rather than about the route"},
    {"seqprobe", kDefaultMinimum, Expect::kPass, Tier::kLong,
     "ignores --ticks: it settles 20000 and then runs a fixed 24 repeats of a\n"
     "  fixed kick at each of four recurrent weights. Measured: the kick lands at\n"
     "  r=0.92 and 5x baseline, and 10 ms later reads 0.03 at every weight up to\n"
     "  8x. Local recurrence cannot carry activity forward at all"},
    {"curriculum", 1200000, Expect::kOpen, Tier::kLong,
     "derived: m3's protocol at a length where teaching works"},
    // kGuard, not kRead: §80 stage 8, the same kContext-refusal convention as
    // `absbar` and `rpeprobe`. The third and last of the three rows that were left
    // behind when the other seven were moved.
    {"ctxvocab", 6800000, Expect::kGuard, Tier::kTeach,
     "  how many words fit on the 2-D grid? ctxgrid names four at +0.137 and\n"
     "  aimaxes predicts ~6.7 from 2.6 levels per axis. Six and nine words at\n"
     "  the SAME spacing, each scored on its OWN no-index arm -- a capacity\n"
     "  test, not a resolution one"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"ctxgrid", 6800000, Expect::kGuard, Tier::kTeach,
     "  ctxfour's four words laid out 2x2 on BOTH formants and inside the\n"
     "  MEASURED reach, instead of vowel corners where /i/ and /u/ sit 30 Hz\n"
     "  apart on the only axis it steered. Was the ceiling the vocabulary or\n"
     "  its LAYOUT? Measures the learned F2 reach as its own gate"},
    // kOpen, not kPass: this asserts a composition no individual has been asked for,
    // so FAIL is the honest current answer until a log says otherwise. It CAN return
    // false for a measured reason -- its primary is a bar on the echo and a 3 SE bar
    // on naming -- so it is not an instrument and kRead would be wrong. Promote on a
    // reading of the log, one at a time, which is the gate repair's own rule.
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"echoname", 6800000, Expect::kGuard, Tier::kTeach,
     "  ONE creature, both capabilities. imitate reads M1b off a FRESHLY HATCHED\n"
     "  creature and ctxgrid teaches four-word naming to a DIFFERENT one; no\n"
     "  individual has ever been asked for both. Reads imitate's echo windows off\n"
     "  the LIVE session after the lesson, against M1b's own 0.75 bar, with naming\n"
     "  above its per-creature null as the 4th-rung guard"},
    // kPass with a real criterion, which is the enum's own rule for a new experiment
    // rather than becoming the 22nd unfalsifiable kOpen. The bool carries the two
    // ARITHMETIC controls -- that a rising `voicing_threshold` lowers the voiced
    // fraction, and that a deaf creature's articulator echo is bit-identical under it
    // -- both of which can fail for a measured reason and neither of which is the
    // scientific question. That question (does quieting raise the echo?) is printed
    // with its slope, its power and its bound, so there is no bar to fit a verdict to.
    // 560000 is `imitate`'s own budget and `imitate`'s own minimum: 200 trials of 2800,
    // which at four words is 50 per word and 100 per pair.
    // kRead and kTeach for exactly `exsweep`'s reasons: it is an INSTRUMENT, not a
    // milestone, so it cannot fail for a measured reason and every verdict is printed;
    // and it needs a kContext module, which `dna/default.toml` has not got, so the fast
    // gate must not run it. `--ticks` is the ladder's SCALE: the spec minimum of 6800000
    // produces ctxscale's own points (3.4M/6.8M/13.6M/27.2M) and makes rung 1
    // echoname's published taught arm, which is what carries the free control.
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"dirbudget", 6800000, Expect::kGuard, Tier::kTeach,
     "  the magnitude/direction split says REWARD buys the F1 separation and the\n"
     "  LESSON buys the assignment (10.6 and 6.7 SE on 36 creatures). The\n"
     "  magnitude's budget curve is CLOSED -- ctxscale saturates at ~118 Hz, with\n"
     "  the creature at 94% of asymptote -- but NO run has put the DIRECTION on a\n"
     "  ladder, and the two are separable by construction. Four taught rungs at\n"
     "  ticks/2, ticks, 2x, 4x, 36 creatures each, paired because every rung runs\n"
     "  the same seeds. FOUR points because ctxscale's first read was on three and\n"
     "  printed COMPUTE-LIMITED: the fourth reversed it (ratios 1.98, 1.38, 1.23),\n"
     "  so three rungs on this curve lies with confidence. Primary is `direction`\n"
     "  minus each creature's OWN null -- chance is not 1/k -- and the saturation\n"
     "  is read off the per-doubling ratio of that excess. At the spec minimum,\n"
     "  rung 1 IS echoname's published taught arm and must reproduce it seed for\n"
     "  seed; at any other --ticks the log says it has no such control"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"dlvry", 27200000, Expect::kGuard, Tier::kTeach,
     "  dirbudget reported its rungs in TICKS and read them as experience. Its\n"
     "  delivered fraction -- scored, voiced, labelled trials over the nominal\n"
     "  ticks/kVLTrialTicks -- falls 71.4% -> 35.8% across the ladder, so 8x of\n"
     "  ticks bought 4.02x of trials. The trial loop is fixed-rate, so that is\n"
     "  the creature not answering: silent windows, or formants too degenerate\n"
     "  to score. Two readings the session totals cannot separate -- the\n"
     "  creature QUIETS as it trains (a decaying curve averaged over a longer\n"
     "  window, which makes the rotation decline a PRODUCTION story), or a long\n"
     "  session is uniformly worse (overhead, and the ladder just needs its\n"
     "  x-axis relabelled). One arm, 12 of dirbudget own creatures, delivery\n"
     "  counted tenth by tenth; the within-session shape is the measurement.\n"
     "  Nothing that moves the creature depends on n_trials here, so the first\n"
     "  N trials ARE a complete N-trial session: the cumulative delivered count\n"
     "  at each rung must reproduce dirbudget columns bit-identically, which\n"
     "  is a prediction rather than a fit. Decay, flat, rising and non-monotone\n"
     "  are all branched on -- dirbudget printed SATURATES over a resolved\n"
     "  reversal because its outcome space stopped one short of what happened"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"silence", 13600000, Expect::kGuard, Tier::kTeach,
     "  dlvry established that the creature stops answering: delivery inside one\n"
     "  session falls 0.716 -> 0.261 across the tenths, -0.4554 +- 0.0230 (19.8\n"
     "  SE), 12 of 12 creatures down, and EVERY missed trial is silent -- 0\n"
     "  degenerate, residual 0. At the shipped 6.8M budget 42% of trials are\n"
     "  already silent, so it taxes every experiment on this session. The reward\n"
     "  is already refused as the cause: praise/scold are symmetric and\n"
     "  boundprobe shows the praise share constant at 0.548 -> 0.536 while\n"
     "  delivery collapses, so voicing stays net-positive. The suspect is the\n"
     "  homeostat, named by its own definition -- IP is threshold += ip_rate *\n"
     "  (rate_ema - target), which pushes a busy larynx up until the voicing\n"
     "  gate stops opening, predicting exactly the early steep decay that FLOORS\n"
     "  that was measured. Two arms x 12 paired creatures: the shipped genome,\n"
     "  and homeo.ip_rate = 0 and nothing else. The thr column is the DOSE CHECK\n"
     "  rather than decoration -- ipoff must hold its larynx threshold flat and\n"
     "  the shipped arm must move, or no verdict is available whatever delivery\n"
     "  did. Stated up front: ipoff costs learning (-7.42 SE) so the arms differ\n"
     "  in more than silence, which the narrow question survives. Vanish,\n"
     "  survive, shrink-partly and worsen are all branched on.\n"
     "  MEASURED 2026-10-30, and it VANISHED: the shipped arm decays -0.5919\n"
     "  +- 0.0176 (33.7 SE) against ipoff's -0.1688 +- 0.0158 (10.7 SE), a\n"
     "  difference of +0.4231 +- 0.0267 (15.8 SE), so ipoff keeps only 29% of\n"
     "  the decay -- 84% of the SUSTAINED slide is IP and only 50% of the\n"
     "  first-tenth step, so a -0.11 early transient survives removing it. The\n"
     "  dose check read +2.164 against exactly +1.0000 at all ten tenths. The\n"
     "  pre-registered reason for the FLOOR was wrong while its shape held: the\n"
     "  threshold is still climbing +0.138 in the last tenth with delivery\n"
     "  already flat at 0.234 -> 0.233, so the floor is where the threshold\n"
     "  stops MATTERING. The knob stays refused -- ipoff-136m at this same\n"
     "  budget reads dF1 103.9 -> 17.7 Hz (-7.42 SE), so the arm that answers\n"
     "  2.7x more trials learns 6x less and delivery is not the bottleneck on\n"
     "  learning"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"exsweep", 6800000, Expect::kGuard, Tier::kTeach,
     "  reward buys the between-word SEPARATION and the lesson buys the\n"
     "  ASSIGNMENT -- a double dissociation at 10.6 and 6.7 SE. So does phasic\n"
     "  variability control help the assignment? `exploration.sensitivity` is\n"
     "  the only reward-driven knob aimed at `vocal` and nothing else\n"
     "  (`explore_scale` 1.0 there, 0.0 on all six others) and it ships at 0.0.\n"
     "  A four-rung ladder 0/10/30/100, every arm TAUGHT. The window was derived\n"
     "  off `babble`'s existing exploration print rather than guessed:\n"
     "  |reward_fast - reward_slow| peaks at 0.001-0.003, so s~250 hits the 0.35\n"
     "  floor and 600 clips, which is why the 500 in the genome comment left\n"
     "  five of nine creatures too quiet to score. kRead because\n"
     "  `dna/default.toml` has no kContext module, so on the genome the gate\n"
     "  runs this on, the criterion is unreachable -- every verdict is PRINTED",
     },
    {"quietecho", 560000, Expect::kPass, Tier::kLong,
     "  `echoname` found REWARD raises the echo while teaching nothing, on arms\n"
     "  whose creatures went QUIET -- a line through four points that nothing\n"
     "  tested. Quiets a FRESH creature with two knobs that are not reward,\n"
     "  `voicing_threshold` and `self_gain`, and asks whether the echo follows.\n"
     "  Reports an ARTICULATOR echo alongside imitate's own, because imitate's\n"
     "  feature 10 IS the voiced fraction that one of the knobs writes"},
    {"aimaxes", 66666, Expect::kRead, Tier::kLong,
     "  is there a SECOND steerable formant axis, and are the two INDEPENDENT?\n"
     "  The aim line biased one group; senses.cpp maps group 2 to F1 and 3 to F2.\n"
     "  A 2x2 of bias-group x formant-read, because the OFF-DIAGONALS decide\n"
     "  whether four-word naming has a 2x2 vocabulary available at all"},
    {"axisgrid", 66666, Expect::kRead, Tier::kLong,
     "  §41: how many INDEPENDENT steerable axes does the larynx have? aimaxes\n"
     "  measured 2 of the 9 groups senses.cpp maps. Levels MULTIPLY across\n"
     "  independent axes and retention IS free across an orthogonal one -- cite\n"
     "  axispower (1.024 vs 0.116, +11.5 SE, 60 seeds, third family), NOT\n"
     "  axisfree's 0.948 vs -0.167, which is the DISCOVERY sample whose own\n"
     "  confirmation family read +2.0 SE and NO VERDICT. So the AXIS COUNT is the\n"
     "  accumulation lever, and the premise is settled rather than suggestive.\n"
     "  Prints a 9x9 normalised cross-talk matrix. LIVENESS IS SCORED FIRST,\n"
     "  because cross-talk is a ratio and a DEAD axis has none of it"},
    {"axisamp", 1, Expect::kRead, Tier::kLong,
     "  §41 run 2e: every Timbre instrument renders at amplitude 1.0, but the\n"
     "  creature's ear receives babble's mean 0.446 x self_gain 0.50 = 0.223 --\n"
     "  4.5x quieter. Since axislev showed d' RISES as amplitude falls, the\n"
     "  2AFC bar verdict that called bw1/bw2 sub-bar may be an artefact of the\n"
     "  instrument's loudness. Re-tests the bar where the creature actually\n"
     "  lives. Between-arm contrasts are unaffected; absolute thresholds are not"},
    {"axisbw2", 1, Expect::kRead, Tier::kLong,
     "  §41 run 2f: axisamp made bw2 the FOURTH audible axis at d' 1.101 -- but\n"
     "  measured it with no third formant, and a four-axis code ships one. Does\n"
     "  bw2 survive f3's audible jitter, and what does bw2 cost in return? A\n"
     "  2x2 over the two render gains x five freeze arms, at the amplitude the\n"
     "  creature hears. Pre-registers that bw2 FAILS at d' 0.976 if f3 taxes it\n"
     "  as it taxed F1. Amplitude 1.0 appears only in the run-2c reproduction"},
    {"bitsnr", 1, Expect::kRead, Tier::kLong,
     "  §45: is tutorgrid's F1 bit -- the one that loses 57% over four\n"
     "  generations, where the F2 bit loses nothing -- simply a WEAKER SIGNAL\n"
     "  IN THE AIR? Hz is the wrong unit: F1 carries 2.06x more d' per Hz, so\n"
     "  37.6 vs 91.9 Hz is 2.44x in Hz and ~1.19x in airborne d'. Measures both\n"
     "  axes at the DELIVERED separations on identical deviates, with clause 1\n"
     "  reproducing §43's d' at each axis's own reach as the wiring check. EQUAL\n"
     "  within error refutes the airborne-SNR account model-free. Tier::kLong,\n"
     "  so verify's experiment COUNT is untouched"},
    {"f3name", 1200000, Expect::kRead, Tier::kLong,
     "  §46 stage 1 / clause 3: the larynx COMMANDS f3 at 2.68 levels and the\n"
     "  air CARRIES it at d' 5.272 once rendered -- but render_f3_gain SHIPS AT\n"
     "  0.0, so the code space is f1 x f2 ~ 7 signals where three axes would give\n"
     "  ~19. Can f3 be TAUGHT? A fixed f3 target against teachsound's yoke, on a\n"
     "  VARIANT genome, so dna/default.toml and the pinned hash are untouched\n"
     "  whatever the answer. REFUSES AS VACUOUS at render_f3_gain = 0, where f3\n"
     "  reaches no ear and a null would be a false refusal of the axis. Gates\n"
     "  clause 4; Tier::kLong, so verify's experiment COUNT is untouched"},
    {"f3grid", 1200000, Expect::kRead, Tier::kLong,
     "  §46 clause 4: can f3 carry a CONDITIONAL code? ctxgrid's design with\n"
     "  the axis swapped -- two words differing ONLY in f3, both arms hearing\n"
     "  identical sessions, differing only in whether the rewarded target\n"
     "  follows the heard word. Chance is 0.5 BY CONSTRUCTION (the midline is\n"
     "  the grid's, not the creature's). REFUSES AS VACUOUS at render_f3_gain 0\n"
     "  or context_source 0, either of which would make a null a false refusal.\n"
     "  Needs a genome with a context module; Tier::kLong, so verify's count\n"
     "  is untouched"},
    {"f3comp", 1200000, Expect::kRead, Tier::kLong,
     "  §47: SPREADING vs STRETCHING. Given three audible axes, is it better to\n"
     "  spread a vocabulary across them (2x2x2, 8 words) or stretch it over two\n"
     "  (3x3, 9 words)? Matched word count, index load, physics (f3 ON in BOTH\n"
     "  arms) and scorer (one three-formant joint error; the 3x3's words all\n"
     "  carry f3 at rest). Primary is delivered |dF1| between the EXTREME F1\n"
     "  levels, which both arms ask at 118 Hz -- NOT ctxgrid's sp1, which\n"
     "  averages over all pairs and so depends on grid shape. Tier::kLong"},
    {"f3seq", 1200000, Expect::kRead, Tier::kLong,
     "  §48: SEQUENTIAL teaching. §47 taught three axes AT ONCE and the\n"
     "  three-axis code lost -- breaking nine-axes note 4, which says teaching\n"
     "  stays SEQUENTIAL because two dimensions share one reward channel. Four\n"
     "  arms: the 2x2x2 taught one axis per session third at x1 and x3 budget,\n"
     "  plus §47's SIMUL and STRETCH arms UNCHANGED as reproduction checks.\n"
     "  Window is the FINAL THIRD, so F1 is the oldest lesson and the primary\n"
     "  is also a retention test. Clause 3 counts feedback per third, because a\n"
     "  schedule that never switched would make a sequential arm a one-axis\n"
     "  lesson and its null a false refusal. Tier::kLong"},
    {"axislev", 1, Expect::kRead, Tier::kLong,
     "  §41 run 2d: is f3's static cost to F1 LEVEL? Sweeps amplitude over 2x\n"
     "  at render_f3_gain 0 -- if F1's d' is flat there, a global level change is\n"
     "  invisible to this ruler, and a mechanism the ruler cannot see cannot have\n"
     "  produced one it did see, so level is REFUTED by deduction. Also carries\n"
     "  the positive control axisjit owed: freeze f2, audible in both conditions,\n"
     "  and measure F1, with an ORDERING prediction that can fail"},
    {"axisjit", 1, Expect::kRead, Tier::kLong,
     "  §41 run 2c: WHY does f3 cost F1 11.3%% of its d'? Holds an axis exactly\n"
     "  at rest instead of jittering it -- drawing and DISCARDING the deviate so\n"
     "  the RNG stream is untouched -- and asks how much of the cost comes back.\n"
     "  Carries its own null: the same freeze at render_f3_gain 0, where f3 is\n"
     "  inaudible and freezing it must do nothing. Three branches, three\n"
     "  candidate mechanisms: jitter inflation, static presence, or both"},
    {"axisear", 1, Expect::kRead, Tier::kLong,
     "  §41 run 2a: does the AIR carry the four axes axisgrid found at the\n"
     "  larynx? Until v83 the renderer had two resonators and bw = 90.0f\n"
     "  hardcoded, so f3 and the bandwidths reached no ear. Renders each axis\n"
     "  at its OWN learned reach through the creature's own cochlea and scores\n"
     "  an unbiased cepstral d', where 1.0 is ~76% in a 2AFC. Runs every pair\n"
     "  at render gain 0 AND 1, so the dose-response is in the same table"},
    {"aimslice", 600000, Expect::kRead, Tier::kLong,
     "  closes the loop on the REAL auditory slice rather than a noise model of\n"
     "  it, before a DNA change rests on the sigma projection. Four readouts --\n"
     "  the measured F1 band, all 32 bins, the population mean, and a WRONG band\n"
     "  with no F1 in it, which is the information control"},
    {"sensefit", 300000, Expect::kRead, Tier::kLong,
     "  what the creature's OWN error signal looks like: a CONTINUOUS own-F1\n"
     "  decoder off the auditory rate code, reporting the per-tick residual\n"
     "  sigma and its correlation time -- the two numbers aimsense needs and\n"
     "  selfcode never measured. Carries selfcode's FIXED-F1 control"},
    {"aimsense", 600000, Expect::kRead, Tier::kLong,
     "  aimfloor's bound used a PERFECT error signal. selfcode measured the\n"
     "  ear's own-F1 decode at 0.623 held-out. Corrupt the sensor on a ladder,\n"
     "  MEASURE the achieved accuracy with selfcode's own statistic, and cross\n"
     "  it with noise CORRELATION -- white error averages out, a decode's does\n"
     "  not. Moves the bound from the plant to the sensor"},
    {"aimfloor", 600000, Expect::kRead, Tier::kLong,
     "  is the 13 Hz precision floor the PLANT or the STATISTIC? aimhold and\n"
     "  aimpool refused feedback on a within-target sd that reads ~13 in every\n"
     "  arm with a sustained bias and ~21 in every arm without, at a gain that\n"
     "  was DERIVED. A 64x gain ladder, scrambled control paired on seed"},
    {"aimhold", 600000, Expect::kRead, Tier::kLong,
     "  can a PERFECT controller HOLD F1 at a target? The pre-flight for the\n"
     "  feedback experiment, minutes instead of an hour. 2x2 of feedback x IP,\n"
     "  because aimgain's backlash predicts an INTERACTION. Each closed arm has\n"
     "  a scrambled control separating information from drive. 6 creatures"},
    {"aimgain", 600000, Expect::kRead, Tier::kLong,
     "  WHERE the F1 actuator is linear and whether it is SYMMETRIC. stageprobe\n"
     "  put 61% of the usable swing in its first rung and never tested negative\n"
     "  k, so a feedback controller would be designed by extrapolating into an\n"
     "  unsampled region. Refuses if the swing cannot cover the creature's own\n"
     "  F1 jitter in BOTH directions. 6 creatures"},
    {"selfcode", 300000, Expect::kPass, Tier::kFast,
     "  does the ear encode the creature's OWN F1? selfloop measured the\n"
     "  RESPONSE and found a null; this asks whether the SIGNAL is there.\n"
     "  The control is `deaf`, which cuts the acoustic path and leaves every\n"
     "  internal one, so it IS the common-mode term. 6 creatures"},
    {"coderprobe", 300000, Expect::kPass, Tier::kFast,
     "the auditory front end carries one-of-eight at ceiling (0.981 against a\n"
     "  1.000 signal). PASSES while that holds: it is a regression check on the\n"
     "  ear, and it doubles as the gate that refused a sparse auditory coder"},
    {"g2cond", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: vocallearn's trial clock. Is the wall the formant readout or\n"
     "  conditionality? Asks it on G2's OWN contingency, criterion and class,\n"
     "  with the praised class depending on the word heard"},
    {"pgprobe", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: vocallearn's own minimum. Is the policy gradient's conditional\n"
     "  arm conditional, or a creature sitting between two alternating targets?\n"
     "  Controls `swap` against a target with MATCHED MARGINALS"},
    {"ctxsrc", 600000, Expect::kOpen, Tier::kLong,
     "derived: vocallearn's 2800-tick trial, and it needs at least 16 balanced\n"
     "  trials for a held-out split. The last piece of the Area X architecture:\n"
     "  areax has the HOST write the context slice, and this asks whether the\n"
     "  creature can derive it from what it heard AT THE MOMENT REWARD LANDS.\n"
     "  No learning. Bar is 0.75, derived from how a wrong index writes the\n"
     "  other context's table"},
    // kGuard, not kRead: §80 stage 8, the same kContext-refusal convention as
    // `absbar`. Read-only by design, but on the shipped genome it never gets to
    // read anything -- it returns false at the absent-module check in 0 s -- and
    // the teach tier counted that refusal as a defect.
    {"rpeprobe", 3400000, Expect::kGuard, Tier::kTeach,
     "derived: areax's own session, whose reward stream it decomposes. Prices\n"
     "  Gadagkar's per-context performance prediction error BEFORE building it:\n"
     "  node perturbation already subtracts a running baseline, and the only\n"
     "  difference is that this creature's is global. Read-only. Refuses the\n"
     "  mechanism if the contexts are already balanced"},
    {"partprobe", 600000, Expect::kPass, Tier::kLong,
     "derived: ctxsrc's session, whose trials and reward bins it reuses so that\n"
     "  only the partition RULE differs. Prices a LEARNED partition of the motor\n"
     "  state before it is built: supervised vs k-means vs v52's fixed cut, on\n"
     "  two feature spaces. Read-only. Bar is p >= 0.65, derived from (2p-1)\n"
     "  against the 65 Hz an oracle index buys"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"ctxscale", 13600000, Expect::kGuard, Tier::kTeach,
     "is the learned bias still GROWING with trials or has it found its\n"
     "  asymptote? Runs off/ema/ema-rnd at three budgets (1x, 2x, 4x) and gates\n"
     "  on whether dF1 above its matched-marginal control grows. Decides between\n"
     "  the two remaining leads: a longer run, or Kornfeld's compartments.\n"
     "  ALSO CARRIES, since 2026-10-31 and costing nothing extra: what the\n"
     "  centroid readout CANNOT see. `aligned` and `common-mode` name two of the\n"
     "  F1 group's n directions; the other n-2 are centred, inside the group, and\n"
     "  were never measured. `residual` is their norm and `seen` is aligned's\n"
     "  share of the two, pooled as a RATIO OF SUMS and jackknifed. Its null is\n"
     "  1/sqrt(n-1) = 0.277 -- the CENTRED subspace has n-1 dimensions -- not 0\n"
     "  and not 0.5. Prices what Keemink & van Rossum (2025) predicts a\n"
     "  population-vector readout over few neurons leaves behind. It is a\n"
     "  MAGNITUDE and does not show the residual carries the word"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"boundprobe", 13600000, Expect::kGuard, Tier::kTeach,
     "derived: ctxscale's session at ONE budget, because it reads the growth\n"
     "  curve INSIDE a session at 16 checkpoints instead of across three runs.\n"
     "  bias_ctx_ has NO leak, so a constant drift would grow the aligned\n"
     "  component LINEARLY; it grows at exponent 0.27-0.58. Tests the three\n"
     "  fingerprints -- drift decaying, pure diffusion, the perturb_max clamp\n"
     "  binding on a heavy tail -- and refuses if none of them fires. Not to be\n"
     "  confused with driftprobe, which asks about interference BETWEEN lessons"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"baseprobe", 27200000, Expect::kGuard, Tier::kTeach,
     "derived: boundprobe's session and checkpoints, because it asks what\n"
     "  boundprobe's phase 2 means. Aligned and outside growing at the same\n"
     "  exponent with gain frozen is node perturbation on its variance floor.\n"
     "  The shipped criterion delivers ONE BIT per trial; graded arms hand over\n"
     "  the magnitude too, divided by the creature's own mean deviation so the\n"
     "  arms match on |reward| and this is not a learning-rate sweep. Refuses if\n"
     "  no graded arm escapes phase 2, which would make 137 Hz the rule's floor"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"bankprobe", 3400000, Expect::kGuard, Tier::kTeach,
     "Andalman & Fee's daily consolidation of the AFP bias, checked against the\n"
     "  algebra that refuses it: the larynx reads live + bank, and consolidation\n"
     "  leaves that sum exactly unchanged. The arms must be INDISTINGUISHABLE;\n"
     "  a divergence past 1 SE means a premise is wrong, which is the result\n"
     "  worth having. Short on purpose"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"ctxgain", 13600000, Expect::kGuard, Tier::kTeach,
     "THE EIGHTH ROUTE, and the only one that does not try to make the bias\n"
     "  bigger. DNA v54 mode 1: one gain per articulator group per context, 18\n"
     "  parameters instead of 252, on the ramp the centroid readout responds to.\n"
     "  Same rule, same reward; the update is the group MEAN so drift is unchanged\n"
     "  and diffusion falls by sqrt(14). Predicts dF1 119 -> 186 Hz. Gates on dF1\n"
     "  paired by seed, NOT on aligned -- mode 1 forces alignment by construction"},
    // kOpen, not kRead: §80 stage 8. It CAN return false for a MEASURED reason --
    // `passed < 0`, meaning no arm cleared 2 SE on BOTH of its gates -- and a
    // measured false is exactly what the enum's rule says disqualifies kRead. FAIL
    // is the measured answer on 36 seeds on BOTH DNA v74 and v75 (§80 stage 7 ran
    // it on each), and the day an arm rescues the lesson is the news kOpen exists
    // to print. Its own `why` below says it GATES, which an instrument does not do.
    // This is the rule's third clause and not the absent-module class: "has a real
    // bar it does not yet clear -> kOpen". Nothing is absent here; it RAN.
    {"interleave", 5600000, Expect::kOpen, Tier::kLong,
     "derived: retain's protocol and length, run as eight arms. A conflicting\n"
     "  lesson wipes a taught sound to 0.22; does replaying the OLD lesson during\n"
     "  sleep rescue it? Decomposes the two things that must both hold -- the\n"
     "  buffer still holding lesson A (an oracle: reward selection cannot keep\n"
     "  it) and replay actually reinforcing something (DNA v55 replay_credit).\n"
     "  Gates on retention AND err-after paired, because retention is a ratio an\n"
     "  arm can inflate by simply learning less"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"orthoname", 3400000, Expect::kGuard, Tier::kLong,
     "orthovocab showed two SEQUENTIAL lessons on different axes coexist (77%\n"
     "  less damage, 10.7 SE). Naming is SIMULTANEOUS and conditional. Does\n"
     "  spreading a vocabulary across articulators make it reachable? collide\n"
     "  moves both words along F1; ortho moves one along F1 and one along F2,\n"
     "  MATCHED on target separation so neither is handed the score. Matched\n"
     "  marginal per encoding, contexts ON in every arm. 36 seeds"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"travelsweep", 3400000, Expect::kGuard, Tier::kLong,
     "orthoname says this creature NAMES with contexts on -- nearest-target\n"
     "  0.958 vs matched marginals at 0.389 and 0.542 -- but its targets sat\n"
     "  0.29 log units from rest and the shipped vowels are 0.89 apart. Sweeps\n"
     "  target separation 0.29/0.58/0.89/1.20 on F1 and asks how much of the\n"
     "  demanded separation the voice actually DELIVERS. Gates on delivered\n"
     "  separation, not the nearest-target fraction, which straddles rest and is\n"
     "  therefore a sign test invariant to the demand. Matched marginal at every\n"
     "  rung, contexts ON throughout. 36 seeds"},
    // THE ABSENT-kContext CLASS -- the canonical note, referenced by every other
    // row in it. §80 stage 8, 2026-11-19.
    //
    // TWENTY-NINE specs refuse because the shipped genome has no kContext module:
    // SIX in kLong and TWENTY-THREE in kTeach. Each was MEASURED, not assumed --
    // every one returns false in 0-1 s on the shipped genome, before any
    // simulation, at its own module check (the kTeach rows under a 15 s cap, the
    // kLong rows at 0.0 s each in results/n80-verify-long.log). They were
    // registered THREE WAYS before this, which is the defect:
    //
    //   was kRead (16)  absbar                                         (kLong)
    //                   bankprobe baseprobe baseref boundprobe ctxfactor
    //                   ctxgain ctxgrid ctxvocab dirbudget dlvry exsweep
    //                   ippool poolbeta rpeprobe silence               (kTeach)
    //   was kOpen (13)  orthoname travelsweep staircase chase ctxretain (kLong)
    //                   areax ctxfour ctxlearn ctxscale ctxself echoname
    //                   ipctx tutorgrid                                (kTeach)
    //
    // ALL 29 NOW READ kGuard, which is what this project's OWN WRITTEN RULE says
    // (ROADMAP open item 11, 2026-10-30): "produces a number -> kPass; refuses
    // because a mechanism is off or a module is absent -> kGuard; has a real bar
    // it does not yet clear -> kOpen." `duty` (kLong) and `v1probe`,
    // `apicalprobe`, `oscprobe` (kFast) are already kGuard for exactly this.
    //
    // The kRead sixteen were the ones breaking the gate: a kRead false is counted
    // as a gate FAILURE while its own message calls it "apparatus, not content",
    // so they made `verify-long` unable to print PASS on ANY creature, and
    // `verify-teach` likewise, on a genome that omits contexts ON PURPOSE. The
    // kOpen thirteen were already green but mislabelled: an absent module is not
    // an unmet bar. kRead stays right for an instrument that SHOULD be able to
    // read here and whose false is therefore news -- `hush` and `repdrift` keep
    // it, and repdrift's self-check is what caught DNA v75.
    //
    // absbar also has gates of its own -- "is the distance visible", "can the
    // rule still learn" -- so kRead was wrong on the enum's rule as well.
    //
    // THE PART OF THE RULE THAT IS NOT SOLVED, AND IS THEREFORE DISCLOSED. Open
    // item 11 names it: kGuard is correct for THIS genome only. These 29 exist to
    // be run on a context genome (tools/genome_add_context.py), where they DO
    // measure -- and there a guard that starts passing is reported as "the
    // mechanism it watches is no longer off", so all 29 would cry wolf at once.
    // No Expect value encodes "expected FAIL on this genome, expected PASS on
    // that one", and the project's standing rule for that case is that a label
    // correct on only SOME genomes MUST BE PRINTED. So run_verify now prints the
    // guard count with the sentence that their expectation is relative to the
    // genome in hand. A skip the summary counts separately is the better long-term
    // shape; it is a harness change and deliberately not in this fix.
    {"absbar", 3400000, Expect::kGuard, Tier::kLong,
     "travelsweep found the shipped bar BIT-IDENTICALLY blind to target\n"
     "  distance past ~0.6 log units: it is an EMA of the creature's own error,\n"
     "  so a further target only adds a constant, which cancels. Can any bar\n"
     "  ask? Derived first: linear is PROVABLY invariant (the constant\n"
     "  multiplies E[u]=0), quadratic has a term scaling with distance, a hard\n"
     "  bar makes reward constant past it. Two gates: is the distance visible\n"
     "  (0.89 vs 1.20, same seed), and can the rule still learn (taught vs its\n"
     "  own matched marginal). 36 seeds"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"staircase", 3400000, Expect::kGuard, Tier::kLong,
     "if the BAR cannot ask for distance, move the TARGET. Tumer & Brainard\n"
     "  step a songbird's pitch threshold each morning rather than setting it\n"
     "  far and waiting -- and our invariance holds only while the creature\n"
     "  never crosses its target, so a ramp keeps the demand visible. jump sits\n"
     "  at 0.89 from trial 0; stair ramps 0.15 -> 0.89 over the first half then\n"
     "  HOLDS, so the scored late third is at the same final target in both.\n"
     "  A null revives ceiling-is-an-exponent, so it is worth running either\n"
     "  way. Matched marginal per protocol. 36 seeds"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"chase", 3400000, Expect::kGuard, Tier::kLong,
     "three ways of asking for more distance have failed and all three failed\n"
     "  the SAME way -- the target stopped being straddled. This is the target\n"
     "  that cannot: placed at the 20th and 80th percentiles of the creature's\n"
     "  OWN recent F1, recomputed every 50 trials, so it already reaches each a\n"
     "  fifth of the time and the quantiles follow it outward. That is the\n"
     "  songbird rule -- the threshold is set from the bird's pitch\n"
     "  distribution. A null here is unambiguous and exhausts the protocol\n"
     "  account. 36 seeds"},
    {"compartprobe", 5600000, Expect::kOpen, Tier::kLong,
     "GATES a decoder build instead of starting it. mask-unaffordable says\n"
     "  blocking a quarter of the F1 group costs 59% of the lesson, for two\n"
     "  reasons it could not separate: blocked neurons still PERTURB, and they\n"
     "  are still READ. set_explore_block silences exploration on a range\n"
     "  without touching anything else, so freeze alone is (a)+(b) and freeze\n"
     "  plus silence is (b) -- the difference is (a), exactly. If the noise is\n"
     "  most of it, a per-compartment readout removes precisely that and the\n"
     "  build is worth its cost. 36 seeds"},
    {"blockfloor", 5600000, Expect::kOpen, Tier::kLong,
     "compartprobe refuted both reasons for mask-unaffordable's 59%, leaving a\n"
     "  cost that is ALL-OR-NOTHING with no account. Every width ever measured\n"
     "  was LARGE -- 25/50/75%. Nobody has blocked ONE neuron of the F1 group's\n"
     "  fourteen. If one costs what four costs, the cost is in the MECHANISM and\n"
     "  set_reward_block is the suspect, exactly as set_reward_mask once was.\n"
     "  Widths sit at midpoints so each arm blocks a known count, and the count\n"
     "  is printed rather than trusted. 36 seeds"},
    {"phaseteach", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: vocallearn's teaching length, because it IS a teaching session.\n"
     "  Can a taught utterance occupy two PHASES of the creature's own gesture?\n"
     "  DNA v56+v57's half-centre already sweeps F1 freely at 30-44 SE with no\n"
     "  reward; the 0.22 wipe is two lessons fighting over ONE value of F1. This\n"
     "  picks the reward target PER TICK from which half of the F1 group is\n"
     "  winning, so the lessons get different INSTANTS of a shared axis. Needs a\n"
     "  genome with halfcenter_gain > 0 -- results/hc-phase.toml -- and refuses\n"
     "  if the half-centre reports no phase or has settled on one winner. The\n"
     "  evidence is the IDENTITY-minus-SWAPPED mapping contrast, because the\n"
     "  oscillator contributes to both equally and cancels from the difference."},
    {"dutyname", 3400000, Expect::kPass, Tier::kTeach,
     "derived: vocallearn's own budget, because it runs vocallearn sessions and\n"
     "  must be comparable with them. Asks what `duty` could not: that run showed\n"
     "  the INDEX survives a freeze between words and bit F2 even improves, but\n"
     "  the index is not the job -- it says nothing about whether reward can still\n"
     "  TEACH under gating. Two arms, one variable: ungated, against a freeze from\n"
     "  tick 1700, the shortest window leaving the word (0-900) and the reward\n"
     "  window (900-1700) untouched. The statistic is a RATIO OF SUMS with a\n"
     "  jackknife rather than a mean of per-creature percentages, which this\n"
     "  project measured as ~10x tighter. Tier::kTeach, so `verify` is unchanged.\n"
     "  VOID if the ungated arm shows no lesson: a gated arm cannot preserve what\n"
     "  was not there, and vocallearn's single-creature +24 Hz does not license\n"
     "  assuming one on an n=18 panel."},
    {"duty", 1200000, Expect::kGuard, Tier::kLong,
     "derived: ctxaxis's budget, because it reuses ctxaxis's statistic and must\n"
     "  be comparable with it -- 1200000 ticks is 428 trials, 107 per word, which\n"
     "  is partprobe's own per-word count on this feature space. Asks the only\n"
     "  power question `cost` left open: that run put 9.054e5 ops/s at 293x to\n"
     "  276,000x BELOW a chip's 250-500 mW ACTIVE FLOOR, so operations are not the\n"
     "  bill and being AWAKE is -- and the creature currently runs awake 100% of\n"
     "  the time. Freezes it between words (no ear, no step, so no state decays\n"
     "  and no internal time passes) while still rendering the world every tick,\n"
     "  and reads the index's per-bit held-out accuracy. The risk is DERIVED from\n"
     "  the kernel's own time constant: the index EMA has a 1000-tick tau, so\n"
     "  awake the post-reward silence decays it to 33% and frozen to 100%, which\n"
     "  should carry the previous word into the next one. A pass makes gating free\n"
     "  and the deployment win arithmetic; a loss names a cheap local fix, decay\n"
     "  on WAKE by elapsed time. GUARD, in v1probe's sense: dna/default.toml has no\n"
     "  context module, so this REFUSES there and failing is the right answer --\n"
     "  point it at results/ctxgrid.toml or a trimmed descendant to get a number."},
    {"leakprobe", 120000, Expect::kPass, Tier::kFast,
     "DNA v72. DERIVES `leak_learn_rate` instead of guessing it, which is what\n"
     "  four guessed constants in this project have each cost a run for. Sweeps the\n"
     "  rate over five decades at fixed `leak_perturb`, and for each reads the two\n"
     "  numbers that decide whether a rate is usable: the fraction of cash-ins with\n"
     "  |leak_log| against its ceiling, and how far the learned offset travelled at\n"
     "  all. A rate is usable when the offset MOVES and does not PIN.\n"
     "  Criterion: such a rate exists. It is a real pass/fail and not an\n"
     "  instrument's `kOpen` -- if every rate either saturates or does nothing, the\n"
     "  channel is unusable at this `leak_perturb` and this FAILS, which is the\n"
     "  answer. `ipctx` is why saturation is the gate: it measured IP on the larynx\n"
     "  pinning 25-83% of neurons at `threshold_max` under drive"},
    {"cost", 120000, Expect::kPass, Tier::kLong,
     "derived: the default minimum, because this measures a RATE and not an\n"
     "  effect -- 120000 ticks is 120 s simulated, which is dozens of trials and\n"
     "  far more than a per-second count needs to settle. The stated goal is a\n"
     "  small creature on LOW POWER and nothing has ever measured the second\n"
     "  half: footprint reports bytes and says this project has no memory budget.\n"
     "  Counts synapse-visits in two kinds -- DELIVERY, event-driven, a spike\n"
     "  walking its fan-out; and BOOKKEEPING, dense, the plasticity loop walking\n"
     "  every synapse every tick whether or not anything spiked. The headline is\n"
     "  their ratio, which needs no energy constant or hardware model because it\n"
     "  is two counts in the same unit from one run. Synapse-visits are NOT\n"
     "  joules and this must not be quoted as watts. No bar and no pass/fail:\n"
     "  there is no budget to measure against, and inventing one would be the\n"
     "  fitted-verdict mistake."},
    {"ctxaxis", 1200000, Expect::kPass, Tier::kLong,
     "derived: partprobe's own per-word trial count, at four words. That probe\n"
     "  reads the same feature space on TWO words at 600000 ticks, which is 107\n"
     "  trials per word; four words at the same per-word count is 1200000. Asks\n"
     "  the question the oracle chain left: F1's bit is worse than F2's, and the\n"
     "  two candidate causes COINCIDE on that axis -- 118 Hz of separation where\n"
     "  F2 has 300, and a derived index recovering 46% of the oracle's bit where\n"
     "  F2 recovers 62%. This separates them, read-only, by scoring each BIT\n"
     "  separately against a held-out half: a supervised CEILING on the ear's own\n"
     "  feature, then the kernel's clustering rule, then the same rule with the\n"
     "  init, the per-channel scale and the overall magnitude each removed in\n"
     "  turn. An asymmetric ear means the limit is RESOLUTION and sends this to a\n"
     "  different build; a symmetric ear with an asymmetric partition means the\n"
     "  limit is the RULE, and the transform columns name the component."},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"ctxfactor", 6800000, Expect::kGuard, Tier::kTeach,
     "derived: ctxgrid's budget, because it trains on ctxgrid's four words and\n"
     "  needs four words' worth of trials. Prices a FACTORED context gain before\n"
     "  one is built. Every context currently owns independent parameters --\n"
     "  bias_ctx_ and gain_ctx_ both index by active_ctx_ -- so the creature\n"
     "  cannot generalise across contexts, which is the likeliest cause of\n"
     "  tutorgrid's generational decay. Parameters per FEATURE would fix it and\n"
     "  are only free if the learned table is already ADDITIVE. For a 2x2 that\n"
     "  decomposition is exact and orthogonal, and the null is DERIVED: four rows\n"
     "  carry one mean and three orthogonal contrasts, so chance for the\n"
     "  interaction share is 1/3. One trained creature per arm, read afterwards --\n"
     "  no new mechanism, and the cheapest thing that can kill or confirm a build."},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"tutorgrid", 6800000, Expect::kGuard, Tier::kTeach,
     "derived: ctxgrid's own budget. Four words need four words' worth of\n"
     "  trials and ctxgrid read 2428 of them, which is 6.8M ticks -- half that\n"
     "  would give a four-word run two words' worth of data per word. Composes\n"
     "  two things that each WORK: ctxgrid names four signals on both articulator\n"
     "  axes with a HOST index (F1 5.6 SE, F2 4.0 SE at n=36), and tutorwide\n"
     "  transmits TWO between distinct individuals with the pupil deriving its\n"
     "  OWN index and no loss over four generations. Nobody has run them together.\n"
     "  Generation 0 runs twice, on a host index and a derived one, so a failure\n"
     "  says WHICH unknown failed instead of leaving the run uninterpretable. The\n"
     "  flip arm is not optional: the tape re-imposes the host's width on both\n"
     "  axes, so only an ALTERNATING sign distinguishes an inherited mapping from\n"
     "  a re-imposed one, and that needs three generations to observe."},
    {"tutorwide", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: vocallearn's teaching length, run THIRTEEN times per chain --\n"
     "  five generations, three chains sharing generation 0. tutorchain found the\n"
     "  convention decaying to nothing, which does NOT establish that the channel\n"
     "  loses information: a tutor says less than it was asked, so each pupil\n"
     "  inherits a smaller task, and a WIDTH-LIMITED channel losing nothing\n"
     "  produces a decaying series too. `wide` keeps the tutor's own vowel centre\n"
     "  and re-spreads it to the host's log distance, so the MAPPING propagates\n"
     "  and the WIDTH is held fixed. `wide-flip` exchanges the labels at every\n"
     "  step, because a re-imposed width hands every pupil a wide target whatever\n"
     "  its tutor said -- so without it a holding series could carry no inherited\n"
     "  information at all. Alternation is scored PER GENERATION, correcting\n"
     "  tutorchain's single mean that was diluted by its own dead terms."},
    {"tutorchain", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: vocallearn's teaching length, run NINE times per chain -- five\n"
     "  generations, two chains sharing generation 0. tutor showed one creature\n"
     "  teaching another at 5.3 SE with the distinction narrowing +96.1 -> +25.6\n"
     "  Hz, and ONE generation cannot tell a DECAY that reaches zero from a\n"
     "  CONVENTION settling at some narrow width. Each generation's tape is the\n"
     "  previous generation's own production, every generation a different seed.\n"
     "  The series is the measurement: dF1 per generation plus the ratio of SUMS\n"
     "  at each step with a jackknife SE, never a mean of per-creature ratios and\n"
     "  never a fitted rate. The control is a POSITIVE prediction: `flip` swaps\n"
     "  the labels at every step, so a real chain must ALTERNATE sign -- much\n"
     "  harder to hit by accident than a null."},
    {"tutor", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: vocallearn's teaching length, run TWICE per creature -- a tutor\n"
     "  and a pupil. Can one creature teach another? Generation 0 gets the\n"
     "  shipped lesson, its produced vowels are measured, and generation 1 -- a\n"
     "  DIFFERENT seed, so its own wiring and noise -- both HEARS those vowels\n"
     "  and is REWARDED toward them. Not a heard-target lesson, which is a\n"
     "  measured null here (+24% fixed vs -0.1% heard); the tutor supplies both\n"
     "  channels. The quantity is dF1, the formant difference the creature\n"
     "  produces for the two words. The control is `swap`: the same two tutor\n"
     "  vowels with the labels exchanged, so acoustics and spread are identical\n"
     "  and only the mapping is destroyed. No genome is passed and nothing is\n"
     "  bred -- n_max re-rolls the wiring, so a bred genome voids every anchor."},
    {"axisphase", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: vocallearn's teaching length, because the quantity is its own.\n"
     "  Every refused phase-teaching run asked for two values of ONE formant,\n"
     "  read through ONE rate-weighted centroid -- which conflates two things no\n"
     "  run has separated: a lesson cannot address an INSTANT, or two lessons\n"
     "  cannot share one CENTROID. capacity measured orthogonal lessons coexisting\n"
     "  where same-axis ones collide (0.84 kept vs 0.22) and F1/F2 come from two\n"
     "  SEPARATE population-coded groups, so this asks phase 0 about F2 only and\n"
     "  phase 1 about F1 only -- the two halves of /i/, a target already proved\n"
     "  reachable -- against a same-axis baseline reproduced in-run. Run on\n"
     "  results/hc-phase-fast.toml."},
    {"phasemask", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: the same teaching length as vocallearn, because the quantity is\n"
     "  vocallearn's. The lesson cannot aim a gesture and neither the credit\n"
     "  pathway nor the gesture is the reason -- a fast-teacher oracle satisfied\n"
     "  resolution and delivery together and the contrast stayed null, and\n"
     "  teaching leaves the gesture's amplitude intact. What is left is the\n"
     "  readout: F1 is one rate-weighted centroid and both phases are read\n"
     "  through it. This confines reward-driven credit to the half of the F1\n"
     "  group currently WINNING, via set_reward_block -- NOT set_reward_mask,\n"
     "  which allows a range and freezes every other group and module. The\n"
     "  control is the design: the same block, same duty, same switching rate, on\n"
     "  a clock that is not the gesture, because confining credit costs the\n"
     "  lesson on its own and only ALIGNMENT is informative. Both oracles are\n"
     "  host-side with no genome field, so the pinned hash does not move. Run on\n"
     "  results/hc-phase-fast.toml, whose 100 ms window puts the eligibility\n"
     "  being spent in the same phase as the block that gates it."},
    {"hcsweep", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: the same teaching length as vocallearn and phaseteach, because the\n"
     "  quantity IS vocallearn's -- error early minus late. Is there an operating\n"
     "  point where the GESTURE and the LESSON both work? phaseteach found that\n"
     "  turning the half-centre on costs 0.1732 +/- 0.0140 of the fixed-target\n"
     "  lesson, 12.3 SE, and the point that cost it was tuned for F1 swing alone.\n"
     "  Sweeps halfcenter_gain and reads BOTH per gain: the lesson from a fixed-\n"
     "  target arm and the gesture from a phase arm. A gain-0 arm is deliberately\n"
     "  absent -- fatigue alone silences the voice and inhibition alone runs away,\n"
     "  so the two cannot be separated by ablation at all. Bar fixed in advance:\n"
     "  some gain must clear half the half-centre-off reference while keeping the\n"
     "  alternation live and balanced. Run on results/hc-phase.toml."},
    {"blockwhere", 5600000, Expect::kPass, Tier::kLong,
     "blockfloor found ONE neuron of fourteen costs 30% of the lesson and four\n"
     "  cost 57%. Is that about HOW MANY cells are blocked or WHICH ONES? Every\n"
     "  block ever measured here took the TOP of the group, and read_group\n"
     "  weights neuron i by (i-begin+0.5)/n -- so the top cells are the best\n"
     "  levers for moving a weighted mean. ONE neuron in every blocked arm, at\n"
     "  top / middle / bottom, so count is fixed and only position differs. If\n"
     "  the middle is cheaper, mask-unaffordable's 59% was a fact about WHERE\n"
     "  the mask was put and write separation reopens. 36 seeds"},
    {"blockanchor", 5600000, Expect::kOpen, Tier::kLong,
     "blockwhere showed ONE neuron costs 30% at the top of the F1 group and 7%\n"
     "  in the middle. Does that survive at a USEFUL size? The two complementary\n"
     "  halves are exactly what a separated pair of lessons would occupy. Read\n"
     "  carefully: a cheap bottom half with an expensive top does NOT make\n"
     "  separation affordable -- it says the leverage sits at one end and only\n"
     "  one lesson can have it, which points at making the readout uniform\n"
     "  rather than at finding a cheaper place for a mask. 36 seeds"},
    {"leverprobe", 5600000, Expect::kRead, Tier::kLong,
     "CHECKS ONE OF MY OWN CLAIMS. The leverage law that explained blockanchor's\n"
     "  53-vs-9 was FITTED to three one-neuron costs and fails the two half-block\n"
     "  costs from the same run -- it predicts a ratio of 3.48 where 5.89 was\n"
     "  measured, and no centroid position in [0,1] reaches 5.89. This measures\n"
     "  what that law assumed (the centroid position, the per-neuron weights) and\n"
     "  the thing that should actually predict a block's cost: how much each\n"
     "  neuron's rate MOVES while the lesson is learned. Read-only. stageprobe\n"
     "  predicts a FLAT profile, which refuses the rate account too. 12 seeds"},
    {"blockflip", 5600000, Expect::kRead, Tier::kLong,
     "DOES THE ASYMMETRY FOLLOW THE TARGET? leverprobe found the lesson is\n"
     "  learned by SILENCING the upper half of F1 -- but the shipped target sits\n"
     "  BELOW rest, and dragging a centroid down means suppressing high-position\n"
     "  cells. Teach a target as far ABOVE rest and block the same two halves.\n"
     "  DIRECTION predicts the asymmetry reverses; STRUCTURE predicts the upper\n"
     "  half stays expensive. Opposite signs, both cannot survive. F2 is held\n"
     "  constant so only F1 direction differs. 30 seeds"},
    {"gapwrite", 5600000, Expect::kRead, Tier::kLong,
     "DOES LESSON B UNDO LESSON A, OR WRITE BESIDE IT? blockflip showed the\n"
     "  creature silences whichever half is on the wrong side of the target, which\n"
     "  suggests opposite-side lessons write to different halves. retain refutes\n"
     "  that on its face -- its lessons ARE opposite and it wipes at 0.22. B starts\n"
     "  from A's endpoint, where the upper half is already at ~1.6 Hz, so it can\n"
     "  suppress the lower further or RESTORE the upper, which is undoing A. The\n"
     "  A-idle arm leaves the gap unrewarded so passive relaxation cannot be read\n"
     "  as B's doing. 12 seeds"},
    {"axiscollide", 5600000, Expect::kRead, Tier::kLong,
     "IS IT THE ANGLE OR THE DISTANCE? gapwrite showed B undoes A by restoring\n"
     "  the neurons A silenced, so retention should turn on how much B's target\n"
     "  requires A's AXIS to move, not on how far apart the targets are. That\n"
     "  would cover retain's 0.22 and capacity's 0.84 with one account. f1-full\n"
     "  and f2-full are the SAME L1 distance in opposite axes -- the cleanest\n"
     "  contrast. Retention is read on the F1 axis so an F2-only lesson is not\n"
     "  scored as destroying A. 20 seeds"},
    {"axisfree", 5600000, Expect::kRead, Tier::kLong,
     "IS A LESSON SILENT ABOUT A'S AXIS FREE? axiscollide could not say, because\n"
     "  its orthogonal arms set the second target's F1 to A's OWN F1 target and so\n"
     "  REAFFIRMED A's axis instead of saying nothing about it. This uses\n"
     "  second_axis so the gap rewards ONE formant: f2-axis is silent about F1,\n"
     "  f1-axis is the pure demand on it. keep and f1-full are carried over as\n"
     "  anchors. 20 seeds"},
    {"axispower", 5600000, Expect::kRead, Tier::kLong,
     "THE ORTHOGONAL CLAIM AT ADEQUATE POWER. axisfree replicated the LEVEL\\n"
     "  (f2-axis ~1.0 in two families) but not the CONTRAST (+5.7 SE then +2.0).\\n"
     "  The F1 arms are the noisy ones: per-seed SD ~1.63, so n=20 gives SE 0.365\\n"
     "  and n=60 gives ~0.21. Third independent seed family; do NOT pool with the\\n"
     "  two that generated the hypothesis. 60 seeds"},
    {"bumpwalk", 1200000, Expect::kOpen, Tier::kTeach,
     "DOES THE F1 GROUP FORM A BUMP? A talking creature needs syllables and this\n"
     "  one holds a vowel. The articulator and the centroid both PASS syllable-rate\n"
     "  change (the genome's dwell sweep: F1 sd 70 Hz at a 120 ms dwell); nothing\n"
     "  upstream produces any. Null is ANALYTIC: a uniform group has positional SD\n"
     "  1/sqrt(12) = 0.2887. Run with vocal lateral_gain 0.0 and 0.020 and compare.\n"
     "  Stage 0 of the WLC/CPG route; refuses it cheaply if no bump forms. 12 seeds"},
    {"babblerhythm", 1200000, Expect::kOpen, Tier::kTeach,
     "DOES THE VOICE ALREADY HAVE A SYLLABIC RHYTHM? Every sequence attempt here\n"
     "  aimed at the FORMANT path (tau 800 ms, cannot carry a syllable). The\n"
     "  GLOTTIS is tau 60 ms and can -- amplitude and voicing are both smoothed\n"
     "  with the FAST constant, only vowel identity is slow. MacNeilage: frames\n"
     "  before content. `duty cycle 0.50` says how OFTEN it is on, not how fast it\n"
     "  alternates; a drone and a babble both read 0.50. 12 seeds"},
    {"framecopy", 1200000, Expect::kOpen, Tier::kTeach,
     "CAN THE CREATURE CATCH A RHYTHM FROM ITS CAREGIVER? babblerhythm showed the\n"
     "  voice DRONES, so the frame must come from somewhere. The caregiver says ONE\n"
     "  STEADY VOWEL switched on and off -- frame, not content, on the tau 60 ms\n"
     "  glottal path. An ORACLE arm injects the rhythm straight into the vocal\n"
     "  groups to measure the chain ceiling, so a flat `heard` can be told from a\n"
     "  chain that cannot carry one. Local-SNR statistic, no 1/f fit. 12 seeds"},
    {"framehold", 1200000, Expect::kOpen, Tier::kTeach,
     "DOES THE RHYTHM OUTLAST THE CAREGIVER? framecopy looked spectacular and was\n"
     "  the shipped listening reflex: the baby stops babbling while it hears, so its\n"
     "  voice squares up at the caregiver's rate. An interrupt, not a frame. This\n"
     "  pulses 4 s then goes SILENT and measures the f-component during the silence\n"
     "  -- the M1b logic that separates an echo from a pass-through. Every f tiles\n"
     "  the block in whole cycles so concatenated holds keep phase. 12 seeds"},
    {"voiceprobe", 600000, Expect::kRead, Tier::kLong,
     "WHAT IS THE TIME STRUCTURE OF THE VOICING GATE? The creature's own silences\n"
     "  schedule an F1 anchor ~35%% better than a 4.5 Hz jaw, and that schedule\n"
     "  SATURATES -- so what caps it is when it falls silent, never measured. Duty is\n"
     "  on record (0.67) but a fraction is not a structure. PRIMARY: mean voiced\n"
     "  stretch, predicted 172 ms BEFORE the run from drift = gain*sigma*T. And the\n"
     "  CV decides rhythm vs schedule. Control is ARITHMETIC: raising\n"
     "  voicing_threshold cannot admit more frames. 12 seeds x 5 arms"},
    {"syllf1b", 600000, Expect::kOpen, Tier::kTeach,
     "THE REPLICATION OF `syllf1` ON A FRESH SEED FAMILY. Same arms, twelve creatures\n"
     "  nothing has been measured on. What is being replicated was named in advance:\n"
     "  the phase-locked gate carrying MORE per-cycle F1 range than an always-on leak\n"
     "  reaching the SAME cycle-start drift. 12 seeds x 10 arms"},
    {"syllf1", 600000, Expect::kOpen, Tier::kTeach,
     "DNA v66: DOES THE JAW CYCLE ORGANISE F1? v65's jaw tracked its own frequency\n"
     "  at 0.86 and drove AMPLITUDE alone, so the frame and the content channel had\n"
     "  no relation. v66 gates the v62 F1 integrator on jaw PHASE -- integrate while\n"
     "  the jaw opens, anchor toward rest while it closes. PRE-REGISTERED: sd of\n"
     "  cycle-start F1 must fall against the same jaw UNGATED while per-cycle range\n"
     "  does not collapse; either alone is a mute dial. Untaught, silent room.\n"
     "  12 seeds x 5 arms"},
    {"salrew", 1200000, Expect::kOpen, Tier::kTeach,
     "WARLAUMONT'S REWARD, BUILT: praise when auditory salience clears a bar that\n"
     "  ratchets on the creature's own hit rate, no target anywhere. The PRIMARY is\n"
     "  NOT salience but the syllable-band modulation depth of the produced\n"
     "  envelope -- salience can rise by getting louder or noisier and neither is a\n"
     "  syllable. Control is YOKED praise: the taught arm's reward times replayed,\n"
     "  identical rate and timing, only the contingency differs. 12 seeds x 3 arms"},
    {"salience", 600000, Expect::kPass, Tier::kLong,
     "THE GATE ON WARLAUMONT'S REWARD, before any reward is built. Warlaumont &\n"
     "  Finnegan (2016) get canonical babbling from R-STDP with NO target and no\n"
     "  CPG, rewarding summed spectrotemporal TRANSIENTS against a staircase on\n"
     "  the creature's own hit rate. A reward can only grade what it can tell\n"
     "  apart, so: do this creature's vocalisations VARY on that measure? Summed\n"
     "  |frame-to-frame change| of the mel spectrogram on its own voice, with a\n"
     "  caregiver arm for scale and a silence arm for the floor. 12 seeds"},
    {"selfloop", 1200000, Expect::kOpen, Tier::kTeach,
     "HOW LONG IS larynx -> ear -> larynx? The closed-loop direction is gated\n"
     "  on this and `loop-latency` could only SUM it -- 165 ms under v62, 905\n"
     "  under the position decoder, against ~200 ms for a gesture, with two of\n"
     "  four terms estimated. Altered auditory feedback (Houde & Jordan): shift\n"
     "  the F1 the creature hears OF ITSELF on a square wave, silent room, and\n"
     "  cross-correlate produced F1 against the shift at lag. Dose-response on\n"
     "  shift size plus a self_gain=0 structural null. 12 seeds"},
    {"glide", 1200000, Expect::kOpen, Tier::kTeach,
     "DOES THE VOICE FOLLOW A MOVING TARGET? `struct Word` is three scalars and\n"
     "  every caregiver render passes constants, so nothing this creature has heard\n"
     "  has EVER changed while sounding: a long line of work asked whether the brain\n"
     "  can GENERATE a sequence and none asked whether it can FOLLOW one. The rate is\n"
     "  DERIVED -- the formant pole is tau 800 ms, so a human diphthong passes at\n"
     "  |H| 0.06 and running it there would refute the wrong thing. Arms at\n"
     "  4000/1600/400 ms; the caregiver's amplitude is CONSTANT so the listening\n"
     "  reflex has no envelope to copy. No reward. 12 seeds"},
    {"adaptclock", 1200000, Expect::kOpen, Tier::kTeach,
     "DOES A FATIGUE CURRENT MAKE THE LARYNX KEEP TIME? (DNA v56) Nothing in the\n"
     "  per-neuron state is a spike-triggered hyperpolarising process with its own\n"
     "  time constant, and the genome's timescale ladder has a hole from ~60 ms to\n"
     "  ~800 ms with a syllable in it. A half-center needs mutual inhibition PLUS\n"
     "  fatigue; this larynx has had the inhibition since v32 and never the fatigue.\n"
     "  FREE-RUNNING -- no caregiver ever, since a kicked rhythm dies with its\n"
     "  driver. Primary is that peak frequency MOVES with tau_a, not that it is\n"
     "  large: a peak fixed at 3 Hz is the old resonance re-measured. 12 seeds"},
    {"halfcenter", 1200000, Expect::kOpen, Tier::kTeach,
     "BOTH INGREDIENTS AT ONCE (DNA v56 + v57). adaptclock added fatigue at the\n"
     "  derived constant and found no clock. Re-reading Matsuoka 1985 found the\n"
     "  mistake: mutual inhibition ALONE settles, ADAPTATION is what makes it\n"
     "  oscillate -- both, wired as two mutually inhibiting populations, which this\n"
     "  larynx has never had. A 2x2 in which the theory makes TWO NULL predictions,\n"
     "  so the primary is an INTERACTION. And the readout is the signature itself:\n"
     "  a half-center ALTERNATES, so corr(lower half, upper half) must go NEGATIVE,\n"
     "  which a resonance cannot fake -- it moves both halves together. 12 seeds"},
    {"regionband", 3400000, Expect::kOpen, Tier::kTeach,
     "DOES A SATISFIED LESSON STOP WIPING THE ONE BEFORE IT? The shipped teacher\n"
     "  rewards e < base with base an EMA of the creature's own error -- a bar that\n"
     "  chases it, so the reward never saturates and a lesson never stops demanding.\n"
     "  DIVA's targets are convex REGIONS, giving the reward a natural zero. Aimed at\n"
     "  the 0.22 wipe: B restores the neurons A silenced at +9.4 SE. Width DERIVED\n"
     "  from the creature's own F1 jitter (0.033 log units = 1 sd). gapwrite's AB vs\n"
     "  A-keep design at every band, so reward is matched. 12 seeds"},
    {"vigmile", 3400000, Expect::kOpen, Tier::kTeach,
     "THE RETENTION MILESTONE AT 96 CREATURES. Under vigilance it reads +0.737\n"
     "  [+0.335, +1.003] against a required lower bound of 0.5 -- it fails only on the\n"
     "  interval's low side. Same protocol as `credgate`, only the four arms the\n"
     "  milestone reads, three times the sample. PRE-REGISTERED: the POINT ESTIMATE\n"
     "  must HOLD, not merely the interval tighten -- a drifting estimate means the\n"
     "  milestone is ABSENT rather than underpowered. At 96 the bound lands near 0.505\n"
     "  if the estimate holds exactly, which is MARGINAL and not a clean pass."},
    {"credgate", 3400000, Expect::kOpen, Tier::kTeach,
     "CAN THE CREATURE TARGET ITS OWN REWARD? credit-oracle settled that the 0.22\n"
     "  wipe is credit assignment, not a collision: capacity found two lessons\n"
     "  interfering while driving DISJOINT groups, because node perturbation nudges\n"
     "  every neuron on one broadcast scalar. A per-neuron mask fixes it (1.03 vs\n"
     "  0.84) but that is an oracle. This drives the mask from the creature's OWN\n"
     "  ear-EMA context index, with a coin-flip arm to separate the index CONTENT\n"
     "  from the mere act of masking. 12 seeds"},
    {"ctxpc", 600000, Expect::kPass, Tier::kLong,
     "DOES THE VARIANCE GEOMETRY DECIDE WHICH WORDS THE INDEX CAN TELL APART? The\n"
     "  conscience takes a-vs-i to 0.999 separation, a-vs-u to ~0.5 and i-vs-u to\n"
     "  0.000, while the FEATURE separates all three at 0.92-0.98 held-out. k-means\n"
     "  splits along the direction of largest VARIANCE, so a distinction lying off\n"
     "  that direction is invisible to any prototype rule. Runs all 28 word pairs at\n"
     "  gate 2 and correlates pcratio with separation, across pairs and within them"},
    {"ctxfeat", 600000, Expect::kPass, Tier::kLong,
     "IS THE EAR FEATURE SEPARABLE, OR IS THE CLASSIFIER THE PROBLEM? credgate found\n"
     "  the ear-EMA index separating two lessons at 0.012 even with acoustically\n"
     "  distinct words. Two things can fail and they need OPPOSITE fixes. This scores\n"
     "  a nearest-CLASS-MEAN classifier on HELD-OUT ear rate_ema samples taken where\n"
     "  reward lands -- the best any prototype rule could do, so it upper-bounds the\n"
     "  classifier. At chance the FEATURE is wrong; above it the prototype learning\n"
     "  is. 6 seeds, 3 vowel pairs"},
    {"movability", 5600000, Expect::kRead, Tier::kLong,
     "orthovocab left a LEAD: on identical demands the F2 lesson travelled\n"
     "  0.169 and the F1 lesson 0.030 -- but F1's was FIGHTING another lesson on\n"
     "  its own axis. ONE lesson, no conflict, each axis with its own untaught\n"
     "  control. Scored as the FRACTION of the demanded move achieved, since the\n"
     "  axes sit at different distances in log space. Matters because the 137 Hz\n"
     "  naming ceiling is an F1 ceiling. 36 seeds"},
    {"orthovocab", 5600000, Expect::kPass, Tier::kLong,
     "the conflict is a pure overwrite that cannot be defended (blocking\n"
     "  plasticity costs 59% of the lesson) or retrieved (store and behaviour\n"
     "  decay together). So does it need AVOIDING rather than defending?\n"
     "  `capacity` holds two ORTHOGONAL lessons at 0.84 against 0.22, never\n"
     "  tested inside the retention protocol. Lesson A identical in every arm;\n"
     "  only the second lesson's AXIS differs -- collide moves F1, ortho moves\n"
     "  F2, same log-distance. Per-axis scoring, since the joint metric pins\n"
     "  both formants and cannot express orthogonality. 36 seeds"},
    // kOpen, not kRead: §80 stage 8. Its `cliff_before_half` branch is a MEASURED
    // verdict -- confinement refused, the cost flat across the widths -- so kRead
    // is wrong for the same reason as `interleave` above. FAIL is the answer on both
    // v74 and v75 (§80 stage 7); a PASS would mean a pooled readout CAN be
    // partitioned by restricting plasticity, which is worth the loud line.
    // Rule's third clause, like `interleave`: it RAN and did not clear its bar,
    // so kOpen -- NOT the absent-module class, which is kGuard.
    {"maskretain", 5600000, Expect::kOpen, Tier::kLong,
     "the conflict is a PURE OVERWRITE -- store 0.25 and behaviour 0.30 decay\n"
     "  together at -1.0 SE -- so there is no hidden memory and the damage is in\n"
     "  the WRITE. Protection is already refused (meta_commit null, bankprobe\n"
     "  refused), which leaves SEPARATING the write, priced by `credit` at ~1.0\n"
     "  with an oracle mask. This asks what the mask must KNOW: off / oracle (true\n"
     "  lesson) / derived (the creature's own ear-EMA index) / random (the mask's\n"
     "  cost, none of its information). Scored on err-after, not retention, whose\n"
     "  denominator collapses. 36 seeds"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"ctxretain", 5600000, Expect::kGuard, Tier::kLong,
     "derived: retain's protocol, which distinguishes its two lessons only by\n"
     "  WHEN they happen -- the caregiver says one word throughout, so nothing in\n"
     "  the creature's input says these are different lessons. A 2x2: give them\n"
     "  different cues, crossed with DNA v51's context table to file them under.\n"
     "  Only `cue+ctx` should work; the interaction is the claim, not the cell.\n"
     "  36 seeds from the start"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"baseref", 13600000, Expect::kGuard, Tier::kTeach,
     "the reward's REFERENCE, which is the one axis boundprobe's finding implies\n"
     "  and nobody has run. Nine closed routes attacked the BIAS; baseprobe\n"
     "  attacked the reward's RESOLUTION. Praise is `e < baseline` where the bar\n"
     "  is an EMA of the creature's own error, so drift tracks the RATE OF\n"
     "  IMPROVEMENT and dies when improvement stalls. Arms: the shipped EMA, a\n"
     "  10x slower one, and a RATCHET that only tightens. Refuses if any praise\n"
     "  share leaves 0.15-0.85 -- a bar always or never beaten is a constant\n"
     "  reward, which is the same death by a different route"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"poolbeta", 3400000, Expect::kGuard, Tier::kTeach,
     "the COMPRESSION, which is the last thing standing. read_group is a\n"
     "  centroid and dF1 ~ aligned^0.61; that curve limits delivery AND kills\n"
     "  the drift through its derivative. DNA v56 sharpens the pooling to\n"
     "  sum(r^beta*p)/sum(r^beta). Every beta gets its OWN matched-marginal\n"
     "  control, because decompression and NOISE both widen a spread and only\n"
     "  the EXCESS separates steering from scatter. Screens beta 1/2/3"},
    {"stageprobe", 600000, Expect::kRead, Tier::kLong,
     "WHICH STAGE makes dF1 ~ aligned^0.61. Twelve routes have failed against\n"
     "  that exponent without anyone knowing where it comes from. Read-only:\n"
     "  injects a known ramp at six amplitudes and fits the local slope of\n"
     "  bias->rate, rate->centroid and centroid->F1 separately. centroid->F1 is\n"
     "  a lerp and MUST measure 1.00, which is the self-check; and the three\n"
     "  must multiply to the end-to-end curve or a stage is missing"},
    // kGuard, not kRead: the ABSENT-kContext CLASS (§80 stage 8). It refuses in 0 s
    // on the shipped genome because there is no context module to read. The class,
    // the count and the argument are at `absbar` above.
    {"ippool", 13600000, Expect::kGuard, Tier::kTeach,
     "does relieving the MEASURED bottleneck buy dF1? stageprobe put the\n"
     "  compression in intrinsic plasticity (bias->rate 0.34 on, 0.91 off). The\n"
     "  arms are re-cut each generation and the earlier ones are on file: v57\n"
     "  pooled per articulator group (13 of 14 directions exempt, transfer 0.51,\n"
     "  `aligned` HALVED), v58 exempted the learned bias AMOUNT. NOW RUNNING DNA\n"
     "  v74, which exempts ONE DIRECTION -- the group's zero-mean ramp, i.e. the\n"
     "  readout's own coordinate. Gates on the EXCESS over each arm's own\n"
     "  matched-marginal control, paired by seed, and refuses three ways: the\n"
     "  larynx rate drifting (v50's refuted trade), `aligned` halving as v57's\n"
     "  did, or the threshold push returning to v57's 3x, which would mean the\n"
     "  projection is pooling in disguise. The bar on `aligned` is v58's x1.21\n"
     "  and not x1.00, because ^0.61 already closes x1.21 without a run"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"ctxfour", 3400000, Expect::kGuard, Tier::kTeach,
     "derived: ctxself's session at FOUR words. partprobe cleared the index at\n"
     "  four (0.895 vs chance 0.250); this asks whether the BIAS holds four\n"
     "  mappings on one reward channel. Oracle arm only -- if a perfect index\n"
     "  cannot carry four, the creature's own cannot either. Refuses unless\n"
     "  ctx_match reads 1.000, which is the k-way assignment's own check"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"ctxself", 3400000, Expect::kGuard, Tier::kTeach,
     "derived: areax's session length, because it runs areax's arms plus two.\n"
     "  DNA v52: the last oracle removed. areax's index is written by the HOST\n"
     "  from the word label; this reads it from the creature's own larynx and\n"
     "  scores it against the oracle arm measured IN THE SAME RUN. Reports the\n"
     "  index's own accuracy p, and refuses if the oracle arm did not reproduce\n"
     "  areax or if the derived index never names a second slice"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"areax", 3400000, Expect::kGuard, Tier::kTeach,
     "derived: vocallearn's session length, the length its positive control\n"
     "  needs. DNA v51: node perturbation's excitability table split one per\n"
     "  context. Scored against ctxbias's measured ceiling of 236 Hz of dF1 --\n"
     "  what a PERFECT conditional bias achieves on the same readout. Refuses\n"
     "  unless the creature was in a context and the tables diverged. Needs a\n"
     "  kContext genome, built with out_w=0: v51 reads it as an index"},
    {"ctxbias", 3400000, Expect::kOpen, Tier::kTeach,
     "derived: vocallearn's session length, because it scores vocallearn's own\n"
     "  positive control. Prices Fee & Goldberg's architecture BEFORE building\n"
     "  it: that architecture ends in a bias onto the motor population, so hand\n"
     "  one over directly -- graded, zero-mean, bypassing every tract -- and ask\n"
     "  whether the control survives it and whether the voice becomes\n"
     "  conditional at all. Refuses rather than nulls if the oracle is too small\n"
     "  to reach the voice. Needs no special genome"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"ipctx", 3400000, Expect::kGuard, Tier::kTeach,
     "derived: vocallearn's session length, because it reads the larynx after a\n"
     "  full teaching session. ctxlearn's collapse does not scale with out_w, so\n"
     "  the suspect is rate-side, and IP is the only rate regulator that runs on\n"
     "  the larynx (v11: scaling never executes there). Measures whether IP even\n"
     "  responds before an ip_wake_scale arm is spent. Needs a kContext genome"},
    // kGuard, not kOpen: the ABSENT-kContext CLASS (§80 stage 8). A module that is
    // absent is kGuard's own definition; kOpen would call it an unmet bar. Same
    // refusal, so the same flag -- the class and the argument are at `absbar`.
    {"ctxlearn", 3400000, Expect::kGuard, Tier::kTeach,
     "derived: vocallearn's own minimum, which its positive control sets.\n"
     "  Stage 0 of the audio rewrite: can reward write a CONDITIONAL map when\n"
     "  the condition arrives on a zero-baseline code? Needs a genome with a\n"
     "  kContext module — tools/genome_add_context.py"},
    {"vocabcurve", 1200000, Expect::kPass, Tier::kLong,
     "derived: same session as vocab, scored on nested subsets"},
    {"vocab", 1200000, Expect::kOpen, Tier::kLong,
     "derived: eight words share the trial budget four had, so it needs twice\n"
     "  imitate's 560000 to leave enough trials per word for a held-out pair.\n"
     "  Measured: mean 0.786 but 12 of 28 pairs under 0.75 (worst 0.569 against a\n"
     "  chance of 0.5), and one of eight reads 0.371 against a chance of 0.125\n"
     "  post-M1d (0.210 is the stale pre-M1d number).\n"
     "  The vocabulary is full below eight, so this is expected to FAIL"},
    {"trajprobe", 600000, Expect::kPass, Tier::kLong,
     "derived: it needs at least 24 utterances for a split-half correlation and\n"
     "  refuses below that rather than correlating noise. Measured on 3 seed\n"
     "  families: an utterance ranges ~10 Hz of F1 and 1-8% of that is shared\n"
     "  with other utterances. The larynx holds a vowel; it has no trajectory"},
    {"driftprobe", 3400000, Expect::kPass, Tier::kTeach,
     "derived: 60% of it teaches lesson A, which needs teachsound's 3.4M scaled\n"
     "  down to the two arms this has; below that the boundary snapshot is taken\n"
     "  before anything was learned. Measured on 3 seed families: the taught group\n"
     "  reads drift/rms 0.841 and the untaught one 0.184 while still moving 59%\n"
     "  as much in total — the interference is VARIANCE, not credit"},
    {"credit", 5600000, Expect::kPass, Tier::kTeach,
     "derived: capacity's budget, because it is capacity's session with two of\n"
     "  its arms re-run under a reward mask. It refuses rather than nulls if the\n"
     "  mask kills lesson A outright or if targeted B never lands — either would\n"
     "  make a retention gain meaningless. Measured on 3 seed families:\n"
     "  targeted retention lands at 0.95-1.09 whatever the broadcast arm read,\n"
     "  and the gain tracks how much interference there was to remove. It costs\n"
     "  ~30% of the learning rate, because a mask is also a smaller search"},
    {"teachsound", 3400000, Expect::kPass, Tier::kTeach,
     "the same length vocallearn's positive control needs, because this IS that\n"
     "  arm asked whether its effect is audible. It was OPEN for one day and it\n"
     "  is met: +15.9 points against the yoke and d' 5.57 against a null of\n"
     "  -0.01, 3 of 3 seed families"},
    {"vocallearn", 3400000, Expect::kOpen, Tier::kTeach,
     "measured, and the number that sets it is the POSITIVE CONTROL. `fixed - yoked`\n"
     "  reads -1.2 at 560000 with one reward per trial, +1.0 at 560000 on G2's\n"
     "  clock, +4.0 at 1600000 and +18.3 here. Below this the experiment cannot\n"
     "  see learning it is looking for, and it says UNDERPOWERED rather than null.\n"
     "  OPEN: does the echo improve with feedback — the day it flips is news"},
    {"turntake", 560000, Expect::kPass, Tier::kLong,
     "M1d, MET as of DNA v44/v45: the creature vocalises MORE after the caregiver\n"
     "  stops rather than resuming its baseline babble. Corrected burst +0.349 on\n"
     "  6 of 6 seeds against a +0.05 bar and a -0.021 baseline before the rebound\n"
     "  shipped. The reflex's silence during the word is NOT scored — it is true\n"
     "  with the creature inert — only the burst above its own quiet tail. Same\n"
     "  minimum as imitate, whose session it reuses"},
    {"imitate", 560000, Expect::kPass, Tier::kLong,
     "derived: 2800-tick trials, so 200 of them for an accuracy step of 0.01"},
    {"restate", 600000, Expect::kPass, Tier::kLong,
     "measured: it runs eligprobe's session, which is blind below 600k"},
    {"eligprobe", 600000, Expect::kPass, Tier::kLong,
     "measured: the arcuate control is 0.570 at 120k and 0.892 here"},
    {"g3probe", 900000, Expect::kPass, Tier::kLong,
     "derived: 141 probes, an accuracy step of 0.014 (15 and 0.133 at the default)"},
    {"condprobe", 900000, Expect::kPass, Tier::kLong, "derived: same instrument as g3probe"},
    {"pairprobe", 900000, Expect::kPass, Tier::kLong, "derived: same instrument as g3probe"},
    {"sleep", 1600000, Expect::kPass, Tier::kLong,
     "measured: the creature drops off at ~1.035M and is still asleep at 1.2M, so\n"
     "  the 1.2M in the old help text was never enough to close a cycle"},
    {"g4", 1500000, Expect::kPass, Tier::kLong,
     "measured: growth needs a plateau to form and then be acted on"},
};

// The determinism hash of dna/default.toml at 120000 ticks.
//
// Rule 1 of this project is that a new mechanism is bit-identical when it is
// switched off, and this number is how that is checked. Every version from DNA
// v14 to v28 has been added against it. It is pinned here rather than eyeballed
// because "the hash looked the same" is not a test — an accidental behaviour
// change is a red run, not a digit somebody has to notice.
//
// If you changed the genome or a mechanism's default ON purpose, this number
// moves and you update it here, in the same commit, having said in the
// changelog what moved it.
// Moved 2026-08-18 by two new tracts into the larynx, which are deliberate
// wiring changes and not mechanism defaults:
//
//   15b5dcb6d8616452 -> ca3234c61439b538   excitatory vision->vocal
//                    -> edd7d9e246927b2c   inhibitory auditory->vocal
//                    -> 23c4eb2c7c45d05c   DNA v34 gaze_contrast_floor 0.015
//                    -> ad96f882becbee92   DNA v44/v45 rebound, M1d
//
// They ship together and the second is not optional: the first one alone makes
// the creature babble loudly enough to fail `audio` on five of the nine seeds.
// Four recalibrated target_rate_hz ride along. Every vocal number recorded
// before this was taken on a creature whose larynx had no visual input at all.
//
// The last move is M1d. `vocal` gains a post-stimulus rebound driven by
// `auditory` — drive rises while the ear's activity FALLS — with its own slow
// mean subtracted so a rectified difference does not become a tonic lift. The
// creature answers: +0.349 corrected burst on 6 of 6 seeds against a +0.05 bar
// and a -0.021 baseline, with both confounds excluded (removing the tonic lift
// RAISES it, and scoring only trials where the ear is back at baseline raises
// it further). NO target_rate_hz moved — `calibrate` passes unchanged, vocal's
// free-running rate going 3.81 -> 4.12 Hz against a 5.00 target.
//
// What it costs: the creature is now nearly silent WHILE it listens (voiced
// fraction 0.276 -> 0.010), because the mean-subtracted term is negative during
// input. That is a real behavioural change and not only an added burst.
// DNA v75 (§80, 2026-11-16): the auditory->vocal tract shipped its depression —
// stp_use 0.20 / tau_rec 3000 on both projections, the §69/§77 dose — and moved
// this hash to dad1a8dd8ba39330.
//
// REVERTED 2026-11-19 (§80 stage 6), so the hash goes back to the v74 value it
// held before that edit. It is NOT a new pin: the reverted genome reproduces
// ad96f882becbee92 BIT-IDENTICALLY, which is the tightest available proof that
// the revert restored the same creature and that the comments left beside the
// two reverted genome fields cannot reach the blob. Why it reverted: the dose
// drove `quietecho`'s primary, the articulator echo, to chance (0.790 -> 0.519,
// shuffled 0.50), and 8 of 8 long-tier instruments that failed on v75 pass on
// v74. ROADMAP §80 STAGE 6 is the changelog entry.
//
// THE n115 SHIP (2026-12-27, ROADMAP "SHIP n115"): the ear index ships on —
// context_source 4 with 2 slots, the fixed row share 0.168 (DNA v86) and dead-slot
// replacement M 1096 (DNA v88) — and moves this hash
//
//   ad96f882becbee92 -> dac41f5a48733e52   n115: ear index, row share, REPL
//
// measured by `determinism` on results/n115-share0168-repl1096.toml with step C's
// binary before the edit, and reproduced on the edited dna/default.toml. It is the
// same value §113's stage 0 measured on the share alone: REPL does not act within
// these 120000 ticks, so this hash cannot see it. The pre-ship genome is
// results/ship-n115-before.toml, and every number recorded before the ship
// describes that creature.
constexpr uint64_t kPinnedHash = 0xdac41f5a48733e52ull;

const Spec* find_spec(const std::string& name) {
  for (const Spec& s : kSpecs) {
    if (name == s.name) return &s;
  }
  return nullptr;
}

// Aliases and composites: real experiments that borrow another's protocol, so
// they borrow its minimum too.
const Spec* effective_spec(const std::string& name) {
  if (name == "g2probe") return find_spec("g2");
  if (name == "m3sweep") return find_spec("m3");
  return find_spec(name);
}

bool run_verify(const std::vector<uint8_t>& dna_blob, bool long_tier, bool teach_tier,
                bool verbose);
bool run_shipcheck(const std::vector<uint8_t>& dna_blob);

}  // namespace

std::string dose_key(const DoseFields& f) {
  char buf[160];
  std::snprintf(buf, sizeof buf, "source=%u slots=%u share=%.9g repl=%u", f.source, f.slots,
                double(f.share), f.repl);
  return buf;
}

std::string dose_key(const std::vector<uint8_t>& dna_blob) {
  aibaby::Dna dna;
  if (dna.load(dna_blob.data(), dna_blob.size()) != aibaby::DnaStatus::kOk) return "";
  const aibaby::DnaHeader& h = dna.header();
  DoseFields f;
  f.source = h.exploration.context_source;
  f.slots = h.exploration.context_slots;
  f.repl = h.exploration.ctx_replace_m;
  f.share = h.consolidate.row_share;
  return dose_key(f);
}

bool run_experiment(const std::string& name, const std::vector<uint8_t>& dna_blob,
                    uint64_t ticks, bool verbose, const ExperimentOutput& output,
                    bool allow_short) {
  if (name == "verify") return run_verify(dna_blob, false, false, verbose);
  if (name == "verify-long") return run_verify(dna_blob, true, false, verbose);
  if (name == "verify-teach") return run_verify(dna_blob, false, true, verbose);
  if (name == "verify-all") return run_verify(dna_blob, true, true, verbose);
  if (name == "shipcheck") return run_shipcheck(dna_blob);

  std::printf("experiment: %s\n", name.c_str());

  // Before anything runs, because a refusal after five minutes of simulation is
  // a refusal nobody will keep.
  if (const Spec* spec = effective_spec(name)) {
    if (ticks < spec->min_ticks) {
      if (!allow_short) {
        std::printf("  REFUSED — %s needs at least %llu ticks and was given %llu.\n"
                    "  %s\n"
                    "  Re-run with --ticks %llu. --allow-short runs it anyway, prints\n"
                    "  the numbers, and fails regardless of what they say.\n",
                    name.c_str(), (unsigned long long)spec->min_ticks,
                    (unsigned long long)ticks, spec->why,
                    (unsigned long long)spec->min_ticks);
        return false;
      }
      std::printf("  SHORT RUN — %llu ticks against a minimum of %llu. %s\n"
                  "  Everything below is printed for debugging and is NOT a\n"
                  "  measurement; this run cannot pass whatever it reads.\n\n",
                  (unsigned long long)ticks, (unsigned long long)spec->min_ticks,
                  spec->why);
    }
  }

  const Capture cap{output.wav, output.save};
  // Recording is wired into the two experiments where hearing the creature
  // answers something: what it sounds like at all, and what the milestone
  // actually scored. Saying so is the point — an ignored flag is worse than a
  // missing one, because the missing file looks like a silent baby.
  // `teachsound` joins them, and for the same reason: its whole claim is about
  // a sound, and a claim about a sound that cannot be listened to is a number.
  // `--save` still is not wired into it, so that is refused separately.
  if (cap.wanted() && name == "teachsound" && !output.save.empty()) {
    std::printf("  --save is not wired into teachsound; --wav is.\n");
    return false;
  }
  if (cap.wanted() && name != "babble" && name != "m3" && name != "teachsound") {
    std::printf("  --wav/--save are not wired into %s; use babble or m3.\n", name.c_str());
    return false;
  }

  bool ok = false;
  bool known = true;
  if (name == "determinism") ok = run_determinism(dna_blob, ticks, verbose);
  else if (name == "audio") ok = run_audio(dna_blob, ticks, verbose);
  else if (name == "vision") ok = run_vision(dna_blob, ticks, verbose);
  else if (name == "m2") ok = run_m2(dna_blob, ticks, verbose);
  else if (name == "m3") ok = run_m3(dna_blob, ticks, Caregiver{}, kM3Replicates, verbose, cap);
  else if (name == "m3sweep") {
    for (float pv : {0.5f, 0.2f, 0.0f}) {
      Caregiver c;
      c.praise = pv;
      std::printf("\n########## praise = %.2f ##########\n", double(pv));
      run_m3(dna_blob, ticks, c, 2, verbose, Capture{});
    }
    ok = true;
  }
  else if (name == "m3probe") ok = run_m3probe(dna_blob, ticks, verbose);
  else if (name == "v1probe") ok = run_v1probe(dna_blob, ticks, verbose);
  else if (name == "g3probe") ok = run_g3probe(dna_blob, ticks, verbose);
  else if (name == "pcprobe") ok = run_pcprobe(dna_blob, ticks, verbose);
  else if (name == "audprobe") ok = run_audprobe(dna_blob, ticks, verbose);
  else if (name == "imitate") ok = run_imitate(dna_blob, ticks, verbose);
  else if (name == "turntake") ok = run_turntake(dna_blob, ticks, verbose);
  else if (name == "vocallearn") ok = run_vocallearn(dna_blob, ticks, verbose);
  else if (name == "teachsound") ok = run_teachsound(dna_blob, ticks, verbose, cap);
  else if (name == "retain") ok = run_retain(dna_blob, ticks, verbose);
  else if (name == "capacity") ok = run_capacity(dna_blob, ticks, verbose);
  else if (name == "credit") ok = run_credit(dna_blob, ticks, verbose);
  else if (name == "driftprobe") ok = run_driftprobe(dna_blob, ticks, verbose);
  else if (name == "metaprobe") ok = run_metaprobe(dna_blob, ticks, verbose);
  else if (name == "trajprobe") ok = run_trajprobe(dna_blob, ticks, verbose);
  else if (name == "vocab") ok = run_vocab(dna_blob, ticks, verbose);
  else if (name == "seqprobe") ok = run_seqprobe(dna_blob, ticks, verbose);
  else if (name == "topoprobe") ok = run_topoprobe(dna_blob, ticks, verbose);
  else if (name == "restate") ok = run_restate(dna_blob, ticks, verbose);
  else if (name == "eligprobe") ok = run_eligprobe(dna_blob, ticks, verbose);
  else if (name == "dwprobe") ok = run_dwprobe(dna_blob, ticks, verbose);
  else if (name == "curriculum") ok = run_curriculum(dna_blob, ticks, verbose);
  else if (name == "ctxlearn") ok = run_ctxlearn(dna_blob, ticks, verbose);
  else if (name == "ipctx") ok = run_ipctx(dna_blob, ticks, verbose);
  else if (name == "ctxbias") ok = run_ctxbias(dna_blob, ticks, verbose);
  else if (name == "areax") ok = run_areax(dna_blob, ticks, verbose);
  else if (name == "rpeprobe") ok = run_rpeprobe(dna_blob, ticks, verbose);
  else if (name == "ctxsrc") ok = run_ctxsrc(dna_blob, ticks, verbose);
  else if (name == "ctxself") ok = run_ctxself(dna_blob, ticks, verbose);
  else if (name == "ctxfour") ok = run_ctxfour(dna_blob, ticks, verbose);
  else if (name == "ctxscale") ok = run_ctxscale(dna_blob, ticks, verbose);
  else if (name == "boundprobe") ok = run_boundprobe(dna_blob, ticks, verbose);
  else if (name == "baseprobe") ok = run_baseprobe(dna_blob, ticks, verbose);
  else if (name == "bankprobe") ok = run_bankprobe(dna_blob, ticks, verbose);
  else if (name == "ctxgain") ok = run_ctxgain(dna_blob, ticks, verbose);
  else if (name == "baseref") ok = run_baseref(dna_blob, ticks, verbose);
  else if (name == "poolbeta") ok = run_poolbeta(dna_blob, ticks, verbose);
  else if (name == "stageprobe") ok = run_stageprobe(dna_blob, ticks, verbose);
  else if (name == "ippool") ok = run_ippool(dna_blob, ticks, verbose);
  else if (name == "interleave") ok = run_interleave(dna_blob, ticks, verbose);
  else if (name == "ctxretain") ok = run_ctxretain(dna_blob, ticks, verbose);
  else if (name == "maskretain") ok = run_maskretain(dna_blob, ticks, verbose);
  else if (name == "orthovocab") ok = run_orthovocab(dna_blob, ticks, verbose);
  else if (name == "movability") ok = run_movability(dna_blob, ticks, verbose);
  else if (name == "orthoname") ok = run_orthoname(dna_blob, ticks, verbose);
  else if (name == "travelsweep") ok = run_travelsweep(dna_blob, ticks, verbose);
  else if (name == "absbar") ok = run_absbar(dna_blob, ticks, verbose);
  else if (name == "staircase") ok = run_staircase(dna_blob, ticks, verbose);
  else if (name == "chase") ok = run_chase(dna_blob, ticks, verbose);
  else if (name == "compartprobe") ok = run_compartprobe(dna_blob, ticks, verbose);
  else if (name == "blockfloor") ok = run_blockfloor(dna_blob, ticks, verbose);
  else if (name == "phaseteach") ok = run_phaseteach(dna_blob, ticks, verbose);
  else if (name == "hcsweep") ok = run_hcsweep(dna_blob, ticks, verbose);
  else if (name == "phasemask") ok = run_phasemask(dna_blob, ticks, verbose);
  else if (name == "axisphase") ok = run_axisphase(dna_blob, ticks, verbose);
  else if (name == "tutor") ok = run_tutor(dna_blob, ticks, verbose);
  else if (name == "tutorchain") ok = run_tutorchain(dna_blob, ticks, verbose);
  else if (name == "tutorwide") ok = run_tutorwide(dna_blob, ticks, verbose);
  else if (name == "tutorgrid") ok = run_tutorgrid(dna_blob, ticks, verbose);
  else if (name == "ctxfactor") ok = run_ctxfactor(dna_blob, ticks, verbose);
  else if (name == "ctxaxis") ok = run_ctxaxis(dna_blob, ticks, verbose);
  else if (name == "cost") ok = run_cost(dna_blob, ticks, verbose);
  else if (name == "leakprobe") ok = run_leakprobe(dna_blob, ticks, verbose);
  else if (name == "duty") ok = run_duty(dna_blob, ticks, verbose);
  else if (name == "dutyname") ok = run_dutyname(dna_blob, ticks, verbose);
  else if (name == "blockwhere") ok = run_blockwhere(dna_blob, ticks, verbose);
  else if (name == "blockanchor") ok = run_blockanchor(dna_blob, ticks, verbose);
  else if (name == "leverprobe") ok = run_leverprobe(dna_blob, ticks, verbose);
  else if (name == "blockflip") ok = run_blockflip(dna_blob, ticks, verbose);
  else if (name == "gapwrite") ok = run_gapwrite(dna_blob, ticks, verbose);
  else if (name == "axiscollide") ok = run_axiscollide(dna_blob, ticks, verbose);
  else if (name == "axisfree") ok = run_axisfree(dna_blob, ticks, verbose);
  else if (name == "axispower") ok = run_axispower(dna_blob, ticks, verbose);
  else if (name == "bumpwalk") ok = run_bumpwalk(dna_blob, ticks, verbose);
  else if (name == "babblerhythm") ok = run_babblerhythm(dna_blob, ticks, verbose);
  else if (name == "framecopy") ok = run_framecopy(dna_blob, ticks, verbose);
  else if (name == "framehold") ok = run_framehold(dna_blob, ticks, verbose);
  else if (name == "glide") ok = run_glide(dna_blob, ticks, verbose);
  else if (name == "selfloop") ok = run_selfloop(dna_blob, ticks, verbose);
  else if (name == "salience") ok = run_salience(dna_blob, ticks, verbose);
  else if (name == "salrew") ok = run_salrew(dna_blob, ticks, verbose);
  else if (name == "syllf1") ok = run_syllf1(dna_blob, ticks, verbose);
  else if (name == "syllf1b") ok = run_syllf1b(dna_blob, ticks, verbose);
  else if (name == "voiceprobe") ok = run_voiceprobe(dna_blob, ticks, verbose);
  else if (name == "adaptclock") ok = run_adaptclock(dna_blob, ticks, verbose);
  else if (name == "halfcenter") ok = run_halfcenter(dna_blob, ticks, verbose);
  else if (name == "regionband") ok = run_regionband(dna_blob, ticks, verbose);
  else if (name == "credgate") ok = run_credgate(dna_blob, ticks, verbose);
  else if (name == "vigmile") ok = run_vigmile(dna_blob, ticks, verbose);
  else if (name == "ctxfeat") ok = run_ctxfeat(dna_blob, ticks, verbose);
  else if (name == "ctxpc") ok = run_ctxpc(dna_blob, ticks, verbose);
  else if (name == "partprobe") ok = run_partprobe(dna_blob, ticks, verbose);
  else if (name == "pgprobe") ok = run_pgprobe(dna_blob, ticks, verbose);
  else if (name == "g2cond") ok = run_g2cond(dna_blob, ticks, verbose);
  else if (name == "coderprobe") ok = run_coderprobe(dna_blob, ticks, verbose);
  else if (name == "selfcode") ok = run_selfcode(dna_blob, ticks, verbose);
  else if (name == "aimgain") ok = run_aimgain(dna_blob, ticks, verbose);
  else if (name == "aimhold") ok = run_aimhold(dna_blob, ticks, verbose);
  else if (name == "aimfloor") ok = run_aimfloor(dna_blob, ticks, verbose);
  else if (name == "aimsense") ok = run_aimsense(dna_blob, ticks, verbose);
  else if (name == "sensefit") ok = run_sensefit(dna_blob, ticks, verbose);
  else if (name == "aimslice") ok = run_aimslice(dna_blob, ticks, verbose);
  else if (name == "aimaxes") ok = run_aimaxes(dna_blob, ticks, verbose);
  else if (name == "axisgrid") ok = run_axisgrid(dna_blob, ticks, verbose);
  else if (name == "axisear") ok = run_axisear(dna_blob, ticks, verbose);
  else if (name == "axisjit") ok = run_axisjit(dna_blob, ticks, verbose);
  else if (name == "axislev") ok = run_axislev(dna_blob, ticks, verbose);
  else if (name == "axisamp") ok = run_axisamp(dna_blob, ticks, verbose);
  else if (name == "axisbw2") ok = run_axisbw2(dna_blob, ticks, verbose);
  else if (name == "bitsnr") ok = run_bitsnr(dna_blob, ticks, verbose);
  else if (name == "f3name") ok = run_f3name(dna_blob, ticks, verbose);
  else if (name == "f3grid") ok = run_f3grid(dna_blob, ticks, verbose);
  else if (name == "f3comp") ok = run_f3comp(dna_blob, ticks, verbose);
  else if (name == "f3seq") ok = run_f3seq(dna_blob, ticks, verbose);
  else if (name == "ctxgrid") ok = run_ctxgrid(dna_blob, ticks, verbose);
  else if (name == "echoname") ok = run_echoname(dna_blob, ticks, verbose);
  else if (name == "dirbudget") ok = run_dirbudget(dna_blob, ticks, verbose);
  else if (name == "dlvry") ok = run_dlvry(dna_blob, ticks, verbose);
  else if (name == "silence") ok = run_silence(dna_blob, ticks, verbose);
  else if (name == "quietecho") ok = run_quietecho(dna_blob, ticks, verbose);
  else if (name == "exsweep") ok = run_exsweep(dna_blob, ticks, verbose);
  else if (name == "ctxvocab") ok = run_ctxvocab(dna_blob, ticks, verbose);
  else if (name == "vocabcurve") ok = run_vocabcurve(dna_blob, ticks, verbose);
  else if (name == "ctxprobe") ok = run_ctxprobe(dna_blob, ticks, verbose);
  else if (name == "shapeprobe") ok = run_shapeprobe(dna_blob, ticks, verbose);
  else if (name == "projprobe") ok = run_projprobe(dna_blob, ticks, verbose);
  else if (name == "condprobe") ok = run_condprobe(dna_blob, ticks, verbose);
  else if (name == "pairprobe") ok = run_pairprobe(dna_blob, ticks, verbose);
  else if (name == "apicalprobe") ok = run_apicalprobe(dna_blob, ticks, verbose);
  else if (name == "oscprobe") ok = run_oscprobe(dna_blob, ticks, verbose);
  else if (name == "gazeprobe") ok = run_gazeprobe(dna_blob, ticks, verbose);
  else if (name == "invprobe") ok = run_invprobe(dna_blob, ticks, verbose);
  else if (name == "visprobe") ok = run_visprobe(dna_blob, ticks, verbose);
  else if (name == "objname") ok = run_objname(dna_blob, ticks, verbose);
  else if (name == "objword") ok = run_objword(dna_blob, ticks, verbose);
  else if (name == "wordruler") ok = run_wordruler(dna_blob, ticks, verbose);
  else if (name == "slotdose") ok = run_slotdose(dna_blob, ticks, verbose);
  else if (name == "writerate") ok = run_writerate(dna_blob, ticks, verbose);
  else if (name == "switchrate") ok = run_switchrate(dna_blob, ticks, verbose);
  else if (name == "slotdrift") ok = run_slotdrift(dna_blob, ticks, verbose);
  else if (name == "ctxfreeze") ok = run_ctxfreeze(dna_blob, ticks, verbose);
  else if (name == "slotwin") ok = run_slotwin(dna_blob, ticks, verbose);
  else if (name == "slotmat") ok = run_slotmat(dna_blob, ticks, verbose);
  else if (name == "slotexp") ok = run_slotexp(dna_blob, ticks, verbose);
  else if (name == "hushgate") ok = run_hushgate(dna_blob, ticks, verbose);
  else if (name == "samediff") ok = run_samediff(dna_blob, ticks, verbose);
  else if (name == "echopred") ok = run_echopred(dna_blob, ticks, verbose);
  else if (name == "overlapgate") ok = run_overlapgate(dna_blob, ticks, verbose);
  else if (name == "hush") ok = run_hush(dna_blob, ticks, verbose);
  else if (name == "repdrift") ok = run_repdrift(dna_blob, ticks, verbose);
  else if (name == "cpprobe") ok = run_cpprobe(dna_blob, ticks, verbose);
  else if (name == "stpprobe") ok = run_stpprobe(dna_blob, ticks, verbose);
  else if (name == "burstprobe") ok = run_burstprobe(dna_blob, ticks, verbose);
  else if (name == "pruneprobe") ok = run_pruneprobe(dna_blob, ticks, verbose);
  else if (name == "tauprobe") ok = run_tauprobe(dna_blob, ticks, verbose);
  else if (name == "ipprobe") ok = run_ipprobe(dna_blob, ticks, verbose);
  else if (name == "mechverify") ok = run_mechverify(dna_blob, ticks, verbose);
  else if (name == "errprobe") ok = run_errprobe(dna_blob, ticks, verbose);
  else if (name == "relayprobe") ok = run_relayprobe(dna_blob, ticks, verbose);
  else if (name == "babble") ok = run_babble(dna_blob, ticks, verbose, cap);
  else if (name == "calibrate") ok = run_calibrate(dna_blob, ticks, verbose);
  else if (name == "sleep") ok = run_sleep(dna_blob, ticks, verbose);
  else if (name == "dreamprobe") ok = run_dreamprobe(dna_blob, ticks, verbose);
  else if (name == "dreamsmoke") ok = run_dreamsmoke(dna_blob, ticks, verbose);
  else if (name == "interoprobe") ok = run_interoprobe(dna_blob, ticks, verbose);
  else if (name == "sleepdecay") ok = run_sleepdecay(dna_blob, ticks, verbose);
  else if (name == "sleepdecaylong") ok = run_sleepdecaylong(dna_blob, ticks, verbose);
  else if (name == "facilprobe") ok = run_facilprobe(dna_blob, ticks, verbose);
  else if (name == "facilquiet") ok = run_facilquiet(dna_blob, ticks, verbose);
  else if (name == "comprobe") ok = run_comprobe(dna_blob, ticks, verbose);
  else if (name == "comnoise") ok = run_comnoise(dna_blob, ticks, verbose);
  else if (name == "comquiet") ok = run_comquiet(dna_blob, ticks, verbose);
  else if (name == "comcount") ok = run_comcount(dna_blob, ticks, verbose);
  else if (name == "novpre") ok = run_novpre(dna_blob, ticks, verbose);
  else if (name == "novans") ok = run_novans(dna_blob, ticks, verbose);
  else if (name == "novonset") ok = run_novonset(dna_blob, ticks, verbose);
  else if (name == "shipcost") ok = run_shipcost(dna_blob, ticks, verbose);
  else if (name == "shipcost_op") ok = run_shipcost_op(dna_blob, ticks, verbose);
  else if (name == "calcmp") ok = run_calcmp(dna_blob, ticks, verbose);
  else if (name == "calseedspre") ok = run_calseedspre(dna_blob, ticks, verbose);
  else if (name == "calseeds") ok = run_calseeds(dna_blob, ticks, verbose);
  else if (name == "calmean") ok = run_calmean(dna_blob, ticks, verbose);
  else if (name == "calmeanfresh") ok = run_calmeanfresh(dna_blob, ticks, verbose);
  else if (name == "calderive") ok = run_calderive(dna_blob, ticks, verbose);
  else if (name == "echopowpre") ok = run_echopowpre(dna_blob, ticks, verbose);
  else if (name == "echopow") ok = run_echopow(dna_blob, ticks, verbose);
  else if (name == "g2condpowpre") ok = run_g2condpowpre(dna_blob, ticks, verbose);
  else if (name == "g2condpow") ok = run_g2condpow(dna_blob, ticks, verbose);
  else if (name == "g2poolpre") ok = run_g2poolpre(dna_blob, ticks, verbose);
  else if (name == "g2pool") ok = run_g2pool(dna_blob, ticks, verbose);
  else if (name == "g2mixpre") ok = run_g2mixpre(dna_blob, ticks, verbose);
  else if (name == "g2mix") ok = run_g2mix(dna_blob, ticks, verbose);
  else if (name == "g2s2pre") ok = run_g2s2pre(dna_blob, ticks, verbose);
  else if (name == "g2s2") ok = run_g2s2(dna_blob, ticks, verbose);
  else if (name == "pwbpre") ok = run_pwbpre(dna_blob, ticks, verbose);
  else if (name == "pwb") ok = run_pwb(dna_blob, ticks, verbose);
  else if (name == "g2nullpre") ok = run_g2nullpre(dna_blob, ticks, verbose);
  else if (name == "g2null") ok = run_g2null(dna_blob, ticks, verbose);
  else if (name == "g2nullread") ok = run_g2nullread(dna_blob, ticks, verbose);
  else if (name == "g2centrepre") ok = run_g2centrepre(dna_blob, ticks, verbose);
  else if (name == "g2centre") ok = run_g2centre(dna_blob, ticks, verbose);
  else if (name == "g2centreread") ok = run_g2centreread(dna_blob, ticks, verbose);
  else if (name == "g2tractpre") ok = run_g2tractpre(dna_blob, ticks, verbose);
  else if (name == "g2tract") ok = run_g2tract(dna_blob, ticks, verbose);
  else if (name == "g2tractread") ok = run_g2tractread(dna_blob, ticks, verbose);
  else if (name == "g2ctractpre") ok = run_g2ctractpre(dna_blob, ticks, verbose);
  else if (name == "g2ctract") ok = run_g2ctract(dna_blob, ticks, verbose);
  else if (name == "g2ctractread") ok = run_g2ctractread(dna_blob, ticks, verbose);
  else if (name == "g2criticpre") ok = run_g2criticpre(dna_blob, ticks, verbose);
  else if (name == "g2critic") ok = run_g2critic(dna_blob, ticks, verbose);
  else if (name == "g2criticread") ok = run_g2criticread(dna_blob, ticks, verbose);
  else if (name == "g2shippre") ok = run_g2shippre(dna_blob, ticks, verbose);
  else if (name == "g2ship") ok = run_g2ship(dna_blob, ticks, verbose);
  else if (name == "g2shipread") ok = run_g2shipread(dna_blob, ticks, verbose);
  else if (name == "g2ctxpre") ok = run_g2ctxpre(dna_blob, ticks, verbose);
  else if (name == "g2ctx") ok = run_g2ctx(dna_blob, ticks, verbose);
  else if (name == "g2ctxread") ok = run_g2ctxread(dna_blob, ticks, verbose);
  else if (name == "d2count") ok = run_d2count(dna_blob, ticks, verbose);
  else if (name == "criticinert") ok = run_criticinert(dna_blob, ticks, verbose);
  else if (name == "criticspot") ok = run_criticspot(dna_blob, ticks, verbose);
  else if (name == "criticreplay") ok = run_criticreplay(dna_blob, ticks, verbose);
  else if (name == "critbatpre") ok = run_critbatpre(dna_blob, ticks, verbose);
  else if (name == "critbat") ok = run_critbat(dna_blob, ticks, verbose);
  else if (name == "critbatread") ok = run_critbatread(dna_blob, ticks, verbose);
  else if (name == "eibatpre") ok = run_eibatpre(dna_blob, ticks, verbose);
  else if (name == "eibat") ok = run_eibat(dna_blob, ticks, verbose);
  else if (name == "eibatread") ok = run_eibatread(dna_blob, ticks, verbose);
  else if (name == "eibatfid") ok = run_eibatfid(dna_blob, ticks, verbose);
  else if (name == "eibatreprice") ok = run_eibatreprice(dna_blob, ticks, verbose);
  else if (name == "eibatrepricefac") ok = run_eibatrepricefac(dna_blob, ticks, verbose);
  else if (name == "eibatreprice7") ok = run_eibatreprice7(dna_blob, ticks, verbose);
  else if (name == "factorchk") ok = run_factorchk(dna_blob, ticks, verbose);
  else if (name == "g2facpre") ok = run_g2facpre(dna_blob, ticks, verbose);
  else if (name == "g2fac") ok = run_g2fac(dna_blob, ticks, verbose);
  else if (name == "g2facread") ok = run_g2facread(dna_blob, ticks, verbose);
  else if (name == "probe1cons") ok = run_probe1cons(dna_blob, ticks, verbose);
  else if (name == "probe2tau") ok = run_probe2tau(dna_blob, ticks, verbose);
  else if (name == "probe2ident") ok = run_probe2ident(dna_blob, ticks, verbose);
  else if (name == "probe3slots") ok = run_probe3slots(dna_blob, ticks, verbose);
  else if (name == "probe4soft") ok = run_probe4soft(dna_blob, ticks, verbose);
  else if (name == "probe5row") ok = run_probe5row(dna_blob, ticks, verbose);
  else if (name == "probe6oracle") ok = run_probe6oracle(dna_blob, ticks, verbose);
  else if (name == "probe7collapse") ok = run_probe7collapse(dna_blob, ticks, verbose);
  else if (name == "probe8seed") ok = run_probe8seed(dna_blob, ticks, verbose);
  else if (name == "probe9level") ok = run_probe9level(dna_blob, ticks, verbose);
  else if (name == "probe10split") ok = run_probe10split(dna_blob, ticks, verbose);
  else if (name == "probe11centre") ok = run_probe11centre(dna_blob, ticks, verbose);
  else if (name == "probe12fixed") ok = run_probe12fixed(dna_blob, ticks, verbose);
  else if (name == "probe13leak") ok = run_probe13leak(dna_blob, ticks, verbose);
  else if (name == "probe14leak") ok = run_probe14leak(dna_blob, ticks, verbose);
  else if (name == "probe15readout") ok = run_probe15readout(dna_blob, ticks, verbose);
  else if (name == "probe16split") ok = run_probe16split(dna_blob, ticks, verbose);
  else if (name == "probe17fixed") ok = run_probe17fixed(dna_blob, ticks, verbose);
  else if (name == "probe18ladder") ok = run_probe18ladder(dna_blob, ticks, verbose);
  else if (name == "probe19upper") ok = run_probe19upper(dna_blob, ticks, verbose);
  else if (name == "probe20sep") ok = run_probe20sep(dna_blob, ticks, verbose);
  else if (name == "rowsharechk") ok = run_rowsharechk(dna_blob, ticks, verbose);
  else if (name == "s112share") ok = run_s112share(dna_blob, ticks, verbose);
  else if (name == "s112read") ok = run_s112read(dna_blob, ticks, verbose);
  else if (name == "s113price") ok = run_s113price(dna_blob, ticks, verbose);
  else if (name == "s113bat") ok = run_s113bat(dna_blob, ticks, verbose);
  else if (name == "s113read") ok = run_s113read(dna_blob, ticks, verbose);
  else if (name == "probe21crit") ok = run_probe21crit(dna_blob, ticks, verbose);
  else if (name == "probe22zero") ok = run_probe22zero(dna_blob, ticks, verbose);
  else if (name == "probe23vs") ok = run_probe23vs(dna_blob, ticks, verbose);
  else if (name == "zerosumchk") ok = run_zerosumchk(dna_blob, ticks, verbose);
  else if (name == "s114zs") ok = run_s114zs(dna_blob, ticks, verbose);
  else if (name == "s114read") ok = run_s114read(dna_blob, ticks, verbose);
  else if (name == "probe24kpp") ok = run_probe24kpp(dna_blob, ticks, verbose);
  else if (name == "probe25dies") ok = run_probe25dies(dna_blob, ticks, verbose);
  else if (name == "probe26repl") ok = run_probe26repl(dna_blob, ticks, verbose);
  else if (name == "probe27census") ok = run_probe27census(dna_blob, ticks, verbose);
  else if (name == "probe28clear") ok = run_probe28clear(dna_blob, ticks, verbose);
  else if (name == "replacechk") ok = run_replacechk(dna_blob, ticks, verbose);
  else if (name == "s115census") ok = run_s115census(dna_blob, ticks, verbose);
  else if (name == "s115census2") ok = run_s115census2(dna_blob, ticks, verbose);
  else if (name == "s115bat") ok = run_s115bat(dna_blob, ticks, verbose);
  else if (name == "probe29idle") ok = run_probe29idle(dna_blob, ticks, verbose);
  else if (name == "probe30gate") ok = run_probe30gate(dna_blob, ticks, verbose);
  else if (name == "probe31drift") ok = run_probe31drift(dna_blob, ticks, verbose);
  else if (name == "probe32push") ok = run_probe32push(dna_blob, ticks, verbose);
  else if (name == "probe33listen") ok = run_probe33listen(dna_blob, ticks, verbose);
  else if (name == "probe34self") ok = run_probe34self(dna_blob, ticks, verbose);
  else if (name == "probe35three") ok = run_probe35three(dna_blob, ticks, verbose);
  else if (name == "probe35run2") ok = run_probe35run2(dna_blob, ticks, verbose);
  else if (name == "probe36lesson") ok = run_probe36lesson(dna_blob, ticks, verbose);
  else if (name == "probe36run2") ok = run_probe36run2(dna_blob, ticks, verbose);
  else if (name == "probe37voice") ok = run_probe37voice(dna_blob, ticks, verbose);
  else if (name == "probe38pitch") ok = run_probe38pitch(dna_blob, ticks, verbose);
  else if (name == "probe39pair") ok = run_probe39pair(dna_blob, ticks, verbose);
  else if (name == "probe40voices") ok = run_probe40voices(dna_blob, ticks, verbose);
  else if (name == "probe41sorter") ok = run_probe41sorter(dna_blob, ticks, verbose);
  else if (name == "probe42price") ok = run_probe42price(dna_blob, ticks, verbose);
  else if (name == "probe43sleep") ok = run_probe43sleep(dna_blob, ticks, verbose);
  else if (name == "probe44slot") ok = run_probe44slot(dna_blob, ticks, verbose);
  else if (name == "probe45long") ok = run_probe45long(dna_blob, ticks, verbose);
  else if (name == "probe46pause") ok = run_probe46pause(dna_blob, ticks, verbose);
  else if (name == "probe47step") ok = run_probe47step(dna_blob, ticks, verbose);
  else if (name == "probe47run2") ok = run_probe47run2(dna_blob, ticks, verbose);
  else if (name == "rowstepchk") ok = run_rowstepchk(dna_blob, ticks, verbose);
  else if (name == "s116benefit") ok = run_s116benefit(dna_blob, ticks, verbose);
  else if (name == "s116price") ok = run_s116price(dna_blob, ticks, verbose);
  else if (name == "s116bat") ok = run_s116bat(dna_blob, ticks, verbose);
  else if (name == "probe48echo") ok = run_probe48echo(dna_blob, ticks, verbose);
  else if (name == "probe49self") ok = run_probe49self(dna_blob, ticks, verbose);
  else if (name == "g2kcriticpre") ok = run_g2kcriticpre(dna_blob, ticks, verbose);
  else if (name == "g2kcritic") ok = run_g2kcritic(dna_blob, ticks, verbose);
  else if (name == "g2kcriticread") ok = run_g2kcriticread(dna_blob, ticks, verbose);
  else if (name == "g2nowpre") ok = run_g2nowpre(dna_blob, ticks, verbose);
  else if (name == "g2now") ok = run_g2now(dna_blob, ticks, verbose);
  else if (name == "calop") ok = run_calop(dna_blob, ticks, verbose);
  else if (name == "g4") ok = run_g4(dna_blob, ticks, verbose);
  else if (name == "g2") ok = run_g2(dna_blob, ticks, verbose, Regime{});
  else if (name == "snapshot") ok = run_snapshot(dna_blob, ticks, verbose);
  else if (name == "thrpatch") ok = run_thrpatch(dna_blob, ticks, verbose);
  else if (name == "footprint") ok = run_footprint(dna_blob, ticks, verbose);
  else if (name == "g2probe") {
    // Diagnostic ceiling: dense, immediate, full-strength feedback.
    Regime r;
    r.feedback_period = 10;
    r.delay = 0;
    r.praise = 1.0f;
    r.scold = -1.0f;
    ok = run_g2(dna_blob, ticks, verbose, r);
  }
  else known = false;

  if (known) {
    // A short run prints but cannot pass, whatever it read. Without this the
    // escape hatch is just the old behaviour with an extra banner, and a
    // banner scrolls off the top of the terminal.
    const Spec* spec = effective_spec(name);
    if (spec && ticks < spec->min_ticks) return false;
    return ok;
  }

  std::printf("  unknown experiment. Available:\n"
              "    verify        every fast experiment, against its expected outcome,\n"
              "                  at its own minimum length, with the hash pinned\n"
              "    verify-long   the same plus the long-horizon ones (~30 min)\n"
              "    shipcheck     the smaller ship check, a pool of child processes;\n"
              "                  set AIBABY_SHIPCHECK_OUT (ROADMAP \"SMALLER SHIP CHECK\")\n"
              "    determinism   G1: same genome + same inputs -> identical brain\n"
              "    audio         sound reaches the auditory module, silence does not\n"
              "    vision        an object reaches the vision module, an empty field does not\n"
              "    m2            M2: a held-out classifier reads object present vs absent\n"
              "                  off the association module\n"
              "    m3            M3/G3: cube and ball produce distinguishable\n"
              "                  vocalisations after the caregiver has named them\n"
              "    babble        the vocal tract has variety for reward to shape\n"
              "    calibrate     is this genome still at its measured operating point:\n"
              "                  free-running rates, amplitude floor, in-degree caps\n"
              "    sleep         fatigue discharges and the voice stops (needs 1.6M: the\n"
              "                  creature drops off at 1.035M and wakes at 1.22M)\n"
              "    g4            G4: structure grows only when needed — flat while error\n"
              "                  improves, only on a plateau, never past the DNA cap,\n"
              "                  with a forced arm proving the path works (~1.5M ticks)\n"
              "    g2            rewarded vocalisations increase within a session\n"
              "    g2probe       same, with dense immediate feedback: a diagnostic\n"
              "                  ceiling on how far reward can move this behaviour\n"
              "    g3probe       G3's ceiling: how well an idealised teacher can make\n"
              "                  the voice depend on the object it is shown\n"
              "    v1probe       is the visual cortex tuned the way its map says:\n"
              "                  measured orientation preference against predicted\n"
              "    m3probe       reads every module on the way with the same\n"
              "                  classifier: where the object and the word are, and\n"
              "                  where they stop being legible\n"
              "    pcprobe       is the critic a forward model — does it beat simply\n"
              "                  predicting the next frame looks like this one\n"
              "    audprobe      which word was said, with nothing in view, read at\n"
              "                  three integration windows\n"
              "    eligprobe     is the eligibility trace on central->vocal\n"
              "                  conditional on the object, or only large\n"
              "    dwprobe       what R-STDP actually writes: how much of the weight\n"
              "                  change depends on which object was shown\n"
              "    shapeprobe    would a coherent visual front-end survive a tract —\n"
              "                  the gate on building a new sense, run outside the brain\n"
              "    projprobe     can a sparse tract carry this code at all — the same\n"
              "                  activity pushed through a projection in software\n"
              "    condprobe     g3probe with the condition delivered by ear instead\n"
              "    footprint     what the genome provisions against what the\n"
              "                  creature wires; FAILS if any synapse or reverse\n"
              "                  entry was dropped, which means the built brain is\n"
              "                  not the one the genome describes\n"
              "                  of by eye, so a null cannot be blamed on delivery\n"
              "    apicalprobe   does the apical compartment run, and does the\n"
              "                  plateau carry the object (DNA v25)\n"
              "    oscprobe      did the rhythm entrain, and did it produce a phase\n"
              "                  code — busier neurons firing earlier (DNA v26)\n"
              "    gazeprobe     what a displaced toy costs the visual code, whether\n"
              "                  an active fovea recovers it (DNA v31), and whether\n"
              "                  the same controller survives a motor and the eye port\n"
              "    invprobe      is displacement tolerance LEARNABLE here: three arms\n"
              "                  raised centred, jittered, or not at all, one curve\n"
              "    cpprobe       does closing the critical period protect early\n"
              "                  learning against later contradiction (DNA v28)\n"
              "    snapshot      a creature saved mid-life and resumed is bit-identical\n"
              "                  to the one that never stopped, with a perturbed control\n");
  return false;
}

namespace {

// --- verify ----------------------------------------------------------------
//
// "The suite is green" used to mean remembering that three of its eighteen
// entries legitimately exit 1 — v1probe because the shipped genome has no
// visual cortex, apicalprobe and oscprobe because the mechanisms they watch
// ship off. Three exceptions carried in a person's head is not a test; it is a
// test plus a chance to misremember, and the chance gets taken on the day the
// answer matters.
//
// So the table above records what each experiment is *supposed* to do, and this
// compares against that. A guard that starts passing is as red as a milestone
// that starts failing — it means the mechanism it watches quietly came on.
bool run_verify(const std::vector<uint8_t>& dna_blob, bool long_tier, bool teach_tier,
                bool verbose) {
  std::printf("verify: every %s experiment at its own minimum length, against the\n"
              "        outcome it is supposed to have.\n\n",
              long_tier ? "fast and long-horizon" : "fast");

  // The hash first and on its own, because it is the one check that fails for
  // a reason unrelated to any experiment: something in the kernel changed
  // behaviour. Everything after it would be a fact about a different creature.
  uint64_t hash = 0;
  std::printf("  --- determinism and the pinned hash ---\n");
  const bool det = run_determinism(dna_blob, 120000, verbose, &hash);
  const bool hash_ok = hash == kPinnedHash;
  if (!hash_ok) {
    std::printf("\n  HASH MOVED — %016llx, recorded %016llx.\n"
                "  Some behaviour changed. If that was on purpose, update kPinnedHash\n"
                "  in host/src/experiments.cpp and say in the changelog what moved it.\n"
                "  If it was not, nothing below is a measurement of the same creature.\n",
                (unsigned long long)hash, (unsigned long long)kPinnedHash);
  } else {
    std::printf("  hash              %016llx  as recorded\n", (unsigned long long)hash);
    // §83. What this hash CANNOT see, said here because a PASS reads as
    // reassurance and on some genomes it is vacuous. It is taken at 120000
    // ticks and this creature's first sleep is near 1040000, so the hashed run
    // never sleeps: ANY MECHANISM GATED ON SLEEP IS INVISIBLE TO IT. DNA v85's
    // dream is exactly that, and a dream genome matches this constant
    // bit-for-bit while demonstrably changing the creature — voicing asleep
    // goes from 0.0% to 31.5% of motor frames. A moved hash means waking
    // behaviour changed; an unmoved one does not mean nothing did.
    std::printf("                    BLIND TO SLEEP-GATED MECHANISMS: taken at"
                " 120000 ticks,\n"
                "                    and first sleep is near 1040000, so the hashed run\n"
                "                    never sleeps. An unmoved hash does not mean nothing"
                " changed.\n");
  }

  uint32_t passed = 0, failed = 0, open = 0, read_ok = 0, guards = 0;
  double total_secs = 0.0, slowest_secs = 0.0;
  const char* slowest = "";
  std::string bad;
  for (const Spec& s : kSpecs) {
    if (s.tier == Tier::kLong && !long_tier) continue;
    if (s.tier == Tier::kTeach && !teach_tier) continue;
    if (s.tier == Tier::kManual) continue;  // by name only, never in a battery
    if (std::strcmp(s.name, "determinism") == 0) continue;
    std::printf("\n  --- %s, %llu ticks ---\n", s.name, (unsigned long long)s.min_ticks);
    // Timed, because a tier can only be curated on evidence. `verify-long` is
    // documented as "something you run before a commit" and measured at ELEVEN
    // HOURS AND FORTY-EIGHT MINUTES, and nothing in its output said which
    // experiment was responsible. A suite that cannot be profiled gets slower
    // until it stops being run, which is the failure the kTeach split was
    // already written to prevent once.
    const auto t0 = std::chrono::steady_clock::now();
    const bool got = run_experiment(s.name, dna_blob, s.min_ticks, verbose);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    total_secs += secs;
    if (secs > slowest_secs) { slowest_secs = secs; slowest = s.name; }
    std::printf("  [%s took %.1f s]\n", s.name, secs);
    // An instrument's bool is not a verdict, so it is counted as read rather than
    // compared against an expectation it does not have. It still fails loudly if it
    // returns false, because for these functions false means the apparatus broke --
    // a DNA that would not load, a missing module, too few usable creatures, or the
    // experiment's own self-check saying its instrument is wrong. That is exactly
    // the signal `salience` could not send for 25 days.
    if (s.expect == Expect::kRead) {
      if (got) {
        ++passed;
        ++read_ok;
      } else {
        ++failed;
        bad += std::string("    ") + s.name +
               "  instrument did not complete — apparatus, not content:\n"
               "               it returns false only on a load failure, a missing\n"
               "               module, too few usable creatures, or its own\n"
               "               self-check. Read its output, not this line.\n"
               "               AND IF ITS OUTPUT SHOWS A MEASURED VERDICT INSTEAD,\n"
               "               THIS LINE IS THE LIE AND THE REGISTRATION IS THE BUG:\n"
               "               a measured false is kPass or kOpen, never kRead.\n"
               "               §80 stage 8 moved three rows for exactly that.\n";
      }
      continue;
    }
    const bool want = s.expect == Expect::kPass;
    if (got == want) {
      ++passed;
      if (s.expect == Expect::kOpen) ++open;
      if (s.expect == Expect::kGuard) ++guards;
    } else {
      ++failed;
      bad += std::string("    ") + s.name +
             (want ? "  expected PASS, got FAIL\n"
              : s.expect == Expect::kOpen
                  ? "  expected FAIL (open milestone), got PASS — READ THIS ONE.\n"
                    "               A milestone this project has never met just did.\n"
                  : "  expected FAIL (guard), got PASS — the mechanism it watches\n"
                    "               is no longer off\n");
    }
  }

  std::printf("\n\n========================================================\n");
  std::printf("  determinism       %s\n", det ? "PASS" : "FAIL");
  std::printf("  pinned hash       %s\n", hash_ok ? "PASS" : "FAIL");
  std::printf("  experiments       %u as expected, %u not\n", passed, failed);
  std::printf("  wall time         %.1f min, slowest `%s` at %.1f min\n",
              total_secs / 60.0, slowest, slowest_secs / 60.0);
  if (open) {
    std::printf("  open milestones   %u still failing, which is what \"as expected\"\n"
                "                    means for them\n", open);
  }
  // THE GENOME-DEPENDENT LABEL, PRINTED RATHER THAN CARRIED IN SOMEONE'S HEAD.
  // Most guards refuse because THIS genome has no kContext module (§80 stage 8
  // registered 29 of them that way, on the project's own rule). On a context
  // genome they measure instead, and each will then be reported as a guard that
  // came on. No Expect value encodes an expectation that depends on the genome,
  // so the suite says out loud which genome its expectations are relative to.
  if (guards) {
    // §83. This line used to name `dna/default.toml` even when `--dna` had
    // pointed somewhere else, which is the one misreading the line exists to
    // prevent. The path is not available here — `run_verify` takes a blob — so
    // it names no file rather than naming the wrong one.
    std::printf("  guards            %u refused as expected — AND THAT EXPECTATION IS\n"
                "                    RELATIVE TO THE GENOME YOU RAN, WHICH THIS LINE\n"
                "                    CANNOT NAME. On the shipped genome most of them\n"
                "                    refuse only\n"
                "                    because it has no kContext module; on a context\n"
                "                    genome (tools/genome_add_context.py) they measure,\n"
                "                    and every one will then read \"got PASS — the\n"
                "                    mechanism it watches is no longer off\". That is\n"
                "                    this line being honest, not a regression.\n",
                guards);
  }
  if (read_ok) {
    std::printf("  instruments       %u read, and an instrument's bool is NOT a verdict:\n"
                "                    it prints a measurement and cannot fail on content\n",
                read_ok);
  }
  if (!bad.empty()) std::printf("%s", bad.c_str());
  const bool ok = det && hash_ok && failed == 0;
  std::printf("  verify %s\n", ok ? "PASS" : "FAIL");
  if (ok && !(long_tier && teach_tier)) {
    std::printf("  (this tier only — verify-long adds the minute-scale experiments,\n"
                "   verify-teach the hour-scale teaching ones, verify-all both)\n");
  }
  std::printf("========================================================\n");
  return ok;
}

// --- the smaller ship check ---------------------------------------------------
//
// ROADMAP "SMALLER SHIP CHECK — DRAFT" (2026-12-25), built at the owner's word
// "yes, build the smaller ship check and test it". NOT REGISTERED: until it is,
// nothing this prints is a ship-track reading.
//
// It keeps Stage 2's job -- catch a lost verdict the nine-row battery cannot
// see -- but `run_verify` runs every entry one after another in one process,
// and most entries use one core. Here each kept entry is its own child process
// of this binary, at most 14 at a time, with its verdict in its exit status
// (main.cpp: 0 when the experiment returns true, 1 otherwise).
//
// Input is the environment only:
//   AIBABY_SHIPCHECK_OUT      directory for every child's stdout and stderr and
//                             the summaries (required; created if missing)
//   AIBABY_SHIPCHECK_CAND     the candidate genome (.toml); absent = baseline only
//   AIBABY_SHIPCHECK_BASEDIR  an earlier baseline run's OUT, reused instead of
//                             running the shipped genome again (needs CAND)
//   AIBABY_SHIPCHECK_SMOKE    a tick cap for a structure-only smoke: entries run
//                             short, verdicts are withheld, the run returns false
//   AIBABY_JOBS               pool size, 1 to 14, default 14
// The shipped genome is always dna/default.toml, and `--dna` must be it.

constexpr const char* kShipBase = "dna/default.toml";
// Priced by the battery on 12 to 192 seeds each; their registry versions are
// not byte-identical to the battery's cells (disclosed in the draft).
const char* const kShipBatteryRows[] = {"g2",      "snapshot",  "turntake",   "g4",
                                        "imitate", "quietecho", "teachsound", "retain"};
// Dropped (the owner's call, 2026-12-25): their shared retention runner
// overwrites the genome's context dose (context_slots, context_source and more)
// with its own, so they cannot test an ear-index candidate. On the share
// candidate the first smoke showed the patched genome rejected at hatch ("invalid
// plasticity parameters": row_share != 0 with the runner's own slot count), so
// they build no candidate brain. They were also the two costliest entries.
const char* const kShipDoseOverride[] = {"blockwhere", "orthovocab"};
// CONCURRENCY IDENTITY: run alone, one at a time, before the pool starts.
// The first smoke had `cost` here, and it printed DIFFERS: its stdout carries
// its own WALL CLOCK line, so it can never be byte-identical across runs. It
// was the only kept entry whose stdout carries a timing line (grep of the
// smoke's outputs), so it was replaced by `errprobe` (long tier, cheap) AFTER
// that failure -- disclosed in the build note, and the launch waits for the
// owner's go. `cost` stays in the pool as an ordinary entry.
const char* const kShipAlone[] = {"determinism", "calibrate", "errprobe"};

struct ShipJob {
  std::string name;
  uint64_t min_ticks = 0;
  Tier tier = Tier::kFast;
  std::string label;  // "base", "cand" or "alone": the subdirectory
  std::string dna;
};

struct ShipRes {
  bool ran = false;
  bool signaled = false;
  int exit_code = -1;
  int dose_exit = -1;  // from `DOSE END exit=N`; -1 if the line never came
  double wall = 0.0;
  double core = 0.0;
  std::map<std::string, unsigned long long> dose;
  bool complete() const {
    return ran && !signaled && (exit_code == 0 || exit_code == 1) && dose_exit == exit_code;
  }
  unsigned long long brains() const {
    unsigned long long n = 0;
    for (const auto& kv : dose) n += kv.second;
    return n;
  }
};

bool ship_read_file(const std::string& path, std::string* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  return true;
}

// FNV-1a over the file's bytes: a fingerprint for "same binary, same genome",
// recorded with a baseline so a later candidate run can refuse a stale one.
bool ship_fingerprint(const std::string& path, uint64_t* out) {
  std::string s;
  if (!ship_read_file(path, &s)) return false;
  uint64_t h = 1469598103934665603ull;
  for (const char c : s) {
    h ^= uint64_t(uint8_t(c));
    h *= 1099511628211ull;
  }
  *out = h;
  return true;
}

void ship_parse_err(const std::string& path, ShipRes* r) {
  std::ifstream f(path);
  std::string line;
  while (std::getline(f, line)) {
    if (line.rfind("DOSE END exit=", 0) == 0) {
      r->dose_exit = std::atoi(line.c_str() + 14);
    } else if (line.rfind("DOSE ", 0) == 0) {
      const size_t b = line.rfind(" brains=");
      if (b != std::string::npos && b > 5) {
        r->dose[line.substr(5, b - 5)] = std::strtoull(line.c_str() + b + 8, nullptr, 10);
      }
    }
  }
}

std::string ship_path(const std::string& dir, const ShipJob& j, const char* ext) {
  return dir + "/" + j.label + "/" + j.name + ext;
}

// Runs every job as a child of `exe`, at most `max_jobs` at once, in the order
// given. A fork or exec failure leaves the job not `complete()`.
void ship_pool(const std::vector<ShipJob>& jobs, std::vector<ShipRes>* res,
               const std::string& exe, const std::string& out_dir, uint64_t smoke,
               unsigned max_jobs) {
  res->assign(jobs.size(), ShipRes{});
  std::map<pid_t, size_t> live;
  std::vector<std::chrono::steady_clock::time_point> t0(jobs.size());
  size_t next = 0, done = 0;
  while (done < jobs.size()) {
    while (live.size() < max_jobs && next < jobs.size()) {
      const ShipJob& j = jobs[next];
      const uint64_t ticks = smoke > 0 && smoke < j.min_ticks ? smoke : j.min_ticks;
      const std::string out_path = ship_path(out_dir, j, ".out");
      const std::string err_path = ship_path(out_dir, j, ".err");
      const std::string ticks_s = std::to_string(ticks);
      std::vector<const char*> argv = {exe.c_str(), "--experiment", j.name.c_str(),
                                       "--ticks",   ticks_s.c_str(), "--dna",
                                       j.dna.c_str()};
      if (ticks < j.min_ticks) argv.push_back("--allow-short");
      argv.push_back(nullptr);
      std::fflush(stdout);
      std::fflush(stderr);
      const pid_t pid = fork();
      if (pid == 0) {
        const int fo = open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const int fe = open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fo < 0 || fe < 0) _exit(127);
        dup2(fo, 1);
        dup2(fe, 2);
        close(fo);
        close(fe);
        setenv("AIBABY_DOSE_LOG", "1", 1);
        execv(exe.c_str(), const_cast<char* const*>(argv.data()));
        _exit(127);
      }
      if (pid < 0) {
        std::fprintf(stderr, "  shipcheck: fork failed for %s %s\n", j.label.c_str(),
                     j.name.c_str());
        ++done;
      } else {
        live[pid] = next;
        t0[next] = std::chrono::steady_clock::now();
      }
      ++next;
    }
    if (live.empty()) continue;
    int st = 0;
    struct rusage ru;
    std::memset(&ru, 0, sizeof ru);
    const pid_t pid = wait4(-1, &st, 0, &ru);
    if (pid < 0) {
      if (errno == EINTR) continue;
      break;
    }
    const auto it = live.find(pid);
    if (it == live.end()) continue;
    const size_t i = it->second;
    live.erase(it);
    ShipRes& r = (*res)[i];
    r.ran = true;
    r.wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0[i]).count();
    r.core = double(ru.ru_utime.tv_sec) + double(ru.ru_utime.tv_usec) * 1e-6 +
             double(ru.ru_stime.tv_sec) + double(ru.ru_stime.tv_usec) * 1e-6;
    if (WIFEXITED(st)) {
      r.exit_code = WEXITSTATUS(st);
    } else {
      r.signaled = true;
    }
    ship_parse_err(ship_path(out_dir, jobs[i], ".err"), &r);
    ++done;
    std::fprintf(stderr, "  [%zu/%zu] %s %s: %s, %.0f s wall, %.0f core-s\n", done,
                 jobs.size(), jobs[i].label.c_str(), jobs[i].name.c_str(),
                 r.signaled ? "SIGNAL"
                 : !r.complete() ? "INCOMPLETE"
                                 : "complete",
                 r.wall, r.core);
  }
}

bool ship_write_summary(const std::string& path, uint64_t fp_exe, uint64_t fp_base,
                        uint64_t smoke, const std::vector<ShipJob>& jobs,
                        const std::vector<ShipRes>& res, const std::string& label) {
  FILE* f = std::fopen(path.c_str(), "w");
  if (!f) return false;
  std::fprintf(f, "# shipcheck exe=%016llx base=%016llx smoke=%llu\n",
               (unsigned long long)fp_exe, (unsigned long long)fp_base,
               (unsigned long long)smoke);
  for (size_t i = 0; i < jobs.size(); ++i) {
    if (jobs[i].label != label) continue;
    const ShipRes& r = res[i];
    std::fprintf(f, "%s\t%d\t%d\t%d\t%d\t%.3f\t%.3f\t", jobs[i].name.c_str(), r.ran ? 1 : 0,
                 r.signaled ? 1 : 0, r.exit_code, r.dose_exit, r.wall, r.core);
    bool first = true;
    for (const auto& kv : r.dose) {
      std::fprintf(f, "%s%s#%llu", first ? "" : "|", kv.first.c_str(), kv.second);
      first = false;
    }
    std::fprintf(f, "\n");
  }
  return std::fclose(f) == 0;
}

// Reads a summary written above. Returns false if the file or its header is
// missing; `*hdr_ok` says whether the fingerprints and the smoke cap match.
bool ship_read_summary(const std::string& path, uint64_t fp_exe, uint64_t fp_base,
                       uint64_t smoke, std::map<std::string, ShipRes>* out, bool* hdr_ok) {
  std::ifstream f(path);
  std::string line;
  if (!f || !std::getline(f, line)) return false;
  unsigned long long e = 0, b = 0, s = 0;
  if (std::sscanf(line.c_str(), "# shipcheck exe=%llx base=%llx smoke=%llu", &e, &b, &s) != 3) {
    return false;
  }
  *hdr_ok = e == fp_exe && b == fp_base && s == smoke;
  while (std::getline(f, line)) {
    std::vector<std::string> col;
    size_t p = 0;
    for (;;) {
      const size_t q = line.find('\t', p);
      col.push_back(line.substr(p, q == std::string::npos ? std::string::npos : q - p));
      if (q == std::string::npos) break;
      p = q + 1;
    }
    if (col.size() < 8) continue;
    ShipRes r;
    r.ran = col[1] == "1";
    r.signaled = col[2] == "1";
    r.exit_code = std::atoi(col[3].c_str());
    r.dose_exit = std::atoi(col[4].c_str());
    r.wall = std::atof(col[5].c_str());
    r.core = std::atof(col[6].c_str());
    size_t a = 0;
    while (a < col[7].size()) {
      size_t z = col[7].find('|', a);
      if (z == std::string::npos) z = col[7].size();
      const std::string kv = col[7].substr(a, z - a);
      const size_t h = kv.rfind('#');
      if (h != std::string::npos) r.dose[kv.substr(0, h)] = std::strtoull(kv.c_str() + h + 1, nullptr, 10);
      a = z + 1;
    }
    (*out)[col[0]] = r;
  }
  return true;
}

const char* ship_tier(Tier t) {
  return t == Tier::kFast ? "fast" : t == Tier::kLong ? "long" : "teach";
}

bool run_shipcheck(const std::vector<uint8_t>& dna_blob) {
  std::printf(
      "shipcheck: the smaller ship check (ROADMAP \"SMALLER SHIP CHECK\"). NOT REGISTERED:\n"
      "           nothing below is a ship-track reading until it is.\n\n");
  const char* e_out = std::getenv("AIBABY_SHIPCHECK_OUT");
  const char* e_cand = std::getenv("AIBABY_SHIPCHECK_CAND");
  const char* e_basedir = std::getenv("AIBABY_SHIPCHECK_BASEDIR");
  const char* e_smoke = std::getenv("AIBABY_SHIPCHECK_SMOKE");
  const char* e_jobs = std::getenv("AIBABY_JOBS");
  if (!e_out || !*e_out) {
    std::printf("  VOID: set AIBABY_SHIPCHECK_OUT to an output directory (see the comment\n"
                "  above run_shipcheck in host/src/experiments.cpp).\n");
    return false;
  }
  const std::string out = e_out;
  const std::string cand = e_cand ? e_cand : "";
  const std::string basedir = e_basedir ? e_basedir : "";
  const uint64_t smoke = e_smoke ? std::strtoull(e_smoke, nullptr, 10) : 0;
  unsigned max_jobs = 14;
  if (e_jobs && std::atoi(e_jobs) > 0) max_jobs = unsigned(std::atoi(e_jobs));
  if (max_jobs > 14u) max_jobs = 14u;
  if (!basedir.empty() && cand.empty()) {
    std::printf("  VOID: AIBABY_SHIPCHECK_BASEDIR reuses a baseline for a candidate run;\n"
                "  without AIBABY_SHIPCHECK_CAND there is nothing to compare.\n");
    return false;
  }
  char exe_buf[PATH_MAX];
  const ssize_t exe_n = readlink("/proc/self/exe", exe_buf, sizeof exe_buf - 1);
  if (exe_n <= 0) {
    std::printf("  VOID: cannot resolve /proc/self/exe\n");
    return false;
  }
  exe_buf[exe_n] = '\0';
  const std::string exe = exe_buf;
  std::printf("  binary    %s\n  out       %s\n  candidate %s\n  baseline  %s\n  pool      %u\n",
              exe.c_str(), out.c_str(), cand.empty() ? "(none: baseline only)" : cand.c_str(),
              basedir.empty() ? "run here" : basedir.c_str(), max_jobs);
  if (smoke > 0) {
    std::printf("  SMOKE     entries capped at %llu ticks; STRUCTURE ONLY, verdicts withheld\n",
                (unsigned long long)smoke);
  }

  // 1. G-BINARY.
  std::vector<uint8_t> base_blob;
  std::string err;
  const bool base_compiled = compile_dna_toml(kShipBase, base_blob, err);
  const bool same_blob = base_compiled && base_blob == dna_blob;
  uint64_t fp_exe = 0, fp_base = 0;
  const bool fp_ok = ship_fingerprint(exe, &fp_exe) && ship_fingerprint(kShipBase, &fp_base);
  uint64_t hash = 0;
  const bool det = same_blob && run_determinism(dna_blob, 120000, false, &hash);
  const bool g1 = same_blob && fp_ok && det && hash == kPinnedHash;
  std::printf("  1. G-BINARY  --dna is %s (%s); pinned hash %016llx (want %016llx); "
              "fingerprints binary %016llx, genome %016llx: %s\n",
              kShipBase, same_blob ? "same blob" : "NOT the same blob",
              (unsigned long long)hash, (unsigned long long)kPinnedHash,
              (unsigned long long)fp_exe, (unsigned long long)fp_base, g1 ? "PASS" : "VOID");
  if (!g1) return false;

  std::vector<uint8_t> cand_blob;
  const std::string base_key = dose_key(dna_blob);
  std::string cand_key;
  if (!cand.empty()) {
    if (!compile_dna_toml(cand, cand_blob, err) || (cand_key = dose_key(cand_blob)).empty()) {
      std::printf("  VOID: the candidate %s does not compile or load: %s\n", cand.c_str(),
                  err.c_str());
      return false;
    }
  }
  const bool dose_applies = !cand.empty() && cand_key != base_key;
  std::printf("  doses     shipped \"%s\"%s%s%s\n", base_key.c_str(),
              cand.empty() ? "" : ", candidate \"", cand_key.c_str(), cand.empty() ? "" : "\"");

  // The set: every kPass entry except the battery's rows.
  std::vector<const Spec*> kept;
  unsigned n_fast = 0, n_long = 0, n_teach = 0;
  for (const Spec& s : kSpecs) {
    if (s.expect != Expect::kPass || s.tier == Tier::kManual) continue;
    bool battery = false;
    for (const char* b : kShipBatteryRows) battery = battery || std::strcmp(s.name, b) == 0;
    if (battery) continue;
    bool override_dose = false;
    for (const char* d : kShipDoseOverride) override_dose = override_dose || std::strcmp(s.name, d) == 0;
    if (override_dose) continue;
    kept.push_back(&s);
    (s.tier == Tier::kFast ? n_fast : s.tier == Tier::kLong ? n_long : n_teach) += 1;
  }
  std::printf("  the set   %zu kPass entries (%u fast, %u long, %u teach); battery rows dropped;"
              " dropped as overriding the dose: blockwhere, orthovocab\n",
              kept.size(), n_fast, n_long, n_teach);

  mkdir(out.c_str(), 0755);
  mkdir((out + "/base").c_str(), 0755);
  mkdir((out + "/cand").c_str(), 0755);
  mkdir((out + "/alone").c_str(), 0755);

  // 2. G-BASELINE.
  const bool reuse = !basedir.empty();
  std::map<std::string, ShipRes> base_res;
  if (reuse) {
    bool hdr_ok = false;
    const bool read = ship_read_summary(basedir + "/base/summary.tsv", fp_exe, fp_base, smoke,
                                        &base_res, &hdr_ok);
    std::string missing;
    for (const Spec* s : kept) {
      const auto it = base_res.find(s->name);
      if (it == base_res.end() || !it->second.complete()) missing += std::string(" ") + s->name;
    }
    const bool g2 = read && hdr_ok && missing.empty();
    std::printf("  2. G-BASELINE  %s/base/summary.tsv: %s; fingerprints and smoke cap %s; "
                "incomplete or missing:%s: %s\n",
                basedir.c_str(), read ? "read" : "NOT READ", hdr_ok ? "match" : "DO NOT MATCH",
                missing.empty() ? " none" : missing.c_str(), g2 ? "PASS" : "VOID");
    if (!g2) return false;
  } else {
    std::printf("  2. G-BASELINE  the shipped genome runs in this pool: PASS\n");
  }

  // The alone runs, one at a time, before anything else is running.
  std::vector<ShipJob> alone;
  for (const char* a : kShipAlone) {
    const Spec* s = find_spec(a);
    if (!s) {
      std::printf("  VOID: %s is not in the registry\n", a);
      return false;
    }
    alone.push_back({a, s->min_ticks, s->tier, "alone", kShipBase});
  }
  std::vector<ShipRes> alone_res;
  ship_pool(alone, &alone_res, exe, out, smoke, 1u);

  // The pool: the shipped genome (unless reused) and the candidate, longest first.
  std::vector<ShipJob> jobs;
  for (const Spec* s : kept) {
    if (!reuse) jobs.push_back({s->name, s->min_ticks, s->tier, "base", kShipBase});
    if (!cand.empty()) jobs.push_back({s->name, s->min_ticks, s->tier, "cand", cand});
  }
  std::stable_sort(jobs.begin(), jobs.end(), [](const ShipJob& a, const ShipJob& b) {
    if (a.min_ticks != b.min_ticks) return a.min_ticks > b.min_ticks;
    if (a.tier != b.tier) return int(a.tier) > int(b.tier);
    return false;
  });
  std::vector<ShipRes> res;
  const auto pool_t0 = std::chrono::steady_clock::now();
  ship_pool(jobs, &res, exe, out, smoke, max_jobs);
  const double pool_wall =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - pool_t0).count();
  if (!reuse) ship_write_summary(out + "/base/summary.tsv", fp_exe, fp_base, smoke, jobs, res, "base");
  if (!cand.empty()) ship_write_summary(out + "/cand/summary.tsv", fp_exe, fp_base, smoke, jobs, res, "cand");
  std::map<std::string, ShipRes> cand_res;
  for (size_t i = 0; i < jobs.size(); ++i) {
    (jobs[i].label == "base" ? base_res : cand_res)[jobs[i].name] = res[i];
  }

  // 3. CONCURRENCY IDENTITY.
  bool g3 = true;
  std::string g3_detail;
  for (size_t i = 0; i < alone.size(); ++i) {
    std::string a, b;
    const std::string pooled = (reuse ? basedir : out) + "/base/" + alone[i].name + ".out";
    const bool same = alone_res[i].complete() &&
                      ship_read_file(ship_path(out, alone[i], ".out"), &a) &&
                      ship_read_file(pooled, &b) && a == b;
    g3 = g3 && same;
    g3_detail += " " + alone[i].name + (same ? " identical" : " DIFFERS");
  }
  std::printf("  3. CONCURRENCY IDENTITY  alone vs pooled stdout:%s: %s\n", g3_detail.c_str(),
              g3 ? "PASS" : "VOID");

  // 4. COMPLETION.
  std::string incomplete;
  for (size_t i = 0; i < alone.size(); ++i) {
    if (!alone_res[i].complete()) incomplete += " alone/" + alone[i].name;
  }
  for (size_t i = 0; i < jobs.size(); ++i) {
    if (!res[i].complete()) incomplete += " " + jobs[i].label + "/" + jobs[i].name;
  }
  const bool g4 = incomplete.empty();
  std::printf("  4. COMPLETION  %zu children, incomplete:%s: %s\n", alone.size() + jobs.size(),
              g4 ? " none" : incomplete.c_str(), g4 ? "PASS" : "VOID");

  // 5. DOSE CHECK.
  const std::map<std::string, ShipRes>& dose_src = cand.empty() ? base_res : cand_res;
  const std::string& want_key = cand.empty() ? base_key : cand_key;
  std::set<std::string> not_tested;
  unsigned lt_n = 0, lt_not = 0;
  std::printf("  5. DOSE CHECK  every brain each entry built, against the %s dose%s\n",
              cand.empty() ? "shipped" : "candidate's",
              cand.empty() ? " (baseline run: recorded only)" : "");
  for (const Spec* s : kept) {
    const auto it = dose_src.find(s->name);
    const ShipRes r = it == dose_src.end() ? ShipRes{} : it->second;
    const unsigned long long total = r.brains();
    const auto m = r.dose.find(want_key);
    const unsigned long long match = m == r.dose.end() ? 0ull : m->second;
    const char* label = total == 0       ? "NOT TESTED (no brains)"
                        : match == total ? "TESTED"
                        : match == 0     ? "NOT TESTED (none)"
                                         : "NOT TESTED (some)";
    if (match != total || total == 0) not_tested.insert(s->name);
    if (s->tier != Tier::kFast) {
      ++lt_n;
      if (match != total || total == 0) ++lt_not;
    }
    std::string others;
    for (const auto& kv : r.dose) {
      if (kv.first != want_key) others += "  [" + kv.first + "] " + std::to_string(kv.second);
    }
    std::printf("       %-5s %-16s %-22s %llu of %llu brains%s\n", ship_tier(s->tier), s->name,
                label, match, total, others.c_str());
  }
  const bool g5 = !dose_applies || 2u * lt_not <= lt_n;
  if (!dose_applies && !cand.empty()) {
    std::printf("     NOT APPLICABLE: the candidate carries the shipped context dose\n");
  }
  std::printf("     long and teach entries NOT TESTED: %u of %u (VOID above half): %s\n", lt_not,
              lt_n, cand.empty() ? "recorded" : g5 ? "PASS" : "VOID");

  const bool void_so_far = !g3 || !g4 || (!cand.empty() && !g5);
  if (smoke > 0) {
    std::printf("  6. STALE  withheld (smoke)\n\n  SMOKE: verdicts withheld; STRUCTURE ONLY, NEVER "
                "READ OR QUOTED. Pool wall %.0f s.%s\n",
                pool_wall, void_so_far ? " A stop above would VOID a full run." : "");
    return false;
  }
  if (void_so_far) {
    std::printf("\n  VOID: a stop above failed; no verdict is read.\n");
    return false;
  }

  // 6. STALE.
  std::set<std::string> stale;
  for (const Spec* s : kept) {
    if (base_res[s->name].exit_code != 0) stale.insert(s->name);
  }
  std::string stale_s;
  for (const std::string& s : stale) stale_s += " " + s;
  const bool g6 = stale.size() <= 3u;
  std::printf("  6. STALE  kept entries that FAIL on the shipped genome:%s (VOID above 3): %s\n",
              stale.empty() ? " none" : stale_s.c_str(), g6 ? "PASS" : "VOID");
  if (!g6) {
    std::printf("\n  VOID: the set has rotted; the owner decides.\n");
    return false;
  }

  // Timing, printed for every full run: it prices the next one.
  double sum_core = 0.0, max_wall = 0.0;
  std::printf("\n  PRINTED ONLY: wall and core seconds per entry (%s)\n",
              cand.empty() ? "shipped genome" : "both genomes in one pool");
  for (size_t i = 0; i < jobs.size(); ++i) {
    sum_core += res[i].core;
    max_wall = std::max(max_wall, res[i].wall);
    std::printf("    %-4s %-5s %-16s %9.0f s wall %10.0f core-s\n", jobs[i].label.c_str(),
                ship_tier(jobs[i].tier), jobs[i].name.c_str(), res[i].wall, res[i].core);
  }
  std::printf("    pool wall %.0f s; core-s %.0f; longest child %.0f s\n", pool_wall, sum_core,
              max_wall);

  if (cand.empty()) {
    std::printf("\n  BASELINE RECORDED: %s/base/summary.tsv (fingerprints binary %016llx, genome "
                "%016llx).\n  A candidate run reuses it with AIBABY_SHIPCHECK_BASEDIR=%s.\n",
                out.c_str(), (unsigned long long)fp_exe, (unsigned long long)fp_base,
                out.c_str());
    return true;
  }

  // The reading (verdicts only).
  std::string harm, gained, unread_flips;
  for (const Spec* s : kept) {
    const int b = base_res[s->name].exit_code, c = cand_res[s->name].exit_code;
    const bool read = !stale.count(s->name) && !(dose_applies && not_tested.count(s->name));
    if (b == 0 && c == 1) (read ? harm : unread_flips) += std::string(" ") + s->name;
    if (b == 1 && c == 0) gained += std::string(" ") + s->name;
  }
  std::printf("\n  PRINTED ONLY: FAIL -> PASS:%s; PASS -> FAIL in entries not read:%s\n",
              gained.empty() ? " none" : gained.c_str(),
              unread_flips.empty() ? " none" : unread_flips.c_str());
  std::printf("  Each entry's output: %s/cand/NAME.out against %s/base/NAME.out\n", out.c_str(),
              (reuse ? basedir : out).c_str());
  if (!harm.empty()) {
    std::printf("\n  READING: HARM FOUND —%s\n  PASS on the shipped genome, FAIL on the "
                "candidate. Not ship-ready until the owner has looked at each.\n",
                harm.c_str());
    return false;
  }
  std::printf("\n  READING: CLEAN — no read entry lost its verdict. NEVER \"no cost\": the\n"
              "  battery's priced costs travel with every claim.\n");
  return true;
}

}  // namespace
}  // namespace aibaby_host
