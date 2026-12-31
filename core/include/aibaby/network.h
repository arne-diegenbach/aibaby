// Leaky integrate-and-fire network with spatial wiring, axonal delay, and
// reward-modulated STDP.
//
// Layout is struct-of-arrays throughout: the tick loop is a streaming pass
// over neurons and the plasticity pass is a streaming pass over synapses, and
// neither wants to drag the other's fields through cache.
//
// Every array is sized for n_max at birth, so growth (M4) is a bump of
// module.count, never an allocation.

#ifndef AIBABY_NETWORK_H
#define AIBABY_NETWORK_H

#include <vector>

#include "aibaby/arena.h"
#include "aibaby/config.h"
#include "aibaby/dna.h"
#include "aibaby/rng.h"

namespace aibaby {

class SnapshotReader;
class SnapshotWriter;

// INSTRUMENT ONLY -- the smaller ship check's DOSE CHECK (ROADMAP "SMALLER SHIP
// CHECK"). If set, Network::build calls it once with the genome it is about to
// build, so the host can count which context dose every brain in a run carried.
// Null in every run that does not ask for it. No creature reads it; it is not
// hashed and not in save_state. The host sets it once, before any creature
// exists, and never changes it again, so worker threads only ever read it.
using BuildNote = void (*)(const Dna& dna);
extern BuildNote g_build_note;

struct ModuleState {
  uint32_t begin;      // first neuron index in the global arrays
  uint32_t count;      // slots in use: live + tombstoned. Grows in M4.
  uint32_t capacity;   // n_max from DNA
  uint32_t spikes;     // spikes emitted this tick
  uint32_t dead;       // tombstoned slots inside [begin, begin+count)
  Scalar mean_rate;       // Hz, one-second EMA across the module
  Scalar mean_rate_fast;  // Hz, tens of ms — the divisive-normalisation pool
  // The divisive-normalisation factor in force this tick (DNA v12). Exposed on
  // the state rather than kept private because a module being quietly divided
  // to a third of its drive is invisible in every rate and weight, and it is
  // the first thing to check when normalisation is on and a number moves.
  Scalar norm;

  uint32_t live() const { return count - dead; }
};

// What structural plasticity has done so far. §9 asks the telemetry panel to
// show growth and prune events, and it is right to: a brain that quietly grew
// to its cap and a brain that never grew look identical from every other
// number, and only one of them means learning is broken.
struct StructuralStats {
  uint32_t growth_events;      // times the three §3.4 conditions all held
  uint32_t neurons_grown;
  uint32_t consolidations;     // sleep passes run
  uint32_t synapses_pruned;
  uint32_t neurons_pruned;
  uint32_t replays;            // episodes re-experienced during sleep
  uint64_t last_growth_tick;
  uint64_t last_prune_tick;
};

// Everything the host needs to render a frame, with no core internals leaking.
struct Telemetry {
  uint64_t tick;
  uint32_t total_spikes;
  uint32_t live_neurons;
  uint32_t live_synapses;
  Scalar mean_rate_hz;
  Scalar mean_weight;      // mean |w| over live synapses
  Scalar mean_eligibility; // mean |e|: shows the trace filling and draining
  Scalar last_reward;
};

// DNA v36. How many distinct dynamic-synapse parameter sets one genome may
// have, and the shape of the decay tables each of them owns. Eight pathways is
// more than the shipped body plan has tracts; the table spans
// kStpCoarse * kStpCoarseSteps = 2048 ticks, which is two seconds at the
// default dt and past the point where any recovery constant still matters.
constexpr uint32_t kMaxStpPaths = 8;
constexpr uint32_t kStpCoarse = 32;
constexpr uint32_t kStpCoarseSteps = 64;

// PROBE 25 (ROADMAP "PROBE 25 DRAFT"), experiment-only: one record per episode COMMIT of
// the ear index, slots 0 and 1. d and pen are the kernel's own float values (score =
// d + pen, the winner's rule); d_dbl, x2, p2, xp are recomputed in double from the same
// floats, against the prototypes BEFORE this commit's update. Nothing in the kernel reads it.
struct CtxCommitRec {
  uint64_t event = 0;   // ctx_events_ before this commit
  uint32_t winner = 0;
  float d[2] = {};      // the kernel's |x - p_c|^2
  float pen[2] = {};    // score - d: the conscience term (0 when it was not applied)
  float score[2] = {};  // the kernel's score, exactly as compared
  double dscale = 0.0;  // ctx_dsum_ / ctx_dn_ at the commit (0 = empty)
  double gain = 0.0;    // ctx_conscience_gain_
  double d_dbl[2] = {}; // |x - p_c|^2 in double
  double x2 = 0.0;      // |x|^2
  double p2[2] = {};    // |p_c|^2
  double xp[2] = {};    // x . p_c
};

// PROBE 30 stage A (ROADMAP "PROBE 30 DRAFT"), experiment-only: one record per GATE MOMENT --
// a commit at which the idle slot's no-win run reaches a multiple of the instrument's m. The
// window is the m episode means the other slot won since the previous moment (or since the
// idle slot's last win). Nothing in the kernel reads it; with 2 slots only.
struct CtxGateRec {
  uint64_t event = 0;     // ctx_events_ at this commit (0-based, before the increment)
  uint32_t idle = 0;      // the slot whose run reached k*m
  uint32_t run = 0;       // its run, k*m
  uint32_t n = 0;         // test-half size, m/2
  uint32_t iters = 0;     // power iterations used
  double a = 0.0;         // Geary's ratio on the test half (NaN if its SD is 0)
  double bound = 0.0;     // sqrt(2/pi) + 2 sqrt(1 - 3/pi) / sqrt(n)
  double var_share = 0.0; // fit half: variance along u / total variance
  double x2 = 0.0;        // |x|^2 of the episode committed at this moment
  bool open = false;      // a > bound
  // PROBE 31 (ROADMAP "PROBE 31 DRAFT"), on the same test projections z in commit order:
  double a_blk = 0.0;     // Geary's ratio after removing the means of 8 consecutive blocks
  double a_lin = 0.0;     // Geary's ratio after removing a straight-line trend in order
  double r2 = 0.0;        // share of z's variance the straight line explains
  double eta2 = 0.0;      // share of z's variance the 8 block means explain
};

// PROBE 33 (ROADMAP "PROBE 33 DRAFT"), instrument only: the own-voice hold's dose. Counted on
// awake ticks while the listening switch is on (either mode). "The two reads" are the source-4
// per-tick nearest-prototype reads on rate_ema_ and on the listening copy.
struct CtxListenCounts {
  uint64_t awake = 0;          // awake ticks
  uint64_t self_heard = 0;     // of those, self-heard (glottis open, or within the guard)
  uint64_t differ_self = 0;    // self-heard ticks on which the two reads name different slots
  uint64_t differ_quiet = 0;   // quiet ticks on which they do
  uint64_t bouts = 0;          // voiced bouts (runs of open-glottis awake ticks), at their close
  uint64_t bouts_changed = 0;  // of those, the arm's own read named more than one slot
  uint64_t feedback = 0;       // awake cash-ins carrying caregiver feedback, a context present
  uint64_t feedback_differ = 0;  // of those, the two reads named different slots
};

class Network {
 public:
  // PROBE 30: the gate's arithmetic, on n row-major episode vectors of length dim. Rows 0, 2,
  // 4, ... fit the first principal direction (power iteration from the fit row farthest from
  // the fit mean, at most 500 steps, stop at |v' - v|^2 < 1e-18); rows 1, 3, 5, ... are
  // projected and tested. Returns Geary's ratio; deterministic, no RNG. Host self-checks call it.
  // z_out (PROBE 31, optional): receives the test half's projections, in row order.
  static double ctx_gate_geary(const Scalar* rows, uint32_t n, uint32_t dim, double* bound,
                               double* var_share, uint32_t* iters, uint32_t* n_test,
                               std::vector<double>* z_out = nullptr);
  // PROBE 31: drift measures on the test projections z (length nt, in commit order). Block
  // b(j) = floor(8 j / nt). Returns a_blk (Geary's ratio after removing each block's mean);
  // a_lin, r2, eta2 as in CtxGateRec. NaN where a variance is 0. Deterministic, no RNG.
  static double ctx_gate_drift(const std::vector<double>& z, double* a_lin, double* r2,
                               double* eta2);
  // PROBE 32 (ROADMAP "PROBE 32 DRAFT"): Cheung's (2002) RPCCL rival push on dim-long vectors.
  // With the winner wc and rival wr as they are before anything moves, d_cr = |wc - wr|,
  // d_cx = |wc - x|, p = min(d_cr, d_cx) / d_cr (1 if d_cr = 0); then wr -= lr * p * (x - wr),
  // computed in double and stored as Scalar. Returns p. Deterministic, no RNG.
  static double ctx_rival_push(const Scalar* wc, Scalar* wr, const Scalar* x, uint32_t dim,
                               Scalar lr);
  // Exact arena size this genome needs, so the host can allocate once and
  // know a build cannot fail. Kept adjacent to the allocations in build() —
  // the two must be edited together.
  static size_t required_bytes(const Dna& dna);

  // Sizes and wires the brain from the genome. Returns false only if the
  // arena is smaller than required_bytes().
  bool build(const Dna& dna, Arena& arena, Rng& rng);

  // One simulation timestep: integrate, spike, accumulate eligibility, and
  // deliver spikes into the delay line.
  void step();

  // Cashes the eligibility traces in against a reward. Called by Brain once
  // per plasticity interval; `reward` is the reward *integrated over that
  // interval*, not an instantaneous rate.
  void apply_reward(Scalar reward);
  // DNA v20: the same pass, but each module weights the four channels itself.
  void apply_reward_channels(const Scalar* channels);

  // EXPERIMENT ONLY — an ORACLE, not a mechanism. Restricts the next reward
  // cash-ins to one contiguous range of neurons: node perturbation runs only
  // for those neurons, and a synapse takes the reward term only if its TARGET
  // is one of them. Traces, Hebbian and burst terms are untouched, because
  // those are not what the reward broadcast is.
  //
  // This hands the creature the credit assignment it cannot compute, so it
  // measures an UPPER BOUND — what a perfectly targeted neuromodulator would
  // buy — and never a behaviour the creature could learn on its own. It exists
  // for the same reason the oracle fovea does: to price a mechanism before
  // building one. No genome field reaches it and the shipped creature never
  // sets it, which is why the pinned hash does not move.
  void set_reward_mask(uint32_t lo, uint32_t hi) {
    reward_mask_ = true; rm_lo_ = lo; rm_hi_ = hi;
  }
  void clear_reward_mask() { reward_mask_ = false; }

  // EXPERIMENT ONLY -- an ORACLE WORD WINDOW for the context index, and the one
  // oracle `partprobe` kept without saying so.
  //
  // The index's episode boundary is the LARYNX: `slow_on` is "the vocal module is
  // below its own setpoint", i.e. "I am listening", which is right for a creature
  // that must find its own word windows and is measured -- M1d's listening reflex
  // takes voiced fraction 0.276 -> 0.010 while it hears something. The ear supplies
  // the feature and the larynx supplies the boundary.
  //
  // WHY THIS EXISTS. That boundary is an INTERNAL read of motor rate, so in an arm
  // where the creature learns a word-dependent voice the segmentation itself becomes
  // word-correlated -- and `self_gain = 0`, which refused the own-voice account, cuts
  // only the ACOUSTIC self-path and leaves this one untouched. It is the one
  // candidate for the v53 index gap that differs between the arms and survives that
  // intervention. `partprobe` scored the slow-gated window at 0.980 against 0.643 for
  // the mechanism as built -- with the HOST handing it the windows.
  //
  // So this hands the boundary over and nothing else: same feature, same rule, same
  // latch. It is an upper bound on what perfect segmentation buys, never a behaviour,
  // and it is called per tick by the experiment with the caregiver's own sounding
  // flag. No genome field reaches it.
  void set_ctx_window(bool on) { ctx_window_oracle_ = true; ctx_window_on_ = on; }
  void clear_ctx_window() { ctx_window_oracle_ = false; }

  // WHICH HALF OF THE HALF-CENTRE GROUP IS WINNING, which is the phase of the
  // free-running articulatory gesture. 1 = the UPPER half (a high-F1 posture),
  // 0 = the LOWER half (a low-F1 posture), -1 = the mechanism is off in this module.
  //
  // Position IS the coded value in a readout group (`preferred_i = (i-begin+0.5)/n`),
  // so the two halves of group 2 are a low-F1 and a high-F1 posture and their
  // alternation sweeps the rate-weighted centroid -- F1 moving down and up, which is
  // a gesture rather than a gate being throttled. This exposes which way it is
  // currently pointing so a lesson can be aimed at one phase of it.
  int halfcenter_phase(uint32_t m) const {
    if (m >= module_count_ || hc_gain_[m] <= kZero) return -1;
    return hc_mhi_[m] > hc_mlo_[m] ? 1 : 0;
  }

  // DNA v76. HOW STRONG THE COMPETITION THIS GENOME ACTUALLY RUNS IS, so an experiment
  // can PRINT it instead of assuming it. Returns the weight on the differential term:
  // 1 is v57's kernel exactly, 0 is the tonic with no competition at all, and the
  // genome field is absent from every file written before v76 and defaults to 1 there.
  // A caller that cannot tell 1 from 0 would report a run with no competition in it as
  // if the mechanism had been on, which is what this accessor exists to prevent.
  // Returns 0 when the mechanism is off in this module, which `halfcenter_phase()`
  // reports as -1 and is not the same thing as a zero weight.
  Scalar halfcenter_within(uint32_t m) const {
    if (m >= module_count_ || hc_gain_[m] <= kZero) return kZero;
    return hc_within_[m];
  }

  // EXPERIMENT ONLY -- the ENVELOPE-ONSET word gate, after Nabe, Schwartz & Diard's
  // COSMO-Onset (Front. Syst. Neurosci. 15, 653975): detect a word by a sustained RISE
  // in the acoustic envelope rather than by a level anywhere.
  //
  // WHY NOT THE LARYNX, which is what mode 0 does. Three instrument passes refused every
  // timing repair of it: episode lengths are smooth (a fifth under two ticks, a fifth
  // over 512, no gap) so no minimum length separates words from fragments; the off-gaps
  // are smooth too so no merge threshold reassembles them; and it recovers only 0.68 of
  // the caregiver's word, so it is MISSING a third of what it should see and no logic
  // placed on top can recover what it never saw.
  //
  // AND WHY THIS IS NOT THE EAR TEST THAT WAS ALREADY REFUSED. The kernel records trying
  // a conjunction with the ear and finding it inert because "the ear sits above its own
  // setpoint nearly always". That was a test on the ear's LEVEL. This is its DERIVATIVE,
  // which is a different quantity, and a null on the level says nothing about it.
  //
  // NOTHING HERE IS A GUESSED CONSTANT, which this project requires of a new mechanism:
  //   * the derivative is the crossing of two filters the kernel already maintains --
  //     `mean_rate_fast` (tau 50 ms) against `mean_rate` (tau 1 s). Rising is simply
  //     fast > slow, so the threshold is ZERO rather than tuned.
  //   * the persistence is rate_fast_tau_ms / dt_ms, the fast filter's own time constant
  //     in ticks, because chatter lives at exactly that scale.
  //   * it works on this protocol for a reason that is also not tuned: the slow filter's
  //     1 s time constant is LONGER than the 900 ms word, so the slow mean never catches
  //     up within a word and fast stays above it throughout, while in the 1900 ms silent
  //     tail fast falls below and the episode closes.
  void set_ctx_gate_mode(uint32_t mode) { ctx_gate_mode_ = mode; }

  // INSTRUMENT ONLY. Episode lengths in ticks: a log2 histogram (bucket i is
  // [2^i, 2^(i+1)) ticks) and the running mean. See the members for why.
  const uint32_t* ctx_episode_hist() const { return ctx_ep_hist_; }
  const uint32_t* ctx_gap_hist() const { return ctx_gap_hist_; }
  uint64_t ctx_gap_count() const { return ctx_gap_n_; }
  double ctx_gap_mean_ticks() const {
    return ctx_gap_n_ > 0 ? ctx_gap_sum_ / double(ctx_gap_n_) : 0.0;
  }
  uint64_t ctx_on_ticks() const { return ctx_on_ticks_; }
  uint64_t ctx_episode_count() const { return ctx_ep_n_; }
  double ctx_episode_mean_ticks() const {
    return ctx_ep_n_ > 0 ? ctx_ep_sum_ / double(ctx_ep_n_) : 0.0;
  }

  // THE COMPLEMENT OF set_reward_mask, and the distinction is not cosmetic.
  // set_reward_mask ALLOWS a range and blocks everything else in the whole
  // network -- every module, every group. That is right for "hand the creature
  // perfect credit assignment", and wrong for "confine one lesson to part of one
  // articulator group": masking a slice of F1 there silently blocks the other
  // eight groups too, which cost a 2.4h run whose cost curve came out FLAT at
  // ~0.20 across a 62%->38% change in reachable range, because the width was
  // never the dominant term.
  //
  // This BLOCKS a range and allows everything else, which is what confinement
  // actually means. Experiment-only, no genome field, off by default -- the
  // pinned hash does not move.
  void set_reward_block(uint32_t lo, uint32_t hi) {
    reward_block_ = true; rb_lo_ = lo; rb_hi_ = hi;
  }
  void clear_reward_block() { reward_block_ = false; }

  // EXPERIMENT ORACLE, off by default. Silences the EXPLORATION NOISE on a range
  // of neurons -- they still fire, still project, and are still read, but they no
  // longer inject the perturbation that node perturbation rides on.
  //
  // WHY IT EXISTS. `mask-unaffordable` found that blocking plasticity on a
  // quarter of the F1 group costs 59% of the lesson, and named two reasons:
  // blocked neurons still PERTURB, and they are still READ by the shared
  // centroid. Those imply different fixes and the run could not tell them apart.
  // Blocking plasticity and silencing exploration together isolates the second,
  // because the difference between the two conditions is exactly the first.
  //
  // This is NOT `set_reward_block`'s job and must not be folded into it: one
  // stops a neuron LEARNING, this stops it EXPLORING, and a neuron can do either
  // without the other.
  void set_explore_block(uint32_t lo, uint32_t hi) {
    explore_block_ = true; eb_lo_ = lo; eb_hi_ = hi;
  }
  void clear_explore_block() { explore_block_ = false; }

  // EXPERIMENT ORACLE, off by default (ROADMAP §102). Watches ONE tract, the
  // synapses from module `src` onto module `dst`, in the REWARD-GATED update:
  // it counts the updates applied there and, with `freeze`, skips them. Every
  // other synapse, and every other rule on this one (Hebbian, burst, scaling,
  // sleep), is untouched.
  //
  // WHY IT EXISTS. set_reward_mask and set_reward_block gate on the
  // POSTSYNAPTIC neuron, so they stop everything a neuron learns. §102 asks
  // whether one incoming tract's learning matters, with the tract's drive left
  // in place, and the postsynaptic gates cannot express that.
  //
  // THE COUNTERS ARE THE IDENTIFICATION. A freeze that skipped nothing would
  // be vacuous, and a watched-but-unfrozen tract that applied nothing would
  // mean there was nothing to freeze. G-FREEZE reads both. Watching with
  // freeze=false changes no weight, so the dynamics stay bit-identical to an
  // unwatched creature. Not saved in a snapshot: an experiment-only counter.
  void watch_reward_pair(uint32_t src, uint32_t dst, bool freeze) {
    pair_watch_ = true; pw_src_ = src; pw_dst_ = dst; pair_freeze_ = freeze;
    pw_applied_ = 0; pw_skipped_ = 0;
  }
  void clear_reward_pair() { pair_watch_ = false; pair_freeze_ = false; }
  uint64_t reward_pair_applied() const { return pw_applied_; }
  uint64_t reward_pair_skipped() const { return pw_skipped_; }

  // --- The bias oracle (experiment only, no genome field) -------------------
  //
  // A graded, zero-mean excitability offset across a range of neurons, added to
  // the drive alongside `bias_`. It exists to price ONE architecture before
  // anyone builds it.
  //
  // Fee & Goldberg's account of the songbird has the conditional map learned
  // OUTSIDE the motor population — a basal-ganglia stage receives the timing
  // signal and a collateral of the exploratory signal, and its output BIASES
  // the motor population. This creature cannot host that arrangement yet, but
  // the last step of it is a bias onto `vocal`, and a bias onto `vocal` can be
  // handed over directly. If the positive control dies even then, no upstream
  // architecture can help, because a bias is what all of them deliver.
  //
  // GRADED AND ZERO-MEAN on purpose, which is what makes it the right oracle
  // rather than just another input. The larynx reads each articulator group as
  // a rate-weighted centroid over neuron index, so a ramp across a group MOVES
  // THAT CENTROID while adding no net drive — it cannot saturate intrinsic
  // plasticity the way the v47 context tract did, and it cannot be dismissed as
  // "you made the module louder". It steers the one quantity the readout reads.
  //
  // Slots so that F1 and F2 can be steered at once. `amp` may be negative,
  // which is how a condition picks a direction.
  static constexpr uint32_t kBiasOracleSlots = 4;
  void set_bias_oracle(uint32_t slot, uint32_t lo, uint32_t hi, Scalar amp) {
    if (slot >= kBiasOracleSlots || hi <= lo) return;
    bias_oracle_[slot] = BiasOracle{lo, hi, amp};
    if (slot + 1 > bias_oracle_n_) bias_oracle_n_ = slot + 1;
  }
  void clear_bias_oracle() { bias_oracle_n_ = 0; }
  // What the oracle adds to neuron i. Exposed so an experiment can report the
  // size of what it injected instead of asserting it.
  Scalar bias_oracle_at(uint32_t i) const;

  // DNA v51, for experiments and the panel: which context the creature is in
  // right now, and whether it is in one at all. `areax` reports both, because
  // a table that is never indexed and a table that is indexed and useless are
  // the same flat result from outside.
  uint32_t active_context() const { return active_ctx_; }
  // HOW MANY TIMES THE PROTOTYPES HAVE ACTUALLY BEEN UPDATED. MacQueen's rate is
  // 1/wins, so this is the only thing that says whether a learning-rate floor can
  // bind at all -- a floor of 3e-5 is inert if wins never passes a few thousand.
  // The tau sweep's bracket was derived from wall-clock time without this, and two
  // of its three points turned out never to engage.
  // HOW MANY SLOTS VIGILANCE HAS ACTUALLY COMMITTED. A mechanism that commits every
  // slot immediately is splitting within-word variation, not allocating per word,
  // and that reads as success on separation alone.
  uint32_t ctx_committed() const { return ctx_committed_; }

  // EXPERIMENT ONLY -- pins the context index to one slot, no genome field, off by
  // default, so the pinned hash does not move. It exists to settle one question that
  // four refuted accounts have circled.
  //
  // `credgate` measures the shipped index sitting on slot 1 about 90% of the time
  // and gaining +0.0193, while DNA v61's index sits on slot 0 99.8% of the time and
  // gains +0.0640 with a quarter of the interference. Both are NEARLY CONSTANT, so
  // "a flickering index splits the lesson" is refuted in its stated form. What is
  // left is a 2x2 that no run can answer by inference: pin to slot 0 and to slot 1,
  // each with the prototypes frozen, and the difference between constancy and slot
  // IDENTITY separates cleanly. The bias tables look symmetric in the kernel --
  // drive is bias_[i] + bias_ctx_[i * slots + active], written to the active slot --
  // so if identity matters anyway, something else is not symmetric and this says so
  // before another mechanism is built on a guess.
  void pin_context(uint32_t slot) { ctx_pin_ = int32_t(slot); }
  // AN ORACLE INDEX IS PRESENT BY DEFINITION, and `pin_context` alone is not, which cost a
  // smoke to discover. Both the context bias READ and its WRITE are gated on
  // `ctx_present_`, and the pin overrides only `active_ctx_` -- so pinning a slot while no
  // context SOURCE is running leaves presence false, the write falls through to the shared
  // `bias_`, and the arm silently becomes a copy of the unpinned one. `phaseteach`'s phase
  // arms have no context drive at all and read presence 0.000 on exactly that path.
  //
  // This is a SEPARATE entry point rather than a change to `pin_context`, because the
  // existing pin users (`ctxgain`) run with a real context source whose presence is already
  // true, and quietly altering what their arms mean to fix a different experiment is how a
  // published number stops matching its own log.
  void pin_context_oracle(uint32_t slot) { ctx_pin_ = int32_t(slot); ctx_pin_present_ = true; }
  void clear_context_pin() { ctx_pin_ = -1; ctx_pin_present_ = false; }

  // EXPERIMENT ONLY -- MATCHED RANDOM EXCURSIONS, the control the sparse-switch
  // result needs. No genome field, off by default, pinned hash unmoved.
  //
  // Measured: vigilance's index makes ~4556 excursions to slot 1 averaging ~1.5
  // ticks, totalling 0.2% of ticks, and they are 2.4x MORE frequent during teaching
  // than during the gap with the first at trial 10 of 728. So they are NOT a rare
  // well-timed switch at the lesson boundary -- they are thousands of single-tick
  // flickers. That makes the live hypothesis DROPOUT rather than context: for those
  // ticks the drive reads an empty second table instead of the learned one, and any
  // reward writes there.
  //
  // This reproduces the statistics with no context information at all: start an
  // excursion with probability `p` per tick and hold it `dwell` ticks. If it
  // reproduces the benefit, the mechanism is regularisation and not indexing -- the
  // same demand this project already makes of the oracle, that a coin flip must not
  // reproduce it. Deterministic from the tick counter, so no RNG stream is disturbed
  // and the arm is reproducible.
  void set_context_noise(Scalar p, uint32_t dwell) {
    ctx_noise_p_ = p; ctx_noise_dwell_ = dwell; ctx_noise_left_ = 0;
  }
  void clear_context_noise() {
    ctx_noise_p_ = kZero; ctx_noise_dwell_ = 0; ctx_noise_open_ = true;
  }
  // EXPERIMENT-ONLY WINDOW GATE for the excursions above. The measured profile says
  // vigilance's switches sit in the SILENCE -- 16.9% of them in the word against a
  // 31.3% flat null -- so the control that matters is a coin flip PLACED there rather
  // than spread uniformly. The caller drives this per tick from its own protocol,
  // which avoids assuming the network's tick counter is aligned to a trial boundary;
  // it is not obviously so, and measuring beats assuming. Open by default, so an
  // arm that never calls it behaves exactly as before and the pinned hash cannot move.
  void set_context_noise_window(bool open) { ctx_noise_open_ = open; }

  // EXPERIMENT-ONLY ACTIVITY GATE ON PLASTICITY -- AGMP (Frontiers 2026), priced
  // before any genome field exists, the way credit-oracle priced DNA v41.
  //
  // THE MECHANISM, as the paper states it rather than as I first summarised it: a
  // SLOW leaky accumulator of each neuron's own activity, a[t] = lambda*a[t-1] +
  // phi[t], squashed to a graded gate g = sigmoid(a_normalised) that MULTIPLIES the
  // learning rate per POSTSYNAPTIC neuron. High recent activity -> plastic; quiet ->
  // frozen. It is NOT a fast-vs-slow change detector, which is what I assumed before
  // reading the equation.
  //
  // WHY IT IS WORTH PRICING HERE, and this is a DERIVED prediction rather than a
  // hope. Two measurements in this project say lessons act by SUPPRESSION: an F1
  // lesson with a LOW target silences the UPPER half, one with a HIGH target silences
  // the LOWER half. So after lesson A (f1 320, low) its trace is stored AS QUIESCENCE
  // in the upper half -- and an activity gate freezes precisely what is quiet. A's
  // memory would be self-protecting, with no context slot, no index and no task
  // identity, which is the wall every arm in the sparse-switch line ran into.
  //
  // THE FAILURE MODE IS NAMED IN ADVANCE: lesson B (f1 850, high) must silence the
  // LOWER half, which is still active and therefore still plastic -- but anything B
  // needs to RAISE in the frozen half cannot move. If B stops landing, the gate is
  // buying retention by refusing to learn, which is the `regionband` failure and is
  // refused the same way.
  //
  // tau_ms is the SLOW constant. AGMP wants 50-500x the eligibility trace, and this
  // genome's tau_elig_ms is 2000, so the derived band is 100-1000 s -- NOT a guess.
  // The accumulator is DOUBLE because the EMA form stagnates in float32 at these
  // constants (`+= lr*(x-cur)` stops under eps 1.2e-7), which is the measured wall
  // that refused DNA v60. Off by default; the shipped creature never calls it.
  void set_activity_gate(double tau_ms, Scalar strength);
  void clear_activity_gate() {
    act_gate_lambda_ = 0.0; act_gate_strength_ = kZero; act_slow_.clear();
    act_gate_sum_ = 0.0; act_gate_sq_ = 0.0; act_gate_n_ = 0;
  }
  // What fraction of the gate's range is actually being used, so an arm that is
  // inert can refuse itself instead of being read as a null.
  Scalar act_gate_mean() const;
  // THE MEAN OF g IS 0.5 BY CONSTRUCTION and cannot say whether the gate is
  // selective: z is centred on the module mean, so sigmoid(z) averages to 0.5
  // however wide or narrow its spread. Measured 0.5007/0.5006/0.5006 across a 10x
  // range of tau, which looked like three live arms and was three readings of the
  // same tautology. This returns mean |g - 0.5| instead -- near 0 means every neuron
  // got the same gate and the arm is a blanket learning-rate cut, not a gate.
  // SD of the EFFECTIVE gate -- the multiplier actually applied, 1 - strength*(1-g).
  // Recording the raw sigmoid instead made `strength` invisible by construction.
  Scalar act_gate_spread() const;
  Scalar ctx_wins_total() const {
    Scalar t = kZero;
    for (uint32_t c = 0; c < ctx_slots_; ++c) t += ctx_wins_[c];
    return t;
  }
  // §57. The per-slot win count, which only the TOTAL was exposed for. The
  // conscience's whole state is the IMBALANCE, and a total cannot carry it.
  Scalar ctx_wins(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_wins_[c] : kZero;
  }
  // The conscience's distance SCALE as the kernel computes it -- a lifetime mean
  // with no decay, which is M2's suspect, so it is read and not reconstructed.
  Scalar ctx_cdscale() const { return ctx_dn_ > kZero ? ctx_dsum_ / ctx_dn_ : kZero; }
  // PROBE 8 (exploration, 2026-12-11), READ-ONLY. Slot c's prototype, and the number
  // of its components the kernel compares (the source module's live neuron count;
  // component n pairs with ctx_feat()[ctx_proto_begin() + n]). nullptr when there is
  // no prototype store or c is out of range. Nothing writes through these, so no
  // creature can change and the pinned hash cannot move.
  const Scalar* ctx_proto(uint32_t c) const;
  uint32_t ctx_proto_len() const;
  uint32_t ctx_proto_begin() const;
  // PROBE 8's SELF-CHECK (2026-12-11), READ-ONLY. The episode accumulator and its tick
  // count, exactly as the commit reads them (component n pairs with ctx_proto(c)[n]), so
  // a host can replay the commit's winner and update instead of rebuilding x from the
  // prototype's movement. nullptr / 0 when there is no store.
  const Scalar* ctx_acc() const { return ctx_proto_ != nullptr ? ctx_acc_ : nullptr; }
  Scalar ctx_acc_n() const { return ctx_acc_n_; }
  // §57 instrument, all cumulative; the host differences them across eighths.
  double ctx_margin_sum() const { return ctx_margin_sum_; }
  double ctx_pen_sum() const { return ctx_pen_sum_; }
  double ctx_cd_sum() const { return ctx_cd_sum_; }
  uint64_t ctx_margin_n() const { return ctx_margin_n_; }
  double ctx_proto_step_sum(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_proto_step_sum_[c] : 0.0;
  }
  uint64_t ctx_proto_step_n(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_proto_step_n_[c] : 0;
  }
  uint64_t ctx_uf_lost() const { return ctx_uf_lost_; }
  uint64_t ctx_uf_n() const { return ctx_uf_n_; }
  // §111, the factored cash-in (`consolidate.pad` = 1). Cash-ins that took the
  // factored branch, and how often each of its two clamps bound. A check, not a gate.
  bool ctx_factored() const { return ctx_factored_; }
  // PROBE 10 (`consolidate.pad` = 2): cash-ins that took the shared branch.
  bool ctx_shared() const { return ctx_shared_; }
  uint64_t ctx_shared_n() const { return ctx_shared_n_; }
  uint64_t ctx_fac_n() const { return ctx_fac_n_; }
  uint64_t ctx_fac_clamp_shared() const { return ctx_fac_clamp_shared_; }
  uint64_t ctx_fac_clamp_row() const { return ctx_fac_clamp_row_; }
  // PROBE 11 (`consolidate.pad` = 3), the centred cash-in: cash-ins that took the
  // branch, how often each clamp bound, and the RMS of the per-neuron running mean
  // step over the neurons that have cashed in. Checks, not gates.
  bool ctx_centred() const { return ctx_centred_; }
  uint64_t ctx_cen_n() const { return ctx_cen_n_; }
  uint64_t ctx_cen_clamp_shared() const { return ctx_cen_clamp_shared_; }
  uint64_t ctx_cen_clamp_row() const { return ctx_cen_clamp_row_; }
  double ctx_ubar_rms() const;
  uint32_t ctx_ubar_live() const;  // neurons whose running mean is non-zero
  Scalar ctx_cen_alpha() const { return ctx_cen_alpha_; }
  // Probe 11's S0 only: alpha = 0 freezes the running mean at 0, which makes the
  // centred branch the factored one bit for bit. Never called by a creature.
  void set_ctx_cen_alpha_for_test(Scalar a) { ctx_cen_alpha_ = a; }
  // PROBES 13 and 14 (`consolidate.pad` 4, 5 or 6), the difference leak after the factored
  // write: calls that ran it, its lambda, and the RMS over neurons of the rows'
  // difference. Checks, not gates.
  bool ctx_leak() const { return ctx_leak_; }
  uint64_t ctx_leak_n() const { return ctx_leak_n_; }
  Scalar ctx_leak_lambda() const { return ctx_leak_lambda_; }
  double ctx_row_diff_rms() const;
  // Probe 13's S0 only: lambda = 0 makes the leak branch the factored one bit for
  // bit. Never called by a creature.
  void set_ctx_leak_lambda_for_test(Scalar l) { ctx_leak_lambda_ = l; }
  // PROBE 16 (`consolidate.pad` 7), the evidence-gated split: cash-ins that took the
  // branch, the pooled split-half reliability R and the gain g = 2R+/(1+R+) the
  // routing reads (row share rho = g/2). Checks, not gates.
  bool ctx_eb() const { return ctx_eb_; }
  uint64_t ctx_eb_n() const { return ctx_eb_n_; }
  double ctx_eb_r() const;
  double ctx_eb_g() const;
  Scalar ctx_eb_force() const { return ctx_eb_force_; }
  // PROBE 20, read-only: the per-neuron step sums and counts behind the estimate,
  // laid out [i][half][slot] (null unless pad 7). The host instrument reads them;
  // nothing in the kernel does.
  const double* ctx_eb_sums() const { return ctx_eb_sum_; }
  const uint32_t* ctx_eb_cnts() const { return ctx_eb_cnt_; }
  // Probe 16's S0 only: a value in [0, 1] replaces g in the routing (1 is the
  // factored branch bit for bit, 0 the shared one); the estimator still runs.
  // Negative (the default) reads the estimate. Never called by a creature.
  void set_ctx_eb_force_for_test(Scalar f) { ctx_eb_force_ = f; }
  // PROBE 21, THE CRITICAL PERIOD (ROADMAP, "PROBE 21 DRAFT"). Before tick T no context
  // is present, so every cash-in lands on the shared bias; from T on the index works
  // as configured. 0 (the default) does nothing. Never called by a creature, and not
  // in save_state: an experiment-only switch. The counters are instruments: ticks
  // whose presence the gate held false, and ticks present at or after T.
  void set_ctx_onset_for_test(uint64_t t) { ctx_onset_ = t; }
  uint64_t ctx_onset() const { return ctx_onset_; }
  uint64_t ctx_onset_gated() const { return ctx_onset_gated_; }
  uint64_t ctx_onset_after() const { return ctx_onset_after_; }
  // PROBE 44, THE SLEEPING SLOT (ROADMAP, "PROBE 44 DRAFT"). While on, no context is
  // present: the switch is applied after every source, the pin, the excursions and probe
  // 21's gate, so the bias read and write both fall through to the shared bias. The host
  // sets it before each step from the brain's sleep state. Off (the default) does nothing.
  // Never called by a creature, and not in save_state: an experiment-only switch. The
  // counter is an instrument: steps on which the switch turned a present context absent.
  void set_context_blank_for_test(bool on) { ctx_blank_ = on; }
  bool context_blank() const { return ctx_blank_; }
  uint64_t ctx_blank_n() const { return ctx_blank_n_; }
  // PROBE 22, THE ZERO-SUM ROW (ROADMAP, "PROBE 22 DRAFT"). Under a present index on
  // the plain table (pad 0, ctx_param 0), the shared bias takes the whole step v, the
  // active row +rho*v and every other row -rho*v/(slots - 1), each write with its own
  // clamp. Off (the default) does nothing. Never called by a creature, and not in
  // save_state: an experiment-only switch. At rho 0 the shared write is pad 2's
  // expression and the rows take +-0, so it is the shared control bit for bit.
  void set_ctx_zerosum_for_test(Scalar rho) {
    ctx_zs_ = true;
    ctx_zs_rho_ = rho;
  }
  bool ctx_zerosum() const { return ctx_zs_; }
  Scalar ctx_zs_rho() const { return ctx_zs_rho_; }
  uint64_t ctx_zs_n() const { return ctx_zs_n_; }
  uint64_t ctx_zs_clamp_shared() const { return ctx_zs_clamp_s_; }
  uint64_t ctx_zs_clamp_row() const { return ctx_zs_clamp_r_; }
  // Largest |sum over slots of bias_ctx_| over neurons: 0 while the rows stay zero-sum.
  double ctx_row_sum_max() const;
  // PROBE 24, K-MEANS++ SEEDING (ROADMAP, "PROBE 24 DRAFT"; Arthur & Vassilvitskii 2007,
  // steps 1a-1c). The episode path pools the first N episode means instead of committing
  // them, then seeds slot 0 from a pool member drawn uniformly and each further slot by
  // D^2 weighting; each seeded slot gets 1 win and the distance scale starts empty. From
  // episode N + 1 on the unchanged MacQueen/conscience path runs. The two draws come from
  // a splitmix64 counter seeded from the genome's seed, NOT from rng_: the shared stream
  // is never touched, so the noise is the control's. 0 (the default) does nothing. Never
  // called by a creature, and not in save_state: an experiment-only switch.
  void set_ctx_kpp_for_test(uint32_t n) { ctx_kpp_n_ = n; }
  uint32_t ctx_kpp_n() const { return ctx_kpp_n_; }
  uint32_t ctx_kpp_have() const { return ctx_kpp_have_; }        // episodes pooled so far
  uint32_t ctx_kpp_fired() const { return ctx_kpp_fired_; }      // seedings done (0 or 1)
  uint64_t ctx_kpp_fire_event() const { return ctx_kpp_event_; }  // the episode it fired on
  bool ctx_kpp_nodraw() const { return ctx_kpp_nodraw_; }         // every D^2 was 0
  // Slot c's seed: its position in the pool (-1 = not seeded) and that episode's |x|^2.
  int32_t ctx_kpp_pick(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_kpp_pick_[c] : -1;
  }
  double ctx_kpp_pick_x2(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_kpp_pick_x2_[c] : 0.0;
  }
  // INSTRUMENT, every arm: |x|^2 of the session's first two episode means (pooled or
  // committed). Pure bookkeeping; nothing reads it.
  double ctx_first_x2(uint32_t k) const { return k < 2u ? ctx_first_x2_[k] : 0.0; }
  // PROBE 25 (ROADMAP "PROBE 25 DRAFT"): a read-only trace of every episode commit
  // (CtxCommitRec). Off by default; experiment-only, not in save_state.
  void set_ctx_commit_trace_for_test(bool on) { ctx_ctrace_on_ = on; }
  const std::vector<CtxCommitRec>& ctx_commit_trace() const { return ctx_ctrace_; }
  // PROBE 26 (ROADMAP "PROBE 26 DRAFT"): dead-slot replacement on a usage floor. After an
  // episode commit, a slot other than the winner that has won none of the last m commits
  // takes the episode mean just committed as its prototype, with 1 win. 0 (the default) =
  // off; experiment-only, not in save_state. The per-slot no-win counters run in every
  // session as bookkeeping (not hashed) and change nothing while m is 0.
  void set_ctx_replace_for_test(uint32_t m) { ctx_repl_m_ = m; }
  // DNA v88 (§115, `replacechk` only): whether the genome field set M, and a PLANTED DEFECT
  // for the snapshot check's negative control -- zero the no-win counters, as a resume that
  // did not restore them would. Never called by a creature.
  bool ctx_repl_field() const { return ctx_repl_field_; }
  void clear_ctx_replace_runs_for_test() {
    for (uint32_t c = 0; c < aibaby::kMaxContextSlots; ++c) ctx_repl_run_[c] = 0;
  }
  uint32_t ctx_repl_run(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_repl_run_[c] : 0u;
  }
  uint32_t ctx_repl_m() const { return ctx_repl_m_; }
  uint32_t ctx_repl_n() const { return ctx_repl_n_; }  // replacements done
  // The longest run of consecutive commits the slot went without a win, so far.
  uint32_t ctx_repl_runmax(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_repl_runmax_[c] : 0u;
  }
  uint32_t ctx_repl_slot_n(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_repl_slot_n_[c] : 0u;
  }
  // PROBE 29 (ROADMAP "PROBE 29 DRAFT"), read-only: commits slot c won at the episode commit
  // over the session; a replacement's reset of the win count leaves it alone.
  uint32_t ctx_won_n(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_won_n_[c] : 0u;
  }
  // PROBE 30 stage A, instrument only: m > 0 records a CtxGateRec at every gate moment (see the
  // struct). 0 (the default) = off; experiment-only, not in save_state, not hashed; the window
  // buffer is allocated only while on. Changes nothing the creature reads.
  void set_ctx_gate_record_for_test(uint32_t m) {
    ctx_gate_m_ = m;
    ctx_gate_buf_.clear();
    ctx_gate_len_ = 0;
    ctx_gate_owner_ = 0xFFFFFFFFu;
    ctx_gate_recs_.clear();
  }
  const std::vector<CtxGateRec>& ctx_gate_recs() const { return ctx_gate_recs_; }
  // PROBE 32: the RPCCL push at every episode commit (2 slots only; only once the rival has won
  // at least once). false (the default) = off; experiment-only, not in save_state, not hashed.
  // The counters are instrument only.
  void set_ctx_rival_for_test(bool on) {
    ctx_rival_on_ = on;
    ctx_rival_n_ = 0;
    ctx_rival_full_n_ = 0;
    ctx_rival_psum_ = 0.0;
  }
  uint64_t ctx_rival_n() const { return ctx_rival_n_; }            // pushes made
  uint64_t ctx_rival_full_n() const { return ctx_rival_full_n_; }  // pushes with p = 1
  double ctx_rival_psum() const { return ctx_rival_psum_; }        // sum of p
  // PROBE 33 (ROADMAP "PROBE 33 DRAFT"): the own-voice hold. A LISTENING COPY of rate_ema_,
  // updated by rate_ema_'s own arithmetic but only on ticks that are not SELF-HEARD -- the
  // glottis open, or closed for fewer than G ticks, G being the time the last own sample takes
  // to leave the cochlea's window and frame hold plus one membrane time constant of the read
  // module. So the copy holds only what the creature heard while it was not making sound.
  // Mode 1 (record) keeps the copy and the counters and changes nothing the creature reads;
  // mode 2 points the source-4 per-tick read at the copy (the drive row and the cash-in row
  // follow the read as always; the episode path and the prototypes stay on rate_ema_).
  // PROBE 34 (ROADMAP "PROBE 34 DRAFT"): mode 3 is the complement. The copy is updated ONLY on
  // self-heard ticks, so it holds what the creature heard itself say, and the per-tick read
  // uses it exactly as mode 2 does. Returns
  // false and stays off unless source 4, two slots, ctx_proto_gate 0, ctx_param 0, probe 2's
  // feature off and self_delay_ms 0. 0 (the default) = off. Never called by a creature;
  // experiment-only, not in save_state, not hashed.
  bool set_ctx_listen_for_test(uint32_t mode);
  // Brain, once per tick before step(), while the mode is non-zero: the glottis state that made
  // this tick's sound, and whether the creature is awake.
  void set_ctx_glottis_for_test(bool open, bool awake);
  // The self-checks' vacuity hook: every tick counts as quiet, so the copy runs rate_ema_'s
  // arithmetic on every tick and must equal it bit for bit.
  void set_ctx_listen_force_quiet_for_test(bool on) { ctx_listen_quiet_ = on; }
  // Probe 34's vacuity hook, mode 3's mirror of the one above: every tick counts as self-heard,
  // so mode 3's copy runs rate_ema_'s arithmetic on every tick and must equal it bit for bit.
  void set_ctx_listen_force_self_for_test(bool on) { ctx_listen_self_ = on; }
  // Brain, at every cash-in while the mode is non-zero: does this cash-in carry the caregiver's
  // feedback? Counted only awake and with a context present.
  void ctx_listen_note_cash_in(bool feedback);
  uint32_t ctx_listen_mode() const { return ctx_listen_mode_; }
  uint32_t ctx_listen_guard() const { return ctx_listen_guard_; }
  const CtxListenCounts& ctx_listen_counts() const { return ctx_listen_n_; }
  // Largest |copy - rate_ema_| over the read module's neurons (0 while every tick was quiet).
  double ctx_listen_gap() const;
  uint64_t ctx_repl_first_event() const { return ctx_repl_first_event_; }  // 0-based commit
  double ctx_repl_first_x2() const { return ctx_repl_first_x2_; }          // |x|^2 placed
  double ctx_repl_first_live_p2() const { return ctx_repl_first_live_p2_; }  // winner's |p|^2
  // PROBE 28 (ROADMAP "PROBE 28 DRAFT"): with the switch on, every replacement also zeroes the
  // revived slot's column of bias_ctx_ and bias_bank_ (and of the slow per-slot store, when
  // one is allocated). Off (the default) changes nothing; experiment-only, not in save_state.
  // The masses below are recorded at every replacement in BOTH arms, before any clear, as
  // bookkeeping that nothing in the kernel reads: sum over neurons of |row| + |bank|.
  void set_ctx_replace_clear_for_test(bool on) { ctx_repl_clear_ = on; }
  bool ctx_repl_clear() const { return ctx_repl_clear_; }
  double ctx_repl_mass() const { return ctx_repl_mass_; }              // summed over replacements
  double ctx_repl_first_mass() const { return ctx_repl_first_mass_; }  // the first replacement's
  double ctx_repl_first_live_mass() const { return ctx_repl_first_live_mass_; }  // winner's, then
  uint32_t ctx_repl_first_nz() const { return ctx_repl_first_nz_; }  // neurons non-zero, then
  // DNA v86 (`consolidate.pad` 8), the fixed row share: whether it is on, its share,
  // and the cash-ins that took the branch. Checks, not gates.
  bool ctx_fixed_share() const { return ctx_fs_; }
  Scalar ctx_row_share() const { return ctx_fs_rho_; }
  uint64_t ctx_fs_n() const { return ctx_fs_n_; }
  // PROBE 47, THE ROW STEP (ROADMAP, "PROBE 47 DRAFT"). Under the fixed row share (pad 8)
  // on the per-neuron rows (ctx_param 0), the row's part of each step, rho*v, is multiplied
  // by k. Mode 0 writes it to the active word's row; mode 1 writes it to that word's nine
  // gains through the mode-1 projection (ramp_i / sum ramp^2, clamped at 2 * perturb_max),
  // and the drive and context_bias() read gain * ramp in place of the row. The shared half
  // is the shipped (1 - rho)*v in both. Mode 0 at k = 1 is the shipped branch bit for bit.
  // Returns false and changes nothing unless: the fixed share is on, ctx_param is 0, there
  // are at least two slots, no step has run, mode <= 1, k is finite and > 0, and nothing
  // reads the rows by its own path (any module's ip_bias_gain, meta_commit, the slow context
  // store, the bank in use), since those would not see the gains. Never called by a
  // creature, and not in save_state: an experiment-only switch.
  bool set_ctx_row_step_for_test(uint32_t mode, Scalar k);
  // DNA v89 (§116): whether the genome's `consolidate.row_step` set the row step at birth (the
  // switch above is then refused). And, for `rowstepchk` only, a PLANTED DEFECT for its
  // snapshot check's negative control: the row step dropped, as a resume that rebuilt the
  // creature without the field would leave it. Never called by a creature.
  bool ctx_row_step_field() const { return ctx_rs_field_; }
  void drop_ctx_row_step_for_test() {
    ctx_rs_on_ = false;
    ctx_rs_k_ = Scalar(1);
  }
  bool ctx_row_step_on() const { return ctx_rs_on_; }
  bool ctx_row_gains() const { return ctx_rs_gains_; }
  Scalar ctx_row_step_k() const { return ctx_rs_k_; }
  // The switch's cash-ins (one per neuron write), the shared and row writes it clamped, and
  // in mode 1 the gain writes and those clamped. Instruments, not gates.
  uint64_t ctx_rs_n() const { return ctx_rs_n_; }
  uint64_t ctx_rs_clamp_shared() const { return ctx_rs_clamp_s_; }
  uint64_t ctx_rs_clamp_row() const { return ctx_rs_clamp_r_; }
  uint64_t ctx_rs_gain_n() const { return ctx_rs_gain_n_; }
  uint64_t ctx_rs_clamp_gain() const { return ctx_rs_clamp_g_; }
  // Probe 4, the soft index (`ctx_param` 2 or 3; exploration track, ships off).
  // `ctx_soft_live()` is true on a tick whose drive and cash-in used the
  // responsibilities rather than the active row; `ctx_soft_p(c)` is slot c's
  // responsibility on the last tick that computed one.
  bool ctx_soft() const { return ctx_param_ == 2u || ctx_param_ == 3u; }
  // Probe 5, the per-row perturbation trace (`ctx_param` 4 = per-row cash-in,
  // 5 = the table's cash-in with the traces kept as an instrument; ships off).
  // The mismatch share at a cash-in is the part of the credited neurons' trace
  // energy that accrued under a row other than the one the shipped rule credits:
  // Σ_i Σ_{c≠a} e_ic² / Σ_i Σ_c e_ic². Summed unweighted (one per cash-in with
  // energy) and weighted by |centred reward|. `ctx_trace_dev()` is the largest
  // |Σ_c e_ic − perturb_i| seen at a cash-in: the split must sum to the shipped trace.
  bool ctx_trace_on() const { return ctx_trace_ != nullptr; }
  double ctx_mis_sum() const { return ctx_mis_sum_; }
  double ctx_mis_n() const { return ctx_mis_n_; }
  double ctx_mis_wsum() const { return ctx_mis_wsum_; }
  double ctx_mis_w() const { return ctx_mis_w_; }
  double ctx_trace_dev() const { return ctx_trace_dev_; }
  uint64_t ctx_row_n() const { return ctx_row_n_; }
  bool ctx_soft_live() const { return ctx_soft_live_ && active_ctx_ == ctx_soft_arg_; }
  Scalar ctx_soft_p(uint32_t c) const {
    return c < aibaby::kMaxContextSlots ? ctx_soft_p_[c] : Scalar(0);
  }
  uint64_t ctx_soft_n() const { return ctx_soft_n_; }
  bool context_present() const { return ctx_present_; }
  uint32_t context_slots() const { return ctx_slots_; }
  uint32_t context_source() const { return ctx_source_; }
  // DNA v84. The sources that index off a RATE EMA with DeSieno's conscience,
  // rather than off spikes inside an episode bin. Grouped behind one predicate
  // because the distinction is read at three separate points in `step` and an
  // edit that updated two of the three would pin the index to slice 0 silently
  // -- which the comment at the third site already warns about for source 4
  // alone. Source 5 is source 4's rule pointed at the retina instead of the
  // auditory module: the EMA matters there for a different reason than it does
  // for a word (a word STOPS and the EMA is what survives the silence; an
  // object does not stop, and the EMA is what stops the index flickering with
  // the frame), so the shared path is a convenience and not a claim that the
  // two senses need the same smoothing. See DnaExploration::context_source.
  bool context_source_is_ema() const { return ctx_source_ == 4u || ctx_source_ == 5u; }
  // PROBE 2 (exploration, 2026-12-08): the feature the EMA sources read. `rate_ema_`
  // unless `ctx_feat_tau_ms` (DnaInterneuron::pad) is set, in which case a separate
  // EMA with that time constant, read by the context path ONLY. 0 ships.
  const Scalar* ctx_feat() const { return ctx_feat_ ? ctx_feat_ : rate_ema_; }
  bool ctx_feat_on() const { return ctx_feat_ != nullptr; }
  bool context_latched() const { return ctx_latched_; }
  uint64_t context_events() const { return ctx_events_; }
  // This neuron's bias in context `c`. Exposed so a probe can show the table
  // diverging (or not) rather than infer it from behaviour.
  // The EFFECTIVE bias neuron i carries in context c. Under DNA v54 mode 1 there
  // is no per-neuron table -- there are per-group gains and a ramp -- so this
  // returns `gain * ramp(i)`, which is the quantity the neuron actually gets.
  // Every probe in the tree reads the table through here, so they all keep
  // working across both parameterisations without knowing which is live.
  Scalar context_bias(uint32_t i, uint32_t c) const;
  // DNA v54 mode 1: the gain for articulator group g in context c.
  Scalar context_gain(uint32_t c, uint32_t g) const {
    return (gain_ctx_ && c < ctx_slots_ && g < kVocalGroups)
               ? gain_ctx_[size_t(c) * kVocalGroups + g]
               : kZero;
  }
  // PROBE 47: the per-neuron row itself, whatever the drive reads (context_bias() returns the
  // gains' delivery in the gains arm and mode 1). Read-only.
  Scalar context_row(uint32_t i, uint32_t c) const {
    return (bias_ctx_ && c < ctx_slots_ && i < capacity_) ? bias_ctx_[size_t(i) * ctx_slots_ + c]
                                                          : kZero;
  }
  // PROBE 47: neuron i's articulator group and ramp, as mode 1 reads them (ctx_ramp()).
  bool context_ramp(uint32_t i, uint32_t* group_out, Scalar* ramp_out) const {
    return ctx_ramp(i, group_out, ramp_out);
  }
  uint32_t ctx_param() const { return ctx_param_; }

  // ANDALMAN & FEE, as an oracle before it is a mechanism. The songbird does not
  // hold its AFP bias; it banks it into the motor pathway within a day and starts
  // the next day's bias from zero. `boundprobe` is why that matters here: the
  // learned bias equilibrates on node perturbation's variance floor, so a store
  // is bounded but a RATE is not -- n bouts can hold n times what one bout can.
  //
  // This moves `frac` of the live context table into a bank that keeps being
  // delivered, and takes the same amount out of the live table. The bank is
  // NOT a second learning site: nothing writes to it but this call.
  //
  // It is an oracle rather than the real thing, and the difference is stated so
  // nobody mistakes one for the other: the real mechanism has to consolidate
  // into the larynx's afferent WEIGHTS during a sleep bout, where the context
  // dependence comes from the presynaptic pattern. This asks the prior question
  // -- whether the accumulation works at all -- before that is built. If the
  // live table does not regrow after being emptied, the weight version cannot
  // help either, and it is refused for a session instead of a fortnight.
  void consolidate_context_bias(Scalar frac);
  // What the bank holds for neuron i in context c. Zero until the first call.
  Scalar banked_bias(uint32_t i, uint32_t c) const {
    return (bias_bank_ && c < ctx_slots_) ? bias_bank_[size_t(i) * ctx_slots_ + c] : kZero;
  }

 private:
  // DNA v54. The centred position of neuron i inside its articulator group.
  bool ctx_ramp(uint32_t i, uint32_t* group_out, Scalar* ramp_out) const;
  void apply_reward_impl(const Scalar* per_module, bool any);
  void capture_ffi_weights();

 public:

  // Intrinsic plasticity and synaptic scaling. Called on the homeostasis
  // interval. Without this the network saturates or falls silent (§3.1).
  //
  // `asleep` is how §3.6 gets a say in §3.1: each module carries a wake and a
  // sleep multiplier for *each* of the two mechanisms — ip_*_scale and
  // syn_*_scale — and this picks the pair that applies. Every module at 1.0 is
  // the unscaled rule.
  void homeostasis(bool asleep);

  // --- M4: structural plasticity ---

  // Myelination (§3.5). Reads each edge's traffic counter and moves its axonal
  // delay toward the floor; the matching per-edge learning rate is applied
  // inside apply_reward(), where it belongs. Called on the homeostasis
  // interval — the effect accumulates over minutes, so nothing needs it faster,
  // and it is a full pass over the synapse pool.
  void myelinate();

  // Is this module saturated in the sense §3.4 means — firing high *and* out of
  // weight headroom? Exposed because the growth decision is split across two
  // layers: Brain owns the plateau detector (it owns the critic), Network owns
  // saturation and the budget cap.
  bool saturated(uint32_t module) const;

  // Mean |w| over the incoming synapses of a module's live neurons — the
  // "weights near bounds" half of that test. Exposed separately so an
  // experiment can report how far a module sits from the bar, rather than only
  // whether it crossed it: a growth trigger that never fires and one that
  // nearly fires are very different states of the same creature.
  Scalar mean_in_weight(uint32_t module) const;

  // What fraction of a module's incoming synapses sit at or above
  // `frac` of the weight ceiling.
  //
  // This exists because the mean cannot answer the question §3.4 is asking.
  // Synaptic scaling holds each neuron's *total* input weight inside a band,
  // so the mean is pinned by homeostasis no matter how much the module has
  // learned — it is a number about the regulator, not about the module. What
  // learning does under that constraint is redistribute: some edges are driven
  // to the ceiling and others toward zero. The count at the ceiling is
  // therefore the honest reading of "this module has run out of ways to tell
  // its inputs apart", and it is free to move while the mean is not.
  Scalar in_weight_fill(uint32_t module, Scalar frac) const;

  // Does §3.4's third condition hold: is there room under the DNA budget cap?
  bool below_cap(uint32_t module) const;

  // May this module grow at all? False for every transducer module, and the
  // reason is not a policy choice — see the note in the .cpp. Growth is only
  // ever attempted where it is meaningful.
  bool growable(uint32_t module) const;

  // Insert up to `k` neurons at the spatial centroid of the module's
  // highest-error region and wire them to their local neighbours (§3.4).
  // Returns how many were actually inserted, which is less than `k` when the
  // budget cap intervenes.
  uint32_t grow(uint32_t module, uint32_t k);

  // One sleep consolidation pass (§3.6): synaptic downscaling, then pruning of
  // synapses that are both weak and idle, then of neurons left with nothing
  // connected to them. Never call this awake — it rebuilds the reverse index,
  // and §3.4 is explicit that structural surgery happens in the safe window.
  void consolidate();

  const StructuralStats& structural() const { return structural_; }

  // DNA v38. How many synapses the last prune pass removed for losing to their
  // neighbours rather than for being weak and idle. Separate from
  // structural_.synapses_pruned because the two answer different questions: a
  // pass that removed 40 synapses tells you nothing about whether competition
  // is what removed them, and a mechanism that ships off must be visibly off.
  uint32_t competed_out() const { return competed_out_; }

  // Replay is the Brain's business — it owns the episodes and the encoders —
  // but the count belongs beside the other structural events, because it is
  // the third of the three things §3.6 says sleep does and the panel shows
  // them together.
  void note_replay() { ++structural_.replays; }
  // DNA v55. The exploration that was live at a moment, and putting it back.
  // `capture_perturbation` copies it out; `restore_perturbation` copies it in,
  // so a replayed episode is credited with the exploration it actually earned
  // its reward for rather than with whatever noise is present during sleep.
  uint32_t perturbation_size() const { return capacity_; }
  void capture_perturbation(Scalar* out) const {
    if (!perturb_ || !out) return;
    for (uint32_t i = 0; i < capacity_; ++i) out[i] = perturb_[i];
  }
  void restore_perturbation(const Scalar* in) {
    if (!perturb_ || !in) return;
    for (uint32_t i = 0; i < capacity_; ++i) perturb_[i] = in[i];
  }

  // Per-edge learning rate after myelination, as a fraction of eta, averaged
  // over live synapses. One number for "how consolidated is this brain" — 1.0
  // at birth, falling toward eta_floor_frac as pathways establish themselves.
  // Cached: refreshed by myelinate(), not recomputed per call.
  Scalar mean_plasticity() const;

  // Inject current into a neuron before the next step. This is how the
  // sensory encoders drive the brain.
  void inject(uint32_t neuron, Scalar current);

  // DNA v49. Add a categorical policy gradient to the eligibility of every
  // synapse terminating on `module`, sliced into `units` equal parts, with
  // `pg[u]` the REINFORCE term for slice u. Gated by the PRESYNAPTIC trace, so
  // credit lands only on synapses whose source was firing -- which is what
  // makes the rule able to write a different thing for a different input, and
  // is the property a per-neuron bias can never have.
  //
  // It rides `syn_elig_` and therefore the existing reward cash-in, so the
  // caregiver's delay is bridged by machinery that already works rather than by
  // a second trace.
  void accumulate_policy_gradient(uint32_t module, const Scalar* pg, uint32_t units,
                                  Scalar rate);

  // Scale a module's spontaneous drive (DnaExploration). 1.0 is the genome's
  // noise_amp unchanged; the Brain moves it as performance changes. Multiplying
  // the amplitude does not change how many random numbers a tick draws, so at
  // 1.0 everywhere the creature is bit-identical to one built before this
  // existed — which is what makes any sweep over it readable.
  void set_exploration(uint32_t module, Scalar mult) {
    if (module < kMaxModules) explore_mult_[module] = mult;
  }
  Scalar exploration(uint32_t module) const {
    return module < kMaxModules ? explore_mult_[module] : kOne;
  }

  // DNA v39. Mean |eligibility| over the synapses TERMINATING on one module.
  // By target and not by source because that is the side v39's time constant is
  // read on, and a probe measuring the mechanism has to slice it the same way
  // the mechanism does.
  // DNA v38. One neuron's mean afferent weight, for `pruneprobe`. The
  // per-module mean_in_weight() above cannot answer a question about
  // selection: pruning is a comparison *within* one target's inputs, and a
  // module-wide mean averages over every such comparison at once.
  Scalar mean_in_weight_of(uint32_t neuron) const;

  // DNA v40. Mean |apical residual| over a module's live neurons — the error
  // the microcircuit is supposed to drive toward zero — and the mean pooling
  // weight that is supposed to move to do it. `errprobe` reads both, because a
  // residual that falls while the weight has not moved is the input going
  // quiet rather than the circuit learning.
  Scalar mean_apical(uint32_t module) const;
  Scalar mean_ffi_weight(uint32_t module) const;

  Scalar mean_eligibility(uint32_t module) const;

  Telemetry telemetry() const;

  // FNV-1a over live neuron and synapse state. The G1 lever: two runs of the
  // same genome and the same inputs must agree here on every tick.
  uint64_t state_hash() const;

  // --- Snapshot seam (§8) ---
  //
  // Only what a tick can change and the arena does not already hold: every
  // array here is arena memory, which the snapshot copies wholesale, and every
  // remaining field is derived from the genome and comes back with build().
  // Keep this pair next to the fields it walks — a field added above and not
  // added here is a creature that resumes almost right.
  //
  // The pair is not versioned itself: the number of bytes it writes is the
  // snapshot's layout fingerprint, so changing what goes in here invalidates
  // old files loudly instead of silently.
  void save_state(SnapshotWriter& w) const;
  void load_state(SnapshotReader& r);

  uint64_t tick() const { return tick_; }
  uint32_t module_count() const { return module_count_; }
  const ModuleState& module(uint32_t i) const { return modules_[i]; }
  const DnaModule& module_dna(uint32_t i) const { return dna_.module(i); }

  // Spikes emitted during the most recent step, as global neuron indices.
  const uint32_t* spikes() const { return spike_list_; }
  uint32_t spike_count() const { return spike_count_; }

  // Sampled membrane potential, for the telemetry trace.
  // DNA v36. Does this genome have a dynamic synapse anywhere, and what is one
  // pathway currently delivering?
  //
  // `stp_gain` is the mean of the release factor u*R/U over the live synapses
  // of one (source, target) pair, so 1.0 is "delivering the genome's weight"
  // and 0.3 is "delivering three tenths of it". It is read as of each synapse's
  // most recent transmission, which is the only moment the quantity exists —
  // a synapse that has not fired for a second holds the value it last
  // delivered with, and a sampler has to be reading during traffic for the
  // number to mean anything.
  //
  // Exposed for the same reason ModuleState::norm is: a tract quietly
  // delivering a third of its weight is invisible in every rate, every weight
  // and every hash, and it is the first thing to check when this is on and a
  // number moves.
  // DNA v37. The burst code, for `burstprobe`. `burst_rate` is the neuron's
  // fast running rate of burst spikes and `burst_base` the slow baseline the
  // learning signal is a deviation from — their difference IS the third factor
  // burst-dependent plasticity substitutes for the global reward scalar, so a
  // probe that cannot see both cannot tell a silent mechanism from a balanced
  // one.
  bool burst_active() const { return any_burst_; }
  Scalar burst_rate(uint32_t neuron) const {
    return any_burst_ ? burst_rate_[neuron] : Scalar(0);
  }
  Scalar burst_base(uint32_t neuron) const {
    return any_burst_ ? burst_base_[neuron] : Scalar(0);
  }

  bool stp_active() const { return any_stp_; }
  Scalar stp_gain(uint32_t src, uint32_t dst) const;

  Scalar membrane(uint32_t neuron) const { return v_[neuron]; }
  Scalar threshold(uint32_t neuron) const { return threshold_[neuron]; }
  // Node perturbation's learned excitability. Exposed for DNA v51's probe,
  // which has to read the shared bias and the per-context tables against each
  // other to say whether the split did anything.
  Scalar bias(uint32_t neuron) const { return bias_[neuron]; }
  // DNA v72. The learned leak offset, and how often the channel is against its own
  // ceiling. `ipctx` measured IP on the larynx pinning 25-83% of neurons at
  // `threshold_max`, so an experiment on this mechanism has to be able to read the
  // saturation before it reads the effect — a mechanism at its ceiling is not a
  // mechanism that worked.
  Scalar leak_log(uint32_t neuron) const { return leak_log_[neuron]; }
  Scalar leak_alpha(uint32_t neuron) const { return leak_alpha_[neuron]; }
  double leak_pinned_fraction() const {
    return leak_counted_ ? double(leak_pinned_) / double(leak_counted_) : 0.0;
  }

  // DNA v25. Is this neuron's apical tuft in a plateau right now? Exposed
  // because the question the compartment was built to answer is measurable
  // only from here: a plateau is not a spike, so it appears in no rate, no
  // weight and no hash, and a tuft that never fires and a tuft that fires
  // constantly look identical from outside.
  //
  // Read after step(), which has already advanced tick_, so this answers for
  // the tick about to be simulated rather than the one just finished. The
  // difference is the final tick of each plateau, about 2% of a 50 ms one, and
  // it falls on every neuron equally — it cannot manufacture a difference
  // between conditions, only shorten every plateau by the same tick.
  bool in_plateau(uint32_t neuron) const {
    return any_apical_ && tick_ < plateau_until_[neuron];
  }
  Scalar apical_membrane(uint32_t neuron) const {
    return any_apical_ ? v_apical_[neuron] : Scalar(0);
  }

  // DNA v29. What fraction of the potentiation events offered to the gate got
  // through it, since birth. This is the whole did-it-run guard for plateau
  // gating: 0.0 is a gate that never opens and 1.0 is a gate that is never
  // shut, and both are inert while producing the same null as a gate that runs
  // and does not help — the lesson of DNA v11's synaptic scaling, which was
  // tuned for a week before a direct measurement showed it never executed.
  bool plateau_gated() const { return any_plateau_gate_; }
  double plateau_pass_rate() const {
    return plateau_events_ ? double(plateau_hits_) / double(plateau_events_) : 0.0;
  }
  uint64_t plateau_gate_events() const { return plateau_events_; }

  // DNA v26. This module's gamma phase for the tick just simulated, in turns
  // [0,1). Exposed for the same reason `in_plateau` is: an oscillation that
  // fails to entrain and an oscillation that entrains and does not help
  // produce the same null everywhere else, and only a phase readout separates
  // them. Subtracts one tick because step() has already advanced tick_.
  Scalar gamma_phase(uint32_t module) const {
    if (!any_osc_ || module >= module_count_) return Scalar(0);
    const uint64_t t = tick_ ? tick_ - 1 : 0;
    const uint32_t ph = uint32_t(t * osc_gamma_inc_[module]);
    return Scalar(double(ph) / 4294967296.0);
  }
  bool oscillating() const { return any_osc_; }

  // Where a neuron sits in its module's volume (§3.2). Read-only, and exposed
  // because a structured projection makes position *meaningful* rather than
  // merely a wiring input: a V1 neuron's coordinates are its receptive field,
  // so checking that the cortex is tuned the way its map says it should be
  // means comparing a measured preference against a position. See `v1probe`.
  void position(uint32_t neuron, Scalar& x, Scalar& y, Scalar& z) const {
    x = pos_x_[neuron];
    y = pos_y_[neuron];
    z = pos_z_[neuron];
  }

  // How many synapses terminate on this neuron. A receptive field that wired
  // nothing is the one failure mode of a structured projection that every
  // firing rate in the system would hide.
  uint32_t in_degree(uint32_t neuron) const { return in_count_[neuron]; }

  // What a neuron listens to: the source and weight of its k-th afferent.
  //
  // Reading the structure directly is the only way to tell a map that was
  // wired wrong apart from a map that was wired right and is not showing up in
  // the spikes — and those two have identical symptoms in every rate, every
  // classifier and every downstream milestone in this project.
  void in_synapse(uint32_t neuron, uint32_t k, uint32_t& source, Scalar& weight) const {
    const uint32_t syn = syn_in_[syn_base_[neuron] + k];
    source = syn_source_[syn];
    weight = syn_weight_[syn];
  }

  // DNA v50. The share of inhibitory afferents onto this module that are
  // sitting at their own weight ceiling.
  //
  // This exists because IP's failure mode is now a measured thing rather than a
  // worry: `ipctx` found the larynx's threshold climbing into its clamp instead
  // of settling, with a quarter to five-sixths of the module pinned. Inhibitory
  // weight is also a bounded budget, so inhibitory plasticity can fail in
  // exactly the same shape — and a mechanism that saturates and one that has
  // nothing to do both read as "no threshold movement". Without this column an
  // ISP arm could not tell those apart, which is the whole reason the IP story
  // needed a second run to get right.
  Scalar isp_saturation(uint32_t module) const;

  // What synaptic scaling is aiming this neuron's afferent set at — the birth
  // total, lowered by sleep downscaling. Exposed because "scaling erased the
  // weights" and "scaling never fired" produce the same flat sweep, and the
  // dead band is wide enough (a factor of `scaling_band`) that the second is a
  // live possibility. Comparing sum|w| against this says which happened.
  Scalar scaling_setpoint(uint32_t neuron) const { return w_in_target_[neuron]; }

  // Two firing-rate estimates, deliberately on different timescales.
  //
  // `rate` is a one-second average: that is the right window for homeostasis,
  // which must not chase a burst, and for telemetry.
  //
  // `rate_fast` is tens of milliseconds: that is the right window for reading
  // a motor population, which has to articulate at 100 Hz. Reading the motor
  // groups through the slow estimate would low-pass the creature's entire
  // output down to about 1 Hz — the vocal tract could not form a syllable, and
  // reward would have nothing fast enough to shape.
  // Their DIFFERENCE is "this neuron firing unusually for itself right now",
  // and `eligprobe`'s rate-deviation arm reads it. Worth knowing that it costs
  // nothing: `covar` -- the one learning rule here that read no eligibility --
  // failed because it centred each neuron on its MODULE's mean and so
  // multiplied two static wiring offsets, and the fix was named as per-neuron
  // centring and deferred for needing "a new per-neuron array". These are that
  // array, they already existed, and they were already exposed.
  Scalar rate(uint32_t neuron) const { return rate_ema_[neuron]; }
  Scalar rate_fast(uint32_t neuron) const { return rate_fast_[neuron]; }
  // DNA v82. The post-stimulus rebound a module had added to its drive on the last tick,
  // in the same rate units as the drive itself -- so `sd(rebound)` is an amplitude where
  // the outcome is a timing, which is what a dosimeter has to be.
  Scalar rebound_term(uint32_t module) const {
    return module < kMaxModules ? rebound_last_[module] : Scalar(0);
  }

  uint32_t total_capacity() const { return capacity_; }
  uint32_t live_neurons() const;
  uint32_t live_synapses() const;

  // Reports how many synapses the wiring rules had to discard because a
  // neuron's max_out_degree was full — either as a source (forward) or as a
  // target (the reverse index reuses the same slicing). Non-zero means the
  // genome is over-subscribed and the built brain is not the brain the DNA
  // describes; a dropped reverse entry is worse than a lost synapse, because
  // that synapse would then depress but never potentiate.
  uint32_t dropped_synapses() const { return dropped_synapses_; }
  uint32_t dropped_reverse() const { return dropped_reverse_; }

  // Which module ran out of slots. A total alone sends you reading the genome
  // for whichever projection you changed last, and that is the wrong place
  // twice over: the cap that overflows belongs to the *source* module of some
  // projection you did not touch, and it overflows in some developmental seeds
  // and not others. Counted per module so the banner can name it.
  uint32_t dropped_synapses(uint32_t module) const {
    return module < kMaxModules ? dropped_by_module_[module] : 0;
  }
  uint32_t dropped_reverse(uint32_t module) const {
    return module < kMaxModules ? dropped_reverse_by_module_[module] : 0;
  }

  // --- One tract, opened up (2026-08-14) ------------------------------------
  //
  // Everything above reports a module or the whole brain. This reports the
  // synapses running from one module to another, which is the grain the G3
  // question is actually asked at: `central->vocal` has been the prime suspect
  // for months and nothing outside the kernel has ever been able to see it.
  //
  // The order is stable — presynaptic neuron ascending, then slot ascending —
  // so two calls at different times index the same synapses, which is what
  // makes it meaningful to compare eligibility vectors across conditions. Pass
  // `out = nullptr` to count first, then size a buffer and call again.
  uint32_t tract_synapses(uint32_t src_module, uint32_t dst_module, uint32_t* out,
                          uint32_t max) const;
  // Read-only telemetry. `driftprobe` needs the standing excitability itself,
  // because the question it asks — does an untaught neuron's bias DRIFT or
  // DIFFUSE — is about the vector, not about any summary of it.
  Scalar bias_of(uint32_t i) const { return bias_[i]; }

  // DNA v41 telemetry: this neuron's own estimate of how much of what it is
  // being told is signal. `metaprobe` reads it; nothing in the kernel does.
  Scalar meta_snr(uint32_t i) const {
    if (!meta_m2_ || meta_m2_[i] <= Scalar(1e-20)) return kZero;
    return (meta_m1_[i] * meta_m1_[i]) / meta_m2_[i];
  }

  Scalar synapse_eligibility(uint32_t syn) const { return syn_elig_[syn]; }
  Scalar synapse_weight(uint32_t syn) const { return syn_weight_[syn]; }
  // Which neuron drives this synapse. Needed to ask whether a synapse's trace
  // inherits the conditionality of the cell behind it, which is the difference
  // between "the tract is too thin" and "the source code is too sparse".
  uint32_t synapse_source(uint32_t syn) const { return syn_source_[syn]; }
  uint32_t synapse_target(uint32_t syn) const { return syn_target_[syn]; }
  // What reward actually multiplies under DNA v16: the trace minus this
  // synapse's own slow mean. Equal to the raw trace when the baseline is off.
  // Exposed because `eligprobe` was measuring `syn_elig_` and therefore could
  // not see the baseline at all — the sweep over it came back flat by
  // construction, which is a check that cannot fail.
  Scalar synapse_credit(uint32_t syn) const {
    return elig_mean_alpha_ > kZero ? syn_elig_[syn] - syn_elig_mean_[syn] : syn_elig_[syn];
  }
  // DNA v36's two state variables, PER SYNAPSE. `stp_gain` already averages
  // `u * R / U` over a module pair, which is the right summary for telemetry
  // and the wrong one for §70: localising where the conjunction dies needs the
  // PATTERN across synapses, because that is the only thing that can carry
  // which word was heard.
  //
  // THREE THINGS A CALLER MUST KNOW, each of which otherwise yields a
  // plausible wrong number rather than an obvious one.
  //
  //   1. Both hold the value as of this synapse's MOST RECENT TRANSMISSION, not
  //      a continuously decayed state. Read at an arbitrary tick they are stale
  //      by an unknown interval. Read immediately after `step()` on a tick where
  //      `synapse_source` SPIKED, they are exactly the pair the kernel just
  //      delivered with.
  //   2. The delivered amount is `synapse_weight * u * R / U` — the release is
  //      normalised by the genome's U so that a rested synapse delivers the
  //      nominal weight. A caller reconstructing the drive must divide by the U
  //      it put in the genome; the kernel's own `stp_inv_u_` is not exposed and
  //      does not need to be.
  //   3. The arrays exist only when some projection asks for the mechanism, so
  //      BOTH RETURN 0 WHEN `stp_active()` IS FALSE. On a genome with STP off
  //      that is not a depleted synapse, it is the absence of one, and the two
  //      readings are distinguished by `stp_active()` and never by the value.
  //      With STP on, a stored `u` of exactly 0 means this synapse has never
  //      transmitted — every release leaves u at U or above — so it is rested
  //      rather than empty, which is the opposite reading.
  Scalar synapse_resource(uint32_t syn) const {
    return any_stp_ ? syn_res_[syn] : Scalar(0);
  }
  Scalar synapse_release(uint32_t syn) const {
    return any_stp_ ? syn_use_[syn] : Scalar(0);
  }

 private:
  void wire_intra_module(uint32_t m, Rng& rng);
  void wire_projection(const DnaProjection& p, Rng& rng);
  // ProjectionKind::kGabor — a retinotopic receptive field rather than a
  // random draw over pairs. See the long note at the definition.
  void wire_projection_gabor(const DnaProjection& p, Rng& rng);
  // ProjectionKind::kCurvature — tangency to a common circle, over the oriented
  // cells a kGabor projection built. See the note at the definition.
  void wire_projection_curvature(const DnaProjection& p, Rng& rng);
  // DNA v43. Place-to-place: source position picks destination position.
  void wire_projection_topographic(const DnaProjection& p, Rng& rng);
  bool add_synapse(uint32_t src, uint32_t dst, Scalar weight, uint16_t delay);
  void build_reverse_index();
  void rebuild_reverse_index();
  void capture_scaling_setpoints();
  uint16_t delay_ticks(Scalar ms) const;
  void accumulate_eligibility();
  // DNA v14: may this projection recruit this presynaptic neuron?
  bool source_allowed(const DnaProjection& p, uint32_t src_neuron) const;

  Scalar weight_ceiling(uint32_t src) const;

  // M4 internals.
  Scalar myelination(uint32_t syn) const;
  Scalar pressure(uint32_t neuron) const;
  bool connect_grown(uint32_t src, uint32_t dst, Scalar weight, Scalar distance);
  uint32_t claim_slot(uint32_t module);
  void init_neuron(uint32_t i, uint32_t m, Scalar x, Scalar y, Scalar z);
  uint32_t prune_synapses();
  uint32_t prune_neurons();

  Dna dna_;

  // --- Neuron state (indexed 0..capacity_) ---
  Scalar* v_ = nullptr;
  Scalar* v_rest_ = nullptr;
  Scalar* threshold_ = nullptr;   // per-neuron: intrinsic plasticity adapts it
  Scalar* target_rate_ = nullptr;
  Scalar* leak_alpha_ = nullptr;  // dt / tau, precomputed
  Scalar* noise_amp_ = nullptr;
  Scalar* rate_ema_ = nullptr;
  Scalar* rate_fast_ = nullptr;
  // PROBE 2: the context-only feature EMA and its rate. Allocated only when on, so
  // every other genome's arena is byte-for-byte what it was.
  Scalar* ctx_feat_ = nullptr;
  Scalar ctx_feat_alpha_ = Scalar(0);
  // DNA v56. The spike-triggered adaptation current — the missing slow variable.
  // Arena-allocated like every other neuron array, so it travels with a snapshot.
  Scalar* adapt_ = nullptr;
  Scalar* pos_x_ = nullptr;
  Scalar* pos_y_ = nullptr;
  Scalar* pos_z_ = nullptr;
  // Node perturbation (DnaExploration). `perturb_` is a decaying trace of the
  // random numbers this neuron was actually given; `bias_` is the standing
  // excitability those perturbations have earned it. Both are arena arrays, so
  // both travel with a snapshot.
  Scalar* perturb_ = nullptr;
  Scalar* bias_ = nullptr;
  // DNA v72. Node perturbation on the LEAK. `leak_alpha0_` is the birth value the
  // other two are applied to, kept because the learned offset is recomputed from
  // it every interval rather than nudged — so reverting costs nothing and a long
  // life cannot accumulate float drift in the parameter itself.
  Scalar* leak_alpha0_ = nullptr;  // dt / tau as the genome (and v71 spread) set it
  Scalar* leak_log_ = nullptr;     // learned log-offset, ZERO at birth like bias_
  Scalar* leak_jit_ = nullptr;     // this interval's jitter, redrawn at each cash-in
  Scalar* trace_pre_ = nullptr;   // presynaptic STDP trace
  Scalar* trace_post_ = nullptr;  // postsynaptic STDP trace
  Scalar* w_in_target_ = nullptr; // scaling setpoint; sleep downscaling lowers it
  // What this neuron's *structure* entitles it to: the birth total, plus what
  // growth added and minus what pruning removed, and nothing else. It is the
  // reference the sleep downscale is not allowed to erode past — see
  // DnaConsolidate::downscale_floor.
  Scalar* w_in_struct_ = nullptr;
  uint32_t* refrac_until_ = nullptr;
  uint32_t* last_spike_ = nullptr;
  // DNA v36. The tick this neuron spiked on *before* the one it is spiking on
  // now. Dynamic synapses need the interval since the last release, and by the
  // time the delivery loop runs, `last_spike_` has already been advanced to
  // this tick by the integrate loop. Per neuron rather than per synapse
  // because every synapse of a source transmits on every spike of that source,
  // so a per-synapse copy would hold the identical number at ten times the
  // cost. Allocated only when a genome asks for the mechanism.
  uint32_t* prev_spike_ = nullptr;
  // DNA v37. Burst-dependent plasticity's two per-neuron traces: a fast rate of
  // burst spikes on the motor readout's 50 ms constant, and the slow baseline
  // it is read as a deviation from. Allocated only when a module asks for a
  // burst code.
  Scalar* burst_rate_ = nullptr;
  Scalar* burst_base_ = nullptr;
  uint32_t* syn_base_ = nullptr;
  uint16_t* syn_count_ = nullptr;
  uint16_t* syn_cap_ = nullptr;
  uint16_t* in_count_ = nullptr;
  uint16_t* refrac_ticks_ = nullptr;
  // DNA v41. Two running moments of each neuron's own bias updates; their
  // ratio is a local estimate of how much of what it is being told is signal.
  Scalar* meta_m1_ = nullptr;
  Scalar* meta_m2_ = nullptr;
  Scalar meta_alpha_ = kZero;   // 0 means the mechanism is off entirely
  Scalar meta_floor_ = kOne;
  Scalar meta_ref_ = kOne;
  Scalar meta_commit_ = kZero;  // DNA v41's second gate; see DnaExploration
  Scalar* meta_slow_ = nullptr; // DNA v41's third: Benna-Fusi's slow store
  Scalar meta_flow_ = kZero;
  Scalar meta_ratio_ = kZero;

  bool reward_mask_ = false;   // see set_reward_mask: experiment oracle, off by default
  bool reward_block_ = false;  // see set_reward_block: the complement, also off by default
  bool explore_block_ = false; // see set_explore_block: silences exploration, off by default
  uint32_t eb_lo_ = 0, eb_hi_ = 0;
  uint32_t rb_lo_ = 0, rb_hi_ = 0;
  uint32_t rm_lo_ = 0, rm_hi_ = 0;
  bool pair_watch_ = false;    // see watch_reward_pair: off by default
  bool pair_freeze_ = false;
  uint32_t pw_src_ = 0, pw_dst_ = 0;
  uint64_t pw_applied_ = 0, pw_skipped_ = 0;
  // see set_bias_oracle. `bias_oracle_n_ == 0` is the shipped creature and the
  // tick loop skips the whole thing, so this costs one compare per neuron and
  // leaves the determinism hash where it was.
  struct BiasOracle { uint32_t lo = 0, hi = 0; Scalar amp = kZero; };
  BiasOracle bias_oracle_[kBiasOracleSlots] = {};
  uint32_t bias_oracle_n_ = 0;
  uint8_t* module_of_ = nullptr;
  uint8_t* is_inhib_ = nullptr;
  // Tombstone rather than compaction (§3.4's "neurons left with no surviving
  // connections are removed"). Compacting would mean renumbering neurons, and
  // every synapse, every reverse entry and every transducer's channel map is
  // keyed by neuron index. A dead slot is skipped by the tick loop and reused
  // by the next growth event, which is the same thing at a thousandth of the
  // risk.
  uint8_t* dead_ = nullptr;

  // --- Synapse pool ---
  uint32_t* syn_target_ = nullptr;
  uint32_t* syn_source_ = nullptr;  // owner of the slot; the reverse pass needs it
  Scalar* syn_weight_ = nullptr;
  Scalar* syn_elig_ = nullptr;
  // DNA v16. A slow per-synapse running mean of the eligibility trace, so the
  // weight update can be driven by the *deviation* from what this synapse
  // usually accumulates rather than by the raw trace. Measured motivation: the
  // trace on central->vocal correlates +0.93 between the two objects, so 93% of
  // what reward multiplies is a constant of the wiring.
  Scalar* syn_elig_mean_ = nullptr;
  Scalar* syn_traffic_ = nullptr;  // §3.5 myelination
  uint16_t* syn_delay_ = nullptr;
  // The delay this edge was born with. Myelination shortens syn_delay_ toward
  // a floor and §3.5 requires that it *reverts* when traffic decays, so the
  // unmyelinated value has to survive somewhere.
  uint16_t* syn_delay0_ = nullptr;
  // DNA v36. The dynamic synapse's two state variables, as they stood at this
  // synapse's most recent transmission: `syn_res_` is R, the resources it had
  // available, and `syn_use_` is u, the fraction of them it released. Both are
  // per synapse and not per pathway, because R depends on this synapse's own
  // history and that is the whole point — a shared pool would be exactly the
  // common mode the mechanism exists not to have. Allocated only when a genome
  // asks, so a creature with it off gets an arena byte-for-byte the size it
  // was before v36 existed.
  Scalar* syn_res_ = nullptr;
  Scalar* syn_use_ = nullptr;

  // Reverse index: for each neuron, the synapse slots that terminate on it.
  // STDP potentiation is driven by the *post*synaptic spike, and the forward
  // pool is sliced by source, so without this the potentiation half of the
  // rule has no way to find its synapses. It reuses syn_base_/syn_cap_ — the
  // slicing is identical, and one pool is exactly as large as the other.
  uint32_t* syn_in_ = nullptr;

  // --- Delay line: ring of `delay_slots_` frames, each `capacity_` wide ---
  Scalar* inbox_ = nullptr;

  uint32_t* spike_list_ = nullptr;
  uint32_t spike_count_ = 0;

  ModuleState modules_[kMaxModules];
  uint32_t module_count_ = 0;

  Rng* rng_ = nullptr;
  uint64_t tick_ = 0;
  uint32_t capacity_ = 0;
  uint32_t synapse_pool_ = 0;
  uint32_t delay_slots_ = 0;
  uint32_t dropped_synapses_ = 0;
  uint32_t dropped_reverse_ = 0;
  // Indexed by the module that ran out: the source module for a forward drop,
  // the target's module for a reverse one.
  uint32_t dropped_by_module_[kMaxModules] = {};
  uint32_t dropped_reverse_by_module_[kMaxModules] = {};
  Scalar dt_ms_ = Scalar(1);
  Scalar rate_alpha_ = Scalar(0.001);
  Scalar rate_fast_alpha_ = Scalar(0.02);
  Scalar spike_rate_unit_ = Scalar(1000);

  // Precomputed decay multipliers. Computed once at build with expf, so the
  // tick loop never touches a transcendental.
  Scalar pre_decay_ = kOne;
  Scalar post_decay_ = kOne;
  Scalar elig_decay_ = kOne;
  // DNA v39. The same decay, per module, read on the postsynaptic side. All
  // entries equal elig_decay_ unless a genome scales one, so the arithmetic is
  // bit-identical when the mechanism is unused.
  Scalar elig_decay_mod_[kMaxModules] = {};
  Scalar elig_mean_alpha_ = kZero;  // 0 disables the baseline entirely
  // DNA v17. 0 disables presynaptic centring entirely.
  Scalar elig_pre_centre_ = kZero;
  // DNA v18. Negative disables the potentiation gate.
  // DNA v19. 0 disables reward-independent Hebbian consolidation.
  // Population mean of trace_pre_ per module, from the previous tick. The
  // one-tick lag matches what divisive normalisation already does and for the
  // same reason: reading this tick's own value would need a second pass.
  Scalar pre_trace_mean_[kMaxModules] = {};
  // DNA v22. A fast pool of each module's activity in Hz, for the pooling
  // interneurons. Separate from mean_rate_fast because that one is a
  // one-second EMA and this has to follow the common mode trial-to-trial.
  Scalar pool_fast_[kMaxModules] = {};
  // DNA v45. The rebound term's own slow mean, so the tonic component of a
  // rectified difference can be subtracted off and only the offset survives.
  Scalar rebound_mean_[kMaxModules] = {};
  // DNA v82. THE REBOUND TERM AS APPLIED, recorded so a dose can be metered in the
  // kernel's own units instead of reconstructed in the host. §39 cost a run to the
  // opposite choice -- a dosimeter that was a CORRELATION, scale-free and blind to the
  // amplitude it claimed to meter -- and the rule it left is to read the term the kernel
  // ACTUALLY APPLIES. Reconstructing `max(0, mean_rate - pool_fast)` host-side would
  // duplicate kernel arithmetic that could then drift from it silently, which is the same
  // defect one level down.
  //
  // PURE DIAGNOSTIC: written once per tick at the point of computation, read by nothing
  // inside the kernel, and DELIBERATELY NOT SERIALISED -- it is recomputed every tick, so
  // adding it to the snapshot would change the save format for no gain. No arithmetic and
  // no RNG draw moves, which is what lets the pinned determinism hash stand.
  Scalar rebound_last_[kMaxModules] = {};
  Scalar pool_alpha_ = kOne;
  // DNA v24. Per-neuron pooling weight, mean 1 within each module.
  Scalar* ffi_w_ = nullptr;
  // DNA v23. Per-pathway Hebbian rate, indexed [source module][target module].
  // Built once from the projections; zero everywhere unless a genome asks.
  Scalar hebb_pair_[kMaxModules][kMaxModules] = {};
  bool any_hebb_pair_ = false;
  // DNA v25. The apical compartment. `inbox_apical_` is a second delay ring of
  // the same shape as `inbox_` — apical synapses have axonal delays like any
  // other, and folding them into the somatic ring would be exactly the merge
  // the compartment exists to undo. `v_apical_` integrates on the tuft's own
  // slow constant; `plateau_until_` is the tick a triggered plateau ends on.
  //
  // Which tract lands where, indexed [source module][target module], built once
  // from the projections. False everywhere unless a genome asks, and
  // `any_apical_` then keeps the whole mechanism behind one branch.
  Scalar* inbox_apical_ = nullptr;
  Scalar* v_apical_ = nullptr;
  uint32_t* plateau_until_ = nullptr;
  bool apical_pair_[kMaxModules][kMaxModules] = {};
  bool any_apical_ = false;
  // DNA v36. Which dynamic-synapse parameter set a (source, target) pair uses,
  // or -1 for the constant-weight synapse every pair had before v36.
  // DNA v37. Per-pathway burst learning rate, indexed [source][target], and
  // the per-module burst parameters. `burst_refrac_` is 1 wherever the tuft is
  // not allowed to change bursting, which is every module by default.
  Scalar burst_pair_[kMaxModules][kMaxModules] = {};
  bool any_burst_pair_ = false;
  bool any_burst_ = false;
  uint32_t burst_ticks_[kMaxModules] = {};
  Scalar burst_refrac_[kMaxModules] = {};
  Scalar burst_base_alpha_ = kZero;

  // DNA v40. The dendritic error microcircuit. `ffi_apical_` moves the pooled
  // inhibition onto the tuft and `ffi_learn_` is the rate at which each
  // neuron's own `ffi_w_` moves to cancel what lands there.
  bool ffi_apical_[kMaxModules] = {};
  Scalar ffi_learn_[kMaxModules] = {};
  bool any_ffi_learn_ = false;

  // DNA v38. Competitive pruning's scratch: the mean |w| over each neuron's
  // afferents, recomputed at the top of every prune pass. Arena-allocated only
  // when a genome asks, and never read outside consolidate().
  Scalar* in_mean_ = nullptr;
  Scalar prune_compete_ = kZero;
  uint32_t prune_compete_min_in_ = 0;

  int8_t stp_id_[kMaxModules][kMaxModules] = {};
  bool any_stp_ = false;
  uint32_t stp_paths_ = 0;
  Scalar stp_u_[kMaxStpPaths] = {};      // U
  Scalar stp_inv_u_[kMaxStpPaths] = {};  // 1/U, so delivery never divides
  // exp(-gap / tau), split so that the kernel can look one up for any gap
  // without calling expf. gap is decomposed as hi*kStpCoarse + lo, and the
  // exponential of a sum is the product of the exponentials, so two lookups
  // and one multiply are exact rather than interpolated. Beyond what the two
  // tables span the factor is taken as zero — at the shortest time constant a
  // genome can usefully ask for that is a rounding error, and at the longest
  // it is the difference between "recovered" and "recovered".
  Scalar stp_rec_lo_[kMaxStpPaths][kStpCoarse] = {};
  Scalar stp_rec_hi_[kMaxStpPaths][kStpCoarseSteps] = {};
  Scalar stp_fac_lo_[kMaxStpPaths][kStpCoarse] = {};
  Scalar stp_fac_hi_[kMaxStpPaths][kStpCoarseSteps] = {};
  Scalar apical_leak_[kMaxModules] = {};
  Scalar apical_thresh_[kMaxModules] = {};
  Scalar apical_gain_[kMaxModules] = {};
  uint32_t apical_ticks_[kMaxModules] = {};

  // DNA v29. Plateau-gated plasticity, indexed by the *postsynaptic* module.
  // `plateau_hits_` / `plateau_events_` count how many potentiation events
  // passed the gate against how many were offered, which is this mechanism's
  // did-it-run guard: a gate that never opens and a gate that is always open
  // are both inert, and neither shows up in any rate, weight or hash.
  Scalar plateau_gate_[kMaxModules] = {};
  bool any_plateau_gate_ = false;
  uint64_t plateau_hits_ = 0;
  uint64_t plateau_events_ = 0;

  // DNA v26. Subthreshold oscillations.
  //
  // Phase is an integer that wraps, and it is derived from `tick_` on every
  // tick rather than accumulated. Two reasons, both of which a float phase
  // would get wrong. A float accumulator drifts over the 1.6M-tick runs the
  // long-horizon suite uses, so the rhythm a creature is on would depend on how
  // long it had been awake; and a phase carried as its own state would have to
  // be saved, whereas one computed from the tick is exact across a snapshot and
  // resume for free. `uint64 * uint32` truncated to 32 bits wraps at exactly one
  // cycle with no rounding anywhere.
  //
  // The table is built once with sinf() at construction. The tick loop stays
  // free of math.h, which is a standing invariant of this file.
  static constexpr uint32_t kSinBits = 10;
  static constexpr uint32_t kSinSize = 1u << kSinBits;
  Scalar sin_table_[kSinSize] = {};
  uint32_t osc_theta_inc_[kMaxModules] = {};
  uint32_t osc_gamma_inc_[kMaxModules] = {};
  Scalar osc_theta_amp_[kMaxModules] = {};
  Scalar osc_gamma_amp_[kMaxModules] = {};
  Scalar osc_coupling_[kMaxModules] = {};
  bool any_osc_ = false;

  // DNA v32. Lateral competition. `lateral_` holds this tick's per-neuron
  // local-minus-field term and is scratch, not state: it is written before it
  // is read on every tick, so it is not snapshotted and a resumed creature does
  // not need it. Allocated only when some module asks for the mechanism, which
  // is what keeps a v31 genome's arena byte-for-byte what it was.
  Scalar* lateral_ = nullptr;
  Scalar lateral_gain_[kMaxModules] = {};
  Scalar lateral_sigma_[kMaxModules] = {};
  uint32_t lateral_fields_[kMaxModules] = {};
  bool any_lateral_ = false;
  // DNA v28. Does any module close its critical period? Keeps the whole
  // computation behind one branch on a genome that does not ask for it.
  bool any_critical_ = false;
  Scalar sin_at(uint32_t phase) const { return sin_table_[phase >> (32 - kSinBits)]; }
  Scalar traffic_decay_ = kOne;
  Scalar last_reward_ = kZero;
  bool inhib_plastic_ = false;

  // Per-module multiplier on noise_amp. Derived state, not saved: the Brain
  // recomputes it from its own saved reward windows on the first plasticity
  // interval after a resume, and sets it directly in load_state so that even
  // the ticks before that one are right.
  Scalar explore_mult_[kMaxModules] = {};
  // Precomputed per module so the integrate loop costs one compare when off.
  // Only ever nonzero for the vocal role; zero everywhere is bit-identical.
  Scalar adapt_jump_[kMaxModules] = {};
  Scalar adapt_decay_[kMaxModules] = {};
  // DNA v57. Reciprocal inhibition between two halves: one drive offset per half,
  // recomputed once per module per tick. Zero everywhere is bit-identical.
  Scalar hc_gain_[kMaxModules] = {};
  Scalar hc_lo_[kMaxModules] = {};
  // INSTRUMENT ONLY -- the two half-means the Matsuoka term is built from, kept raw
  // so the PHASE can be read. hc_lo_/hc_hi_ hold gain-scaled, CLAMPED inhibition, so
  // comparing those two is degenerate whenever both saturate. Nothing in the kernel
  // reads these, so the pinned hash does not move.
  Scalar hc_mlo_[kMaxModules] = {};
  Scalar hc_mhi_[kMaxModules] = {};
  Scalar hc_hi_[kMaxModules] = {};
  uint32_t hc_group_[kMaxModules] = {};
  uint32_t hc_begin_[kMaxModules] = {};
  uint32_t hc_end_[kMaxModules] = {};
  Scalar hc_drive_[kMaxModules] = {};
  // DNA v76. THE WEIGHT ON THE DIFFERENTIAL TERM, cached from the genome at build and
  // clamped to [0,8]. 1 is v57 and is bit-identical; 0 leaves the tonic with no
  // competition. It REPLACES v75's constant normaliser, which is retired: dividing by
  // `target_rate_hz` does zero the within-half coupling, but it ties the tonic and the
  // clamp's headroom to the operating rate as well, and matching v57's tonic and its
  // between-coupling then demand gains a factor of two apart. See the computation site.
  Scalar hc_within_[kMaxModules] = {};
  // DnaExploration::drive_compensation, cached from the genome at build.
  Scalar drive_comp_ = kZero;
  // DNA v51. The context-indexed bias table: `ctx_slots_` scalars per neuron,
  // laid out neuron-major, arena-allocated so the snapshot carries it for free.
  // Null and zero when the genome does not ask for it, which is what keeps a
  // v50 genome bit-identical.
  Scalar* bias_ctx_ = nullptr;
  // DNA v41 x v51: one slow store per context, allocated only when both ask.
  Scalar* meta_slow_ctx_ = nullptr;
  // see consolidate_context_bias. Allocated with the context table, zero and
  // therefore inert until an experiment banks into it. `bank_used_` gates the
  // HASH rather than the behaviour: adding a zero array to the hash would move
  // every pinned context hash on file while changing nothing the creature does.
  // DNA v54. Per-group gains, `ctx_slots_ x kVocalGroups`, context-major. Live
  // only when ctx_param_ == 1, in which case bias_ctx_ is not written at all.
  Scalar* gain_ctx_ = nullptr;
  // DNA v58: Hz of IP set point per unit of delivered learned bias. 0 is the
  // shipped rule. Cached per module at the top of the homeostasis pass.
  Scalar ip_bias_gain_ = Scalar(0);
  uint32_t ctx_param_ = 0;
  // §111. True iff `consolidate.pad` == 1: a cash-in under a present index writes
  // half its step to `bias_` and half to the active row (ROADMAP §111).
  bool ctx_factored_ = false;
  // PROBE 10. True iff `consolidate.pad` == 2: a cash-in under a present index writes
  // its whole step to `bias_`, exactly as with no index, and the row is never written.
  // The index still runs. A probe-only control; 2 is in no shipped genome.
  bool ctx_shared_ = false;
  uint64_t ctx_shared_n_ = 0;
  // Which module the groups belong to. Resolved at build; -1 when there is none,
  // in which case mode 1 degrades to no context bias rather than guessing.
  int32_t ctx_gain_module_ = -1;
  // Precomputed so the per-tick drive is one lookup and one multiply rather than
  // a group search. `ctx_group_[i] == kVocalGroups` means "not in the module".
  Scalar* ctx_ramp_ = nullptr;
  uint32_t* ctx_group_ = nullptr;
  // 1 / sum(ramp^2) per group -- the normaliser that makes this a PARAMETERISATION
  // test and not a learning-rate change. It was 1/n until 2026-09-10, which is
  // 12x too small and made the first ctxgain run a learning-rate CUT in disguise:
  // the very confound this constant exists to prevent, introduced in the other
  // direction. See the cash-in for the derivation.
  Scalar inv_ramp_ss_[kVocalGroups] = {};
  Scalar* bias_bank_ = nullptr;
  bool bank_used_ = false;
  uint32_t ctx_slots_ = 0;
  int32_t ctx_module_ = -1;   // the module the index is read from
  // DNA v52. WHICH module that is, and how it is cut. 0 is the kContext
  // module's own slices (v51); 1 is the larynx's, over the neurons outside the
  // two articulator groups the F1/F2 readout is scored on -- an index read
  // from the very groups the bias table steers would be measuring a feedback
  // loop rather than a context. The runs are recomputed from `count` each tick
  // rather than cached, so a module that grows cannot leave them stale.
  uint32_t ctx_source_ = 0;
  uint32_t ctx_proto_gate_ = 0;   // DNA v59: 0 = larynx-quiet gate, 1 = where read,
                                  // 2 = + conscience, 3 = + data seeding, 4 = seeding only
  uint32_t ctx_seeded_ = 0;       // 1 once the prototypes have been seeded from data
  Scalar ctx_proto_lr_floor_ = kZero;  // DNA v60: dt_ms / ctx_proto_tau_ms, 0 = off
  Scalar ctx_vigilance_ = kZero;  // DNA v61: multiple of the mean winner distance
  // DNA v70: gain on the conscience penalty; a genome 0 becomes 1. Named `_gain` and not
  // `ctx_conscience_` because a LOCAL bool `ctx_conscience` already decides WHETHER the
  // conscience runs, and a how-strong one underscore from a whether is a trap.
  Scalar ctx_conscience_gain_ = kOne;
  uint32_t ctx_committed_ = 0;    // slots actually allocated so far, 0 = none yet
  int32_t ctx_pin_ = -1;          // experiment-only forced context slot, -1 = off
  bool ctx_pin_present_ = false;  // with the pin, also force `ctx_present_` true
  Scalar ctx_noise_p_ = kZero;    // experiment-only excursion probability per tick
  uint32_t ctx_noise_dwell_ = 0;  // ...and how many ticks each excursion lasts
  uint32_t ctx_noise_left_ = 0;   // ticks remaining in the current excursion
  bool ctx_noise_open_ = true;    // ...and whether a NEW excursion may start now
  // EXPERIMENT-ONLY activity gate. Empty unless set_activity_gate() is called, so the
  // shipped path allocates nothing and the pinned hash cannot move.
  std::vector<double> act_slow_;
  double act_gate_lambda_ = 0.0;
  Scalar act_gate_strength_ = kZero;
  // DOUBLE, and the reason is recorded three lines above in this same file: a float
  // accumulating billions of ~0.5 increments SATURATES once the running sum passes
  // ~1e7, which is the float32 stagnation `prototypes-freeze` measured and which
  // refused DNA v60. I cited that hazard in the comments of this very mechanism and
  // then used a float for its diagnostic. It read gate mean 0.392 for an arm whose
  // gate is bounded BELOW by 0.75, and an SD of 0.787 where a [0,1] variable with
  // that mean cannot exceed 0.488 -- impossible values, which is the only reason it
  // was caught. The gate itself was always correct: g_eff is recomputed per tick
  // from a double accumulator, so only the diagnostic was wrong.
  double act_gate_sum_ = 0.0;
  double act_gate_sq_ = 0.0;       // sum of g_eff^2, for the SD in one pass
  uint64_t act_gate_n_ = 0;
  static constexpr uint32_t kCtxSelfSkipA = 2;  // F1
  static constexpr uint32_t kCtxSelfSkipB = 3;  // F2
  // DNA v53, source 2. One prototype per context over the source module's
  // neurons, plus the accumulator that averages a word before the competition
  // runs. Arena-allocated, so a snapshot carries them for free; null and unused
  // for sources 0 and 1, which is what keeps those bit-identical.
  Scalar* ctx_proto_ = nullptr;   // ctx_slots_ x source count, context-major
  Scalar* ctx_acc_ = nullptr;     // source count, the current word's sum
  Scalar ctx_acc_n_ = kZero;      // ticks accumulated into it
  // SIZED BY THE CAP, NOT BY A LITERAL. This was `ctx_wins_[8]`, a duplicate of
  // kMaxContextSlots back when the cap was 8. Raising the cap to 16 left the array at
  // 8, so `ctx_slots_ = 9` wrote one element PAST THE END -- straight into `ctx_dsum_`
  // below, the conscience's winner-distance accumulator. Nine slots did not crash, it
  // silently corrupted the mechanism ctx-conscience measured; fifteen segfaulted. The
  // shared-constant trap of aibaby-shared-constants-audit, in its worst form: a
  // constant COPIED as a literal cannot be raised in one place.
  Scalar ctx_wins_[aibaby::kMaxContextSlots] = {};  // per-context win counts, MacQueen 1/wins
  Scalar ctx_dsum_ = kZero;       // running sum of winner distances...
  Scalar ctx_dn_ = kZero;         // ...and its count, so the conscience scales
  bool ctx_src_active_ = false;   // was the source active on the previous tick?
  bool ctx_latched_ = false;      // has a context ever been formed?
  // How many times the competition has RUN. One per word is the design; many
  // per word means the fast/slow crossing is chattering and each update is
  // seeing a fragment of a word rather than a word.
  uint64_t ctx_events_ = 0;
  // The source module's homeostatic setpoint, cached from the genome at build.
  // Read from the DNA rather than from `norm_target_`, which only exists when
  // divisive normalisation is switched on -- v53 must not depend on v12.
  Scalar ctx_src_target_ = kZero;
  // ...and the LISTENING GATE: the larynx, and its setpoint. The ear cannot
  // mark where a word is, because the creature hears its own babble too. The
  // larynx can: M1d's listening reflex takes the voiced fraction from 0.276 to
  // 0.010 while a word plays, so "quiet" IS "listening".
  int32_t ctx_gate_module_ = -1;
  Scalar ctx_gate_target_ = kZero;
  // EXPERIMENT ONLY -- the ORACLE WORD WINDOW. Both default false, nothing in the
  // shipped path writes them, and they are not serialised, so the pinned hash does
  // not move. See set_ctx_window.
  bool ctx_window_oracle_ = false;
  bool ctx_window_on_ = false;
  // EXPERIMENT ONLY -- the ENVELOPE-ONSET gate. 0 is the shipped larynx gate and is
  // bit-identical. See set_ctx_gate_mode.
  uint32_t ctx_gate_mode_ = 0u;
  int32_t ctx_env_module_ = -1;     // the AUDITORY module, resolved at setup
  uint32_t ctx_env_persist_ = 0u;   // DERIVED: rate_fast_tau_ms / dt_ms
  uint32_t ctx_env_run_ = 0u;       // consecutive ticks disagreeing with the latch
  bool ctx_env_open_ = false;
  // INSTRUMENT ONLY -- the length of each committed context episode, in ticks, as a
  // log2 histogram plus a running mean. Nothing reads these in the kernel and no
  // behaviour depends on them, so the pinned hash does not move; they exist because
  // `ev/tri` says one 900-tick word becomes about three episodes and does not say
  // whether that is one long episode plus two slivers or three comparable chunks.
  // A debounce threshold can only be DERIVED from the answer.
  uint32_t ctx_ep_hist_[12] = {};
  uint64_t ctx_ep_n_ = 0;
  double ctx_ep_sum_ = 0.0;
  // And the OFF GAPS between episodes, same log2 buckets. A merge rule needs the gap
  // scale, not the episode scale, and the episode histogram cannot supply it. Also the
  // total ON ticks, counted DIRECTLY -- `mean episode x episodes per trial` is a
  // product of two means and this project has already paid for that class of estimator.
  uint32_t ctx_gap_hist_[12] = {};
  uint64_t ctx_gap_n_ = 0;
  double ctx_gap_sum_ = 0.0;
  uint64_t ctx_off_run_ = 0;      // ticks since the gate last closed
  uint64_t ctx_on_ticks_ = 0;     // total ticks the gate has been open
  // §57. INSTRUMENT ONLY -- the five quantities that decide WHY a differentiated
  // index re-collapses late. All CUMULATIVE: the host samples them at eighth
  // boundaries and differences, so the kernel carries no notion of an eighth.
  //
  // `double` and `uint64_t`, NOT Scalar, and that is the point rather than a
  // style choice. The mechanism under test is that `ctx_wins_`/`ctx_dn_` are
  // float32 counters incremented by 1.0 per tick and so stop incrementing past
  // 2^24; an instrument built from the same type would saturate alongside the
  // thing it is measuring and report that nothing happened.
  //
  // THE MARGIN is the RAW squared-distance gap between the two best prototypes,
  // which is the object signal, and THE PENALTY is the conscience term's
  // magnitude at the same tick, which is what competes with it. They are summed
  // SEPARATELY and never pre-divided: a ratio of per-tick ratios and a ratio of
  // sums are different estimators (aibaby-mean-of-ratios), and only the
  // separate sums let the host say WHICH side of R moved.
  double ctx_margin_sum_ = 0.0;   // sum of |d_best - d_second|, RAW distances
  double ctx_pen_sum_ = 0.0;      // sum of |(k*w_c/W - 1) * cdscale * gain|
  uint64_t ctx_margin_n_ = 0;     // ticks contributing to both sums
  // AND cdscale SUMMED OVER THE SAME TICKS, which the smoke proved is not
  // optional. Sampling cdscale once at an eighth's last window and printing it
  // beside a tick-MEAN penalty made the two disagree by three orders of
  // magnitude -- the spread cannot exceed 2*cdscale*gain, yet `pen` read 6.9e6
  // against a `cd` of 1.3e3. Nothing was wrong with either number: cdscale is a
  // lifetime mean that falls steeply from ~1e7, so its value at the END of an
  // eighth says nothing about its mean ACROSS it. Two quantities printed side by
  // side have to be the same KIND of quantity or the table lies.
  double ctx_cd_sum_ = 0.0;
  // THE PROTOTYPE STEP, per slot, and the share of updates whose increment was
  // LOST to float32. Sized by the cap and not by a literal, because that exact
  // bug is recorded forty lines above this one.
  double ctx_proto_step_sum_[aibaby::kMaxContextSlots] = {};
  uint64_t ctx_proto_step_n_[aibaby::kMaxContextSlots] = {};
  uint64_t ctx_uf_lost_ = 0;      // updates where proto[n] did not change at all
  uint64_t ctx_uf_n_ = 0;         // component updates attempted
  uint64_t ctx_fac_n_ = 0;            // §111: factored cash-ins
  uint64_t ctx_fac_clamp_shared_ = 0; // §111: of those, the shared write clamped
  uint64_t ctx_fac_clamp_row_ = 0;    // §111: of those, the row write clamped
  // PROBE 11. True iff `consolidate.pad` == 3: the centred cash-in. ctx_ubar_ is the
  // per-neuron running mean of the delivered step, allocated (and budgeted) only
  // under pad 3, so no other genome's arena or hash moves. alpha is a probe
  // constant, ~60 s of creature time on the measured cash-in clock (ROADMAP,
  // PROBE 11 DRAFT); one value, no ladder.
  bool ctx_centred_ = false;
  Scalar* ctx_ubar_ = nullptr;
  Scalar ctx_cen_alpha_ = Scalar(1) / Scalar(4000);
  uint64_t ctx_cen_n_ = 0;
  uint64_t ctx_cen_clamp_shared_ = 0;
  uint64_t ctx_cen_clamp_row_ = 0;
  // PROBES 13 and 14. True iff `consolidate.pad` is 4, 5 or 6: the factored cash-in plus the
  // difference leak. No new state: lambda is a probe constant per pad (ROADMAP,
  // PROBE 13 DRAFT), so the arena, the snapshot and the hash do not move.
  bool ctx_leak_ = false;
  Scalar ctx_leak_lambda_ = 0;
  uint64_t ctx_leak_n_ = 0;
  // PROBE 16. True iff `consolidate.pad` == 7: the evidence-gated split (ROADMAP,
  // PROBE 16 DRAFT). Per neuron, allocated (and budgeted) only under pad 7 with two
  // slots or more, so no other genome's arena or hash moves: the step sums and counts
  // by half and word (2 x slots each), the neuron's cash-in count (which picks the
  // half), and its current terms in the pooled sums (so a cash-in swaps them in O(1)).
  bool ctx_eb_ = false;
  double* ctx_eb_sum_ = nullptr;     // [i][half][slot]
  uint32_t* ctx_eb_cnt_ = nullptr;   // [i][half][slot]
  uint32_t* ctx_eb_seen_ = nullptr;  // [i]
  double* ctx_eb_term_ = nullptr;    // [i][2]: D_even*D_odd, (D_even^2 + D_odd^2)/2
  double ctx_eb_num_ = 0.0, ctx_eb_den_ = 0.0;
  Scalar ctx_eb_force_ = Scalar(-1);
  uint64_t ctx_onset_ = 0;          // PROBE 21, experiment-only
  uint64_t ctx_onset_gated_ = 0;    // instrument
  uint64_t ctx_onset_after_ = 0;    // instrument
  bool ctx_blank_ = false;          // PROBE 44, experiment-only
  uint64_t ctx_blank_n_ = 0;        // instrument
  bool ctx_zs_ = false;             // PROBE 22's switch, or DNA v87's pad 9
  bool ctx_zs_pad_ = false;         // DNA v87: set by the genome (pad 9), never by the switch
  uint32_t ctx_kpp_n_ = 0;          // PROBE 24, experiment-only: pool size, 0 = off
  uint32_t ctx_kpp_have_ = 0;       // episodes pooled so far
  uint32_t ctx_kpp_fired_ = 0;      // instrument: seedings done
  uint64_t ctx_kpp_event_ = 0;      // instrument: ctx_events_ after the seeding episode
  bool ctx_kpp_nodraw_ = false;     // instrument: every D^2 in the pool was 0
  std::vector<Scalar> ctx_kpp_pool_;   // [N][feature length]
  std::vector<double> ctx_kpp_x2_;     // |x|^2 per pooled episode
  int32_t ctx_kpp_pick_[aibaby::kMaxContextSlots] = {};
  double ctx_kpp_pick_x2_[aibaby::kMaxContextSlots] = {};
  double ctx_first_x2_[2] = {};     // instrument, every arm
  bool ctx_ctrace_on_ = false;       // PROBE 25, experiment-only
  std::vector<CtxCommitRec> ctx_ctrace_;
  uint32_t ctx_repl_m_ = 0;          // PROBE 26 switch / DNA v88 field: 0 = off
  bool ctx_repl_field_ = false;      // DNA v88: set by the genome (snapshot carries the counters)
  uint32_t ctx_repl_n_ = 0;          // instrument: replacements done
  uint32_t ctx_repl_run_[aibaby::kMaxContextSlots] = {};     // commits since the slot's last win
  uint32_t ctx_repl_runmax_[aibaby::kMaxContextSlots] = {};  // instrument: longest such run
  uint32_t ctx_repl_slot_n_[aibaby::kMaxContextSlots] = {};  // instrument: per-slot count
  // PROBE 29, instrument only: commits each slot won at the episode commit, over the session
  // (the replacement's reset of ctx_wins_ does not touch it). Not hashed, not in save_state.
  uint32_t ctx_won_n_[aibaby::kMaxContextSlots] = {};
  // PROBE 30 stage A, instrument only (see set_ctx_gate_record_for_test).
  uint32_t ctx_gate_m_ = 0;
  uint32_t ctx_gate_len_ = 0;            // rows in the window buffer
  uint32_t ctx_gate_owner_ = 0xFFFFFFFFu;  // the slot that won every row of the window
  std::vector<Scalar> ctx_gate_buf_;
  std::vector<CtxGateRec> ctx_gate_recs_;
  // PROBE 32 (see set_ctx_rival_for_test).
  bool ctx_rival_on_ = false;
  uint64_t ctx_rival_n_ = 0;
  uint64_t ctx_rival_full_n_ = 0;
  double ctx_rival_psum_ = 0.0;
  // PROBE 33 (see set_ctx_listen_for_test).
  uint32_t ctx_listen_mode_ = 0;
  bool ctx_listen_quiet_ = false;    // the vacuity hook
  bool ctx_listen_self_ = false;     // probe 34's vacuity hook (every tick self-heard)
  uint32_t ctx_listen_guard_ = 0;    // G, in ticks
  uint32_t ctx_listen_left_ = 0;     // guard ticks still to run since the glottis closed
  bool ctx_glottis_open_ = false;    // this tick, as Brain passed it
  bool ctx_glottis_awake_ = false;
  bool ctx_self_heard_ = false;      // this tick: the creature's own sound can be in its ear
  std::vector<Scalar> ctx_listen_;   // the listening copy, capacity_ wide; empty while off
  uint32_t ctx_read_used_ = 0;       // this tick's read on the arm's own feature
  uint32_t ctx_read_other_ = 0;      // and on the other one
  bool ctx_bout_open_ = false;
  bool ctx_bout_changed_ = false;
  uint32_t ctx_bout_read_ = 0;       // the read on the bout's first tick
  CtxListenCounts ctx_listen_n_;
  void ctx_listen_note_read(uint32_t used, uint32_t other);
  uint64_t ctx_repl_first_event_ = 0;
  double ctx_repl_first_x2_ = 0.0;
  double ctx_repl_first_live_p2_ = 0.0;
  bool ctx_repl_clear_ = false;      // PROBE 28, experiment-only
  double ctx_repl_mass_ = 0.0;       // instrument: revived slots' row+bank mass, summed
  double ctx_repl_first_mass_ = 0.0;
  double ctx_repl_first_live_mass_ = 0.0;
  uint32_t ctx_repl_first_nz_ = 0;
  void ctx_kpp_seed(uint32_t len, uint32_t cap);
  Scalar ctx_zs_rho_ = Scalar(0);
  uint64_t ctx_zs_n_ = 0;           // instrument: zero-sum cash-ins
  uint64_t ctx_zs_clamp_s_ = 0;     // instrument: of those, the shared write clamped
  uint64_t ctx_zs_clamp_r_ = 0;     // instrument: row writes clamped
  uint64_t ctx_eb_n_ = 0;
  bool ctx_fs_ = false;           // DNA v86, pad 8
  Scalar ctx_fs_rho_ = Scalar(0);
  uint64_t ctx_fs_n_ = 0;
  bool ctx_rs_on_ = false;     // PROBE 47's switch / DNA v89's field
  bool ctx_rs_field_ = false;  // DNA v89: set by the genome's row_step (the switch is refused)
  bool ctx_rs_gains_ = false;  // mode 1: the row step goes to the gains
  Scalar ctx_rs_k_ = Scalar(1);
  bool ctx_rs_gain_live_ = false;  // a gain has moved: the state hash covers the gains from then
  uint64_t ctx_rs_n_ = 0;        // instrument: the switch's neuron writes
  uint64_t ctx_rs_clamp_s_ = 0;  // instrument: of those, the shared write clamped
  uint64_t ctx_rs_clamp_r_ = 0;  // instrument: mode 0's row writes clamped
  uint64_t ctx_rs_gain_n_ = 0;   // instrument: mode 1's gain writes
  uint64_t ctx_rs_clamp_g_ = 0;  // instrument: of those, clamped
  void ctx_eb_refresh(uint32_t i);
  // Probe 4, the soft index. p over the live slots, recomputed every tick the
  // EMA index is read; 1/sum(p^2) for the rate-matched cash-in; the argmax the
  // p belongs to, so a tick on which anything else set `active_ctx_` (the
  // episode commit, a pin, the noise excursion) falls back to the table.
  Scalar ctx_soft_p_[aibaby::kMaxContextSlots] = {};
  Scalar ctx_soft_inv_p2_ = Scalar(1);
  uint32_t ctx_soft_arg_ = 0;
  bool ctx_soft_live_ = false;
  uint64_t ctx_soft_n_ = 0;           // probe 4: soft cash-ins
  // Probe 5: per-neuron traces, (ctx_slots_ + 1) per neuron, slot ctx_slots_ = no
  // index present. Allocated only at ctx_param 4 or 5.
  Scalar* ctx_trace_ = nullptr;
  double ctx_mis_sum_ = 0.0, ctx_mis_n_ = 0.0;   // probe 5: unweighted share sums
  double ctx_mis_wsum_ = 0.0, ctx_mis_w_ = 0.0;  // probe 5: |r|-weighted
  double ctx_trace_dev_ = 0.0;                    // probe 5: max |Σ_c e − perturb_|
  uint64_t ctx_row_n_ = 0;                        // probe 5: per-row cash-ins
  // The cap lives in config.h: dna.cpp validates against it and must not depend on
  // the kernel. Kept as a member alias so existing references still read naturally.
  static constexpr uint32_t kMaxContextSlots = aibaby::kMaxContextSlots;
  uint32_t active_ctx_ = 0;   // argmax slice, refreshed each tick
  bool ctx_present_ = false;  // is any slice actually driven this tick?
  // When a slice counts as driven, in Hz. NOT a guessed constant: a kContext
  // module has no noise, no target rate and no intra-module wiring, so a silent
  // slice fires at exactly zero and a driven one fires at 13-62 Hz across the
  // levels `ipctx` sweeps. `ipctx` already uses 1 Hz as its own "oracle mute at
  // this level" test, and this is that same test in the kernel.
  static constexpr Scalar kContextRateFloor = Scalar(1.0);

  Scalar perturb_decay_ = kZero;
  Scalar perturb_rate_ = kZero;
  Scalar perturb_max_ = kZero;
  // DNA v72. All three zero (leak_perturb_ especially) means no jitter is drawn and
  // `leak_alpha_` keeps its birth value, which is bit-identical to v71.
  Scalar leak_perturb_ = kZero;
  Scalar leak_learn_rate_ = kZero;
  Scalar leak_learn_max_ = kZero;
  // Saturation, which `ipctx` makes a first-class output rather than an
  // afterthought: it measured IP on the larynx pinning 25-83% of neurons at
  // `threshold_max`, so a mechanism that pushes an intrinsic constant has to report
  // how often it is against its own ceiling before any effect is believed.
  uint32_t leak_pinned_ = 0;
  uint32_t leak_counted_ = 0;
  // Per-module gate on node perturbation, from DnaModule::explore_scale. LMAN
  // projects to the motor pathway, so only the larynx learns this way.
  Scalar perturb_scale_[kMaxModules] = {};

  // Divisive normalisation (DNA v12), cached from the genome at build. All
  // derived state — nothing here is saved, because all of it is recomputed
  // from the genome the moment a brain is constructed.
  // DNA v50. Inhibitory synaptic plasticity, per module, cached from
  // DnaModule::isp_gain. `any_isp_` keeps the whole mechanism behind one branch
  // so a genome that does not ask for it pays nothing and stays bit-identical.
  Scalar isp_gain_[kMaxModules] = {};
  bool any_isp_ = false;

  Scalar norm_gain_[kMaxModules] = {};
  Scalar norm_target_[kMaxModules] = {};  // target_rate_hz, the reference point
  // DnaModule::eta_scale, cached. Indexed by the *postsynaptic* module.
  Scalar eta_scale_[kMaxModules] = {};
  Scalar norm_floor_ = kOne;
  Scalar norm_ceiling_ = kOne;

  StructuralStats structural_ = {};
  uint32_t competed_out_ = 0;  // DNA v38: removed by competition, not by the floor
  // Refreshed by myelinate(), which walks the pool anyway. See mean_plasticity().
  Scalar mean_plasticity_ = kOne;
};

}  // namespace aibaby

#endif  // AIBABY_NETWORK_H
