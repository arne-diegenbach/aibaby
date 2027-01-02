// Shared scaffolding for the experiments, which live in three files:
//
//   experiments_milestones.cpp  the numbered goals and the path checks
//   experiments_probes.cpp      the diagnostics that ask why a goal failed
//   experiments.cpp             the dispatcher, and nothing else
//
// Everything here is used by more than one of them: the session wrapper, the
// held-out classifiers and their controls, the caregiver's two words, the two
// toys, and the constants that define a trial. It was one 5000-line anonymous
// namespace until 2026-08-15; the split is by *what a reader is looking for*,
// not by size.
//
// Marked inline throughout rather than moved into a .cpp, because these are
// small and the alternative is a fourth file whose only job is to hold them.

#ifndef AIBABY_HOST_EXPERIMENTS_COMMON_H
#define AIBABY_HOST_EXPERIMENTS_COMMON_H

#include "host/experiments.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <cstring>
#include <atomic>
#include <cstdarg>
#include <cstdlib>
#include <mutex>
#include <deque>
#include <fstream>
#include <thread>

#include "arm_liveness.h"

#include "aibaby/brain.h"
#include "aibaby/snapshot.h"
#include "host/audio.h"
#include "host/mel.h"
#include "host/snapshot_file.h"
#include "host/vision.h"
#include "host/wav.h"

namespace aibaby_host {

// Run `n` independent creatures across the machine's cores and return their
// results in rep order. The parallelism is BIT-IDENTICAL to the serial loop, not
// merely equivalent, and that rests on three properties rather than on hope:
//
//   1. `core/` has no mutable globals — every creature is an Arena, a Network
//      and an Rng passed in explicitly, and `Session` owns its arena as a
//      member. That is what the core's freestanding contract buys.
//   2. A rep's seed is a pure function of its rep index (`seed + r * 7919`), so
//      execution order cannot reach the numbers.
//   3. Distinct elements of a `std::vector<T>` may be written concurrently.
//
// So a converted experiment must still print its rows and accumulate its
// statistics SERIALLY from the returned vector. The verdict stays in one place —
// sharding across processes and pooling the rows outside the binary would make
// the verdict a second implementation of itself, which is the trap `restate`
// and the fitted-verdict rule exist to prevent.
//
// AIBABY_JOBS caps the pool, for running several experiments at once without
// over-subscribing. `job` must be callable from several threads and must touch
// nothing shared.
// A job's own progress line, serialised onto STDERR.
//
// Running the reps together costs the one thing the serial loop gave for free:
// rows appeared as creatures finished, so killing a long run cost only the
// creatures still in flight. Now nothing prints until every cell is home. A
// three-hour run that dies at 2h50 would lose everything, which is the failure
// this project has already had once.
//
// So a job announces itself as it lands. STDERR, not stdout, because stdout is
// the measurement and must stay byte-for-byte what the serial loop produced --
// redirect the two to separate files on a long run. Unordered by nature: this is
// a crash log, not a result.
inline void parallel_note(const char* fmt, ...) {
  static std::mutex mu;
  std::lock_guard<std::mutex> lock(mu);
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(stderr, fmt, ap);
  va_end(ap);
  std::fflush(stderr);
}

template <typename T, typename F>
inline std::vector<T> parallel_reps(uint32_t n, F job) {
  std::vector<T> out(n);
  if (n == 0) return out;
  unsigned want = std::thread::hardware_concurrency();
  if (const char* e = std::getenv("AIBABY_JOBS")) {
    const long v = std::strtol(e, nullptr, 10);
    if (v > 0) want = unsigned(v);
  }
  if (want == 0) want = 1;
  // One round beats two uneven ones. Measured on the 265U: 18 sessions took 55 s
  // on 14 threads (a full round plus a tail of 4) and 45 s on 18, where the tail
  // disappears. A session is memory-bound rather than compute-bound — its arena
  // is ~113 MB against a 12 MB L3 — so modest over-subscription costs nothing
  // and the idle tail costs a lot.
  if (n <= 2 * want) want = n;
  if (want > n) want = n;
  if (want == 1) {
    for (uint32_t i = 0; i < n; ++i) out[i] = job(i);
    return out;
  }
  std::atomic<uint32_t> next(0);
  std::vector<std::thread> pool;
  pool.reserve(want);
  for (unsigned t = 0; t < want; ++t) {
    pool.emplace_back([&]() {
      for (;;) {
        const uint32_t i = next.fetch_add(1);
        if (i >= n) return;
        out[i] = job(i);
      }
    });
  }
  for (std::thread& th : pool) th.join();
  return out;
}

// A vocalisation is a voiced burst above an amplitude floor. The refractory
// period is what makes it an *event*: without it, one two-second wail would
// be counted two hundred times and every rate in the report would be noise.
constexpr float kAmplitudeFloor = 0.45f;

constexpr uint64_t kEventRefractoryTicks = 200;


// Human praise does not arrive instantly. Delaying it is the point: an
// eligibility trace with tau_e = 2 s is the mechanism that is supposed to
// survive this, and a test that rewards on the same tick would not test it.
constexpr uint64_t kRewardDelayTicks = 500;


// How often the caregiver comments while the baby is making a sound. A single
// impulse per vocalisation is a terrible training signal: the eligibility
// trace spans two seconds, and one instantaneous readout occupies about five
// percent of it, so nineteen twentieths of what gets credited is unrelated.
// A caregiver who keeps saying "goood baaaby" for as long as the cooing lasts
// is both more realistic and vastly better aligned with the trace.
constexpr uint64_t kFeedbackPeriodTicks = 150;

constexpr float kPraiseValue = 0.5f;

constexpr float kScoldValue = -0.5f;


// How the caregiver behaves. The realistic setting is what G2 is scored on;
// the dense/immediate setting is a diagnostic ceiling — it answers "can reward
// move this behaviour at all", separately from "can it do so through a delay".
struct Regime {
  uint64_t feedback_period = kFeedbackPeriodTicks;
  uint64_t delay = kRewardDelayTicks;
  float praise = kPraiseValue;
  float scold = kScoldValue;
  // GRADED REWARD. 0 keeps the shipped criterion, which is a SIGN: praise if
  // this trial beat the creature's own running error, scold if it did not, at
  // one bit per trial. Above 0 the same comparison is delivered with its
  // MAGNITUDE, so the arms differ in information per trial and not in what is
  // being asked for.
  //
  // `boundprobe` found the aligned bias stops outgrowing the useless directions
  // after ~4900 trials, both then growing at 0.29, which is node perturbation
  // sitting on its variance floor (Hiratani 2022). A sign discards the one thing
  // that would raise the drift-to-diffusion ratio without touching the step
  // size, so this asks whether the floor is the rule's or the criterion's.
  //
  // THE CONFOUND THIS IS SHAPED TO AVOID, because getting it wrong turns the
  // experiment into a learning-rate sweep with extra steps. The binary arm
  // delivers |praise| on EVERY trial, so its mean reward magnitude is |praise|.
  // A graded value divided by any fixed constant has whatever mean magnitude the
  // error distribution happens to give it, and a smaller one is indistinguishable
  // from a smaller `perturb_rate` -- which was already swept and already grows
  // `outside` faster than `aligned`.
  //
  // So the divisor is the creature's OWN mean absolute deviation from its
  // baseline, tracked per bucket. Then E|graded| = |praise| by construction and
  // the two arms are matched on magnitude without fitting anything. This field
  // is only the clamp, in units of that deviation; 3.0 is the value used, and
  // the realised mean |reward| is printed per arm so the match is checked rather
  // than assumed.
  float grade_scale = 0.0f;

  // WHAT THE BAR IS MEASURED AGAINST, which is a different axis from how finely
  // it is measured. `grade_scale` changed the reward's RESOLUTION and found
  // nothing; this changes its REFERENCE.
  //
  // `boundprobe` located the 137 Hz ceiling here: praise is `e < baseline` where
  // the baseline is an EMA of the creature's OWN recent error, so the expected
  // drift is proportional to the RATE OF IMPROVEMENT rather than to the remaining
  // error. Improvement stalls because the larynx compresses -- dF1 ~ aligned^0.61
  // -- and the drift then goes to zero however far the voice still is from the
  // target. A bar that tracks the creature is guaranteed to stop asking for more
  // the moment the creature stops improving.
  //
  //   0 — EMA at kVLBaselineAlpha. The shipped criterion, bit-identical.
  //   1 — the same EMA ten times slower, so the bar LAGS behind improvement.
  //   2 — a RATCHET: the bar only ever tightens, never loosens.
  //
  // THE FAILURE MODE TO WATCH, and vocallearn's own comment already names it for
  // rate mode: a bar the creature can no longer beat makes every trial a scold,
  // and a bar it always beats makes every trial praise. Either is a CONSTANT
  // reward, which multiplies a zero-mean perturbation and gives zero drift -- the
  // same death by a different route. The ratchet is the interesting middle only
  // if the creature keeps finding room under it.
  uint32_t baseline_mode = 0;

  // WHAT THE BAR IS ANCHORED TO. `baseline_mode` changes how fast the bar
  // tracks the creature; this asks whether it tracks the creature AT ALL.
  //
  // WHY IT EXISTS. `travelsweep` found that past roughly 0.6 log units of
  // target distance, the shipped rule is BIT-IDENTICALLY blind to how far the
  // target is. While the creature never crosses it, |log(f1/T)| = log T - log
  // f1, so a further target adds a CONSTANT to the error -- and a constant
  // cancels against a baseline EMA of that same error. The creature is not
  // refusing to travel further; it is never asked to.
  //
  // WHICH REPLACEMENTS CAN POSSIBLY WORK, derived rather than guessed, because
  // four guessed constants have each cost a run on this project. Node
  // perturbation's drift is E[R*u] with E[u] = 0, so write e = C + h(u) with C
  // the distance constant:
  //
  //   linear   R = -k*e     E[R*u] = -k*E[h*u].     C multiplies E[u] = 0 and
  //                         drops out. PROVABLY INVARIANT -- do not build it.
  //   quad     R ~ -e^2     E[R*u] = -k(2C*E[h*u] + E[h^2*u]). The leading term
  //                         SCALES WITH C. The only candidate.
  //   hard bar R = sign     e always past a fixed bar makes R constant, and a
  //                         constant times a zero-mean perturbation is zero
  //                         drift. `baseref`'s prediction, and refutable.
  //
  //   0 — the shipped criterion, bit-identical.
  //   1 — ABSOLUTE QUADRATIC: value = praise * (1 - (e/abs_bar)^2), clamped to
  //       [-scold, +praise]. Neutral at e = abs_bar, and its magnitude grows
  //       with the square of the error, which is what makes distance visible.
  //   2 — ABSOLUTE HARD BAR: praise if e < abs_bar, scold otherwise.
  //
  // NOTE WHAT CANNOT BE DONE HERE. The graded arm above matches reward
  // MAGNITUDE across arms by dividing by an EMA of its own size. Doing that to
  // mode 1 would destroy the very effect being tested, because the distance
  // sensitivity IS a magnitude effect: dividing by EMA(|R|) ~ k*C^2 turns a
  // drift that scales with C into one that scales with 1/C. So mode 1 uses a
  // FIXED scale and the realised mean |reward| and praise fraction are printed
  // per arm instead, because an unmatched magnitude is a learning-rate confound
  // that has to be READ rather than assumed away.
  uint32_t reward_mode = 0;

  // The absolute bar, in the same units as `formant_error` -- a sum of two
  // |log| ratios. 0.6 is chosen to sit ABOVE the error at both separations the
  // first experiment uses (about 0.30 at 0.89 and 0.45 at 1.20) so neither arm
  // sits on the clamp, where the value would be constant and the drift zero.
  float abs_bar = 0.6f;

  // §99 (ROADMAP §99 DRAFT), read ONLY by `run_g2cond_session`. The harness
  // centres the praise it delivers by a running mean of the RAW feedback value,
  // an ORACLE the creature does not have (Frémaux, Sprekeler & Gerstner 2010:
  // the expected reward must be per stimulus). Identification only.
  //   0 — off, bit-identical to every earlier g2cond session.
  //   1 — global: one running mean over all training trials (the control).
  //   2 — per word: one running mean per word.
  // Both update at the end of each training trial from that trial's mean
  // feedback value, alpha = kCentreAlpha, and never see the current trial.
  //   3 — §104's critic (ROADMAP §104 DRAFT): no label. A normalised-LMS
  //       prediction from the creature's own auditory spikes during the word,
  //       fixed at word offset, same alpha, same update point (G2Critic).
  uint32_t centre = 0;

  // THE RANDOM ARM'S DRAW (g2cond mode 3). Fixed 2026-11-29 after §98 stage 2.
  // The old draw was bit 0 of (trial * 2654435761) ^ (that >> 16). Bit 0 of an
  // odd multiple is the trial's PARITY, so the draw was parity XOR one high
  // bit: a near period-4 sequence (lag-2 autocorrelation -0.90, lag-4 +0.80),
  // the SAME for every seed. On the holding dose it read -0.0155 +- 0.0059,
  // half of stage 2's L. The default is now a splitmix64 draw keyed on the
  // creature's seed and the trial: lag 1..8 autocorrelation within +-0.008,
  // a different sequence per seed. `true` restores the old draw bit for bit,
  // and every instrument whose log is ARCHIVED sets it, so each still
  // reproduces its own log. No new instrument may set it.
  bool legacy_want = false;

  // §109 amendment (2026-12-05, the owner's go: "amend with the within-pair
  // shuffle and re-run the pre-flight"). g2cond's words strictly alternate
  // (label = trial % 2), so `heard`/`swap` praise a function of the trial's
  // PARITY and "respond per word" is the same task as "alternate". This is
  // `ctx-conscience`'s period-2 lock, and its fix: within each consecutive PAIR
  // of trials both words play, in an order drawn per pair from the creature's
  // seed. Classes stay exactly balanced, and parity no longer predicts the word.
  //   0 — alternating, bit-identical to every earlier g2cond session.
  //   1 — within-pair shuffle (gc_label).
  //   2 — probe 35: THREE words (kWords 0-2), blocks of three trials, one of the six
  //       orders per block (gc_label). `heard` and `swap` stay word 0 against the rest.
  uint32_t word_order = 0;

  // §102. Watch the reward-gated update on ONE tract, module `pair_src` onto
  // module `pair_dst` (Network::watch_reward_pair), and with `pair_freeze` skip
  // it. pair_src < 0 leaves the network unwatched, which is every existing
  // caller. Watching unfrozen changes no weight, so it is the plastic arm.
  int32_t pair_src = -1, pair_dst = -1;
  bool pair_freeze = false;

  // §105, a SMOKE seam only. Overrides the kernel value critic's bout gap (ms)
  // on a genome that turns it on; 0 keeps the kernel's kValueCriticGapMs. Set
  // to 1000 and 1800 by the build smoke, which must give byte-identical sessions.
  float kcrit_gap_ms = 0.0f;

  // PROBE 6 (exploration track; ROADMAP "PROBE 6 DRAFT"), read ONLY by
  // `run_g2cond_session`. The host writes the context slot for the whole trial
  // through the kernel's existing experiment-only `pin_context_oracle`, so the
  // index is right by construction. Identification only: the creature has no
  // oracle, so nothing pinned here can ship.
  //   0 — off: no new line runs, bit-identical to every earlier g2cond session.
  //   1 — oracle: pin the trial's own word (word w -> slot w).
  //   2 — matched: as 1, but the whole trial is pinned to the OTHER slot with
  //       probability q_w (gc_oracle_flip), from a hash of (seed, trial), so
  //       every mode of one seed sees the same flips.
  //   3 — PROBE 43's wake pin (ROADMAP "PROBE 43 DRAFT"): before each step, the trial's own
  //       word is pinned while the baby is awake and the pin is cleared while it sleeps, so
  //       its own ear index runs then. The state read is the one Brain::step gates the senses
  //       on (update_drives flips it only after the network's step).
  //   Any other value is refused by run_g2cond_session before any step.
  uint32_t oracle_pin = 0;

  // PROBE 44 (exploration track; ROADMAP "PROBE 44 DRAFT"), read ONLY by `run_g2cond_session`.
  // The sleeping slot: before each step the host sets the kernel's experiment-only blank from
  // the baby's sleep state, so while it sleeps no context is present and the cash-in's step
  // lands on the shared bias; while it is awake the ear's own index runs as always.
  //   0 — off: no new line runs, bit-identical to every earlier g2cond session.
  //   1 — the blank. Refused together with any oracle pin, so it always runs on the ear.
  // Any other value is refused by run_g2cond_session before any step.
  uint32_t sleep_blank = 0;

  // PROBE 45 (exploration track; ROADMAP "PROBE 45 DRAFT"), read ONLY by `run_g2cond_session`.
  // The longer lesson: E extra teaching trials before the held-out test. The phase split is
  // taken from the session's trials without the extra ones, so the baseline and the test keep
  // the lengths the shorter session gives them, and the teaching grows by E. Trials before the
  // extra ones draw their word and want at their own index; the extra ones at their index plus
  // E, which the shorter session never reaches; a test trial at its index minus E, so the test
  // is the shorter session's test, word for word and want for want.
  //   0 — off: every trial draws at its own index, bit-identical to every earlier g2cond session.
  //   E > 0 — refused unless even, unless at least 40 trials remain without it, and together
  //       with any switch that draws on a trial's index or that another probe set for its own
  //       arms: legacy_want, word_order 2, talkers, any oracle pin, a test voice, the blank.
  uint32_t teach_extra = 0;

  // PROBE 46 (exploration track; ROADMAP "PROBE 46 DRAFT"), read ONLY by `run_g2cond_session`.
  // The pause: the extra trials of Regime::teach_extra with no praise or scold. Every trial
  // still draws its word and want as teach_extra says, and the test is the same; only the
  // caregiver's feedback in the extra trials is left out (the cash-in runs as shipped).
  //   0 — off: the feedback branch runs exactly as before, in every trial.
  //   1 — no feedback event in the extra trials. Refused unless teach_extra is on.
  //   Anything above 1 is refused.
  uint32_t quiet_extra = 0;

  // PROBE 47 (exploration track; ROADMAP "PROBE 47 DRAFT"), read ONLY by `run_g2cond_session`.
  // The row step: the kernel's set_ctx_row_step_for_test, set after hatching and before the
  // first step.
  //   row_mode 0 — off: the switch is never called, bit-identical to every earlier session.
  //   row_mode 1 — the row's part of each step times row_step, written to the rows.
  //   row_mode 2 — the same, written to nine gains per word.
  //   row_step — the factor k; must be 0 with row_mode 0. The session is refused before any
  //       step when row_mode is above 2, or when the switch refuses (see network.h).
  uint32_t row_mode = 0;
  float row_step = 0.0f;

  // PROBE 36 (exploration track; ROADMAP "PROBE 36 DRAFT"), read ONLY by
  // `run_g2cond_session`, through gc_odd_label. The odd word of a three-word lesson, the word
  // alone on its side: `heard` (mode 1) wants a high answer after it and a low one after the
  // other words, `swap` (mode 2) the reverse. Modes 0 and 3 never read the word.
  //   0 — the word passes unchanged: bit-identical to every earlier g2cond session (with
  //       word_order 2, probe 35's "/a/ one way, /i/ and /u/ the other").
  //   1, 2 — kWords[1] (/i/) or kWords[2] (/u/) alone; the other two words share a side.
  uint32_t odd_word = 0;

  // PROBE 37 (exploration track; ROADMAP "PROBE 37 DRAFT"), read ONLY by `run_g2cond_session`,
  // through gc_voice. The voice the held-out test trials are said in; the baseline and the
  // training are always the caregiver's own voice, so they stay bit for bit what they were.
  //   0 — the caregiver as taught (kWords): bit-identical to every earlier g2cond session.
  //   1 — each word keeps its formants and takes the other word's pitch (words 0 and 1).
  //   2 — a lower talker: every frequency scaled, the pitch by 0.6 and the formants by 0.85.
  // Any other value is refused: the session returns not ok.
  uint32_t test_voice = 0;

  // PROBE 38 (exploration track; ROADMAP "PROBE 38 DRAFT"), read ONLY by `run_g2cond_session`,
  // through gc_teach. The caregiver's pitch in EVERY trial: the baseline, the teaching and the
  // held-out test.
  //   0 — the word as gc_voice gives it: bit-identical to every earlier g2cond session.
  //   1 — one pitch: every word at kGcOnePitch (220 Hz), its formants kWords' own.
  // Any other value, or a non-zero value together with a non-zero test_voice, is refused: the
  // session returns not ok before its first step.
  uint32_t teach_voice = 0;

  // PROBE 39 (exploration track; ROADMAP "PROBE 39 DRAFT"), read ONLY by `run_g2cond_session`,
  // through gc_e_for_a. Which vowel plays word 0, in EVERY trial: the baseline, the teaching and
  // the held-out test. Word 1 is never touched.
  //   0 — the word as gc_voice gives it: bit-identical to every earlier g2cond session.
  //   1 — /e/ in /a/'s place: word 0 is said as kWords[3], a mid front /e/.
  // Any other value, or a non-zero value together with a non-zero test_voice, is refused: the
  // session returns not ok before its first step.
  uint32_t e_for_a = 0;

  // PROBE 40 (exploration track; ROADMAP "PROBE 40 DRAFT"), read ONLY by `run_g2cond_session`,
  // through gc_talker. Who says the words of the TEACHING trials; the baseline and the held-out
  // test are never touched.
  //   0 — the word as the switches above give it: bit-identical to every earlier g2cond session.
  //   1 — nine talkers: each pair of teaching trials is said by one talker, drawn per pair from
  //       the seed (gc_talker_of), at its own pitch (x0.8, x1 or x1.25) and vocal-tract size
  //       (formants x0.9, x1 or x1/0.9). The talker says both words of its pair.
  // Any other value, or a non-zero value together with a non-zero test_voice, with word_order 2,
  // or with a teaching phase that does not start and end on a pair boundary, is refused: the
  // session returns not ok before its first step.
  uint32_t talkers = 0;
};
constexpr double kCentreAlpha = 1.0 / 3.0;


// --- Listening to the creature ---------------------------------------------
//
// A held-out classifier is the only honest way to settle whether two
// vocalisations differ, and it is also completely mute about what the baby
// sounds like. This renders the vocal tract to PCM alongside the run so the
// question can be asked with ears as well.
//
// Two properties matter more than the audio quality:
//
//   - It changes nothing. The synthesiser has its own filter state and draws
//     no random numbers, so a recorded creature is bit-identical to the same
//     creature unrecorded. Recording is an observation, not a condition.
//   - It is not what the baby hears itself say. Nothing in this file feeds
//     back into the brain; the creature has no ear on its own larynx (§5.3).
//
// The voice is VowelSource, the same two-formant synthesiser the caregiver
// speaks through — so a recording is a fair rendering of f0, F1, F2 and
// loudness, but not of the third formant or the bandwidths the browser's
// three-resonator version also has. It sounds like the panel, not identical
// to it.
struct VoiceRecorder {
  VoiceRecorder(uint32_t sample_rate, bool with_caregiver)
      : rate(sample_rate), stereo(with_caregiver), larynx(sample_rate) {}

  uint32_t rate;
  // Stereo when there is a caregiver to hear: baby left and caregiver right,
  // so an echo can be heard as the two voices it is — what was said, and what
  // came back. Babbling alone in a quiet room is mono, because the other
  // channel would be nothing but silence.
  bool stereo;
  VowelSource larynx;
  std::vector<float> timeline;
  // The probe windows alone, split by which toy was in view. This is the
  // milestone's listening test — the classifier's 50% has to be audible as
  // "these two piles sound the same" or the number is not believable.
  std::vector<float> probe[2];
  // An Audacity-format label track for the timeline: start, end, text.
  std::string labels;

  void segment(double from, double to, const char* text) {
    char line[96];
    std::snprintf(line, sizeof(line), "%.3f\t%.3f\t%s\n", from, to, text);
    labels += line;
  }

  // One tick of the baby's larynx, and the same tick of the room.
  void tick(const aibaby::VocalParams& v, const float* caregiver, size_t count,
            std::vector<float>* probe_bin) {
    scratch.resize(count);
    // Voicing is a valve: shut, the glottis makes no pulses at all, and an
    // amplitude that has not finished ramping down should not leak through it.
    const float f0 = v.voicing > 0.5f ? float(v.f0) : 0.0f;
    larynx.render(f0, float(v.f1), float(v.f2), float(v.amplitude), scratch.data(), count);
    for (size_t i = 0; i < count; ++i) {
      timeline.push_back(scratch[i]);
      if (stereo) timeline.push_back(caregiver ? caregiver[i] : 0.0f);
    }
    if (probe_bin) probe_bin->insert(probe_bin->end(), scratch.begin(), scratch.end());
  }

  // This trial's probe audio, not yet committed to a pile.
  std::vector<float> pending;
  std::vector<float> scratch;
};


// Peak-normalises one interleaved channel in place. Recording levels here are
// arbitrary — the resonators have whatever gain they have — so a file written
// raw is usually inaudible. `scale` of 0 means "work it out from this buffer";
// passing a shared scale keeps a loudness difference between two files, which
// matters because loudness is one of the features the milestone classifies on.
inline float normalise(std::vector<float>& samples, uint32_t stride, uint32_t offset,
                float scale) {
  if (samples.empty()) return scale;
  if (scale <= 0.0f) {
    float peak = 0.0f;
    for (size_t i = offset; i < samples.size(); i += stride) {
      const float a = std::fabs(samples[i]);
      if (a > peak) peak = a;
    }
    if (peak <= 1e-6f) return 0.0f;
    scale = 0.9f / peak;
  }
  for (size_t i = offset; i < samples.size(); i += stride) samples[i] *= scale;
  return scale;
}


// What a session was asked to leave behind. Empty strings mean "nothing", so
// an experiment that is only being scored pays for none of this.
struct Capture {
  std::string wav;   // path prefix for the recordings
  std::string save;  // path for a snapshot of the creature at the end
  bool wanted() const { return !wav.empty() || !save.empty(); }
};


// Everything a captured session leaves on disk. Failures here are warnings,
// not errors: a run that measured the milestone correctly and then could not
// write a wav has still measured the milestone, and turning that into a red
// experiment would be a lie about what failed.
inline void write_capture(const Capture& cap, VoiceRecorder& rec, uint32_t sample_rate,
                   const aibaby::Brain& brain, const std::vector<uint8_t>& blob) {
  std::string error;

  if (!cap.wav.empty()) {
    const uint32_t channels = rec.stereo ? 2u : 1u;
    const double seconds = double(rec.timeline.size() / channels) / double(sample_rate);
    normalise(rec.timeline, channels, 0, 0.0f);                    // the baby
    if (rec.stereo) normalise(rec.timeline, channels, 1, 0.0f);    // the caregiver
    const std::string session = cap.wav + ".wav";
    if (write_wav(session, rec.timeline, channels, sample_rate, error)) {
      std::printf("  wrote %-28s %6.1f s  %s\n", session.c_str(), seconds,
                  rec.stereo ? "stereo: baby left, caregiver right" : "the baby, alone");
    } else {
      std::printf("  WARNING  %s\n", error.c_str());
    }

    if (!rec.labels.empty()) {
      const std::string labels = cap.wav + ".labels.txt";
      std::ofstream lf(labels, std::ios::trunc);
      if (lf) {
        lf << rec.labels;
        std::printf("  wrote %-28s %6zu segments  (Audacity label track)\n", labels.c_str(),
                    size_t(std::count(rec.labels.begin(), rec.labels.end(), '\n')));
      } else {
        std::printf("  WARNING  cannot write %s\n", labels.c_str());
      }
    }

    // The two piles of probes share one gain. Loudness is one of the features
    // the milestone classifies on, so normalising them separately would erase
    // a real difference — and manufacture the impression of one.
    float peak = 0.0f;
    for (int o = 0; o < 2; ++o) {
      for (float v : rec.probe[o]) {
        const float a = std::fabs(v);
        if (a > peak) peak = a;
      }
    }
    const float scale = peak > 1e-6f ? 0.9f / peak : 0.0f;
    const char* toy[2] = {"ball", "cube"};
    for (int o = 0; o < 2; ++o) {
      if (rec.probe[o].empty()) continue;
      if (scale > 0.0f) normalise(rec.probe[o], 1, 0, scale);
      const std::string path = cap.wav + "." + toy[o] + ".wav";
      if (write_wav(path, rec.probe[o], 1, sample_rate, error)) {
        std::printf("  wrote %-28s %6.1f s  every %s probe, back to back\n", path.c_str(),
                    double(rec.probe[o].size()) / double(sample_rate), toy[o]);
      } else {
        std::printf("  WARNING  %s\n", error.c_str());
      }
    }
  }

  if (!cap.save.empty()) {
    if (save_brain(cap.save, brain, blob, error)) {
      std::printf("  wrote %-28s tick %llu — resume it with --snapshot\n", cap.save.c_str(),
                  (unsigned long long)brain.network().tick());
    } else {
      std::printf("  WARNING  %s\n", error.c_str());
    }
  }
}


// §107 B-SLEEP. A per-thread side channel: while `t_sleep_tap` is set, every
// Session initialised on this thread appends a slot, and sleep_tap() records the
// network tick at which that session is first seen asleep (0 = never). Null, the
// default, changes nothing and costs one branch per tick. Only critbat sets it,
// so no session's signature, behaviour or output depends on it. The six class-B
// drivers call sleep_tap() after their step(); no other loop does.
struct SleepTap {
  std::vector<uint64_t> first;  // per Session, in init order on this thread
};
inline thread_local SleepTap* t_sleep_tap = nullptr;
// PROBE 21, THE CRITICAL PERIOD (ROADMAP "PROBE 21 DRAFT"). Nonzero: every Session
// hatched from a genome on this thread gets `set_ctx_onset_for_test(T)` before its
// first step. 0 (the default) does nothing. Only probe21crit sets it.
inline thread_local uint64_t t_p21_onset = 0;
// PROBE 22, THE ZERO-SUM ROW (ROADMAP "PROBE 22 DRAFT"). Non-negative: every Session
// hatched on this thread gets `set_ctx_zerosum_for_test(rho)` before its first step.
// Negative (the default) does nothing. Only probe22zero sets it.
inline thread_local float t_p22_rho = -1.0f;
// PROBE 24, K-MEANS++ SEEDING (ROADMAP "PROBE 24 DRAFT"). Positive: every Session hatched
// from a genome on this thread gets `set_ctx_kpp_for_test(N)` before its first step.
// 0 (the default) does nothing. Never applied on resume(), so a snapshot cannot carry
// it. Only probe24kpp sets it.
inline thread_local uint32_t t_p24_pool = 0;
// PROBE 25, THE COMMIT TRACE (ROADMAP "PROBE 25 DRAFT"). True: every Session hatched from a
// genome on this thread gets `set_ctx_commit_trace_for_test(true)` (read-only). Never on resume().
inline thread_local bool t_p25_trace = false;
// PROBE 26, DEAD-SLOT REPLACEMENT (ROADMAP "PROBE 26 DRAFT"). Positive: every Session hatched
// from a genome on this thread gets `set_ctx_replace_for_test(m)`. 0 (the default) does
// nothing. Never applied on resume(). Only probe26repl sets it.
inline thread_local uint32_t t_p26_m = 0;
// PROBE 28, CLEAR THE REVIVED SLOT (ROADMAP "PROBE 28 DRAFT"). True: every Session hatched from
// a genome on this thread gets `set_ctx_replace_clear_for_test(true)`; it acts only inside
// probe 26's replacement. Never applied on resume(). Only probe28clear sets it.
inline thread_local bool t_p28_clear = false;
// §115 STEP 3, REPLACEMENTS PER CREATURE (ROADMAP "§115 STEP 3 REGISTERED"). Non-null: every
// Session on this thread adds its network's ctx_repl_n() here as it is destroyed. Read-only;
// the brain is unchanged. Only s115bat sets it.
inline thread_local uint32_t* t_s115_repl = nullptr;
// PROBE 29 (ROADMAP "PROBE 29 DRAFT"). Non-null: every Session on this thread appends one record
// of its network's ear-index counters here as it is destroyed, in destruction order. Read-only;
// the brain is unchanged. Only probe29idle sets it.
struct P29Rec {
  uint64_t events = 0, first_event = 0;
  uint32_t won[2] = {}, runmax[2] = {}, slot_n[2] = {}, repl = 0, slots = 0;
  uint64_t rival_n = 0, rival_full = 0;  // PROBE 32: RPCCL pushes, and those with p = 1
  double rival_psum = 0.0;               // PROBE 32: sum of p over the pushes
};
// PROBE 32 (ROADMAP "PROBE 32 DRAFT"). true: every Session hatched from a genome on this thread
// gets set_ctx_rival_for_test(true). Only probe32push sets it.
inline thread_local bool t_p32_rival = false;
inline thread_local std::vector<P29Rec>* t_p29 = nullptr;
// PROBE 30 stage A (ROADMAP "PROBE 30 DRAFT"). t_p30_m > 0: every Session hatched from a genome
// on this thread gets set_ctx_gate_record_for_test(t_p30_m) (instrument only). t_p30 non-null:
// each Session appends its gate records as it is destroyed, in the same order as t_p29. Only
// probe30gate sets them.
inline thread_local uint32_t t_p30_m = 0;
inline thread_local std::vector<std::vector<aibaby::CtxGateRec>>* t_p30 = nullptr;
// PROBE 33 (ROADMAP "PROBE 33 DRAFT"), the own-voice hold. t_p33_listen > 0: every Session
// hatched from a genome on this thread gets set_ctx_listen_for_test(t_p33_listen) (1 = record,
// the creature unchanged; 2 = the per-tick read on the listening copy), and init() FAILS if the
// kernel refuses the genome, so no row can run silently without the switch. t_p33_quiet: the
// vacuity hook (every tick counted quiet). t_p33 non-null: each Session appends one record as
// it is destroyed, in destruction order. Never on resume(). Only probe33listen sets them.
// PROBE 34 (ROADMAP "PROBE 34 DRAFT") also sets t_p33_listen 3 (the read on the own-voice
// copy) and t_p34_self, mode 3's vacuity hook (every tick counted self-heard).
struct P33Rec {
  uint32_t mode = 0, guard = 0;
  aibaby::CtxListenCounts k;
  uint32_t repl = 0;  // probe 26's replacements (REPL) in this session
  uint64_t fs = 0;    // the fixed share's cash-ins (DNA v86)
  double gap = 0.0;   // ctx_listen_gap() at the end
};
inline thread_local uint32_t t_p33_listen = 0;
inline thread_local bool t_p33_quiet = false;
inline thread_local bool t_p34_self = false;
inline thread_local std::vector<P33Rec>* t_p33 = nullptr;

struct Session {
  std::vector<uint8_t> memory;
  aibaby::Brain brain;
  aibaby::Dna dna;
  int32_t sleep_slot = -1;  // §107 B-SLEEP: this session's slot in t_sleep_tap

  Session() = default;
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  ~Session() {
    if (t_s115_repl) *t_s115_repl += brain.network().ctx_repl_n();
    if (t_p29) {
      const aibaby::Network& n = brain.network();
      P29Rec r;
      r.events = n.context_events();
      r.first_event = n.ctx_repl_first_event();
      r.repl = n.ctx_repl_n();
      r.slots = dna.header().exploration.context_slots;
      for (uint32_t c = 0; c < 2; ++c) {
        r.won[c] = n.ctx_won_n(c);
        r.runmax[c] = n.ctx_repl_runmax(c);
        r.slot_n[c] = n.ctx_repl_slot_n(c);
      }
      r.rival_n = n.ctx_rival_n();
      r.rival_full = n.ctx_rival_full_n();
      r.rival_psum = n.ctx_rival_psum();
      t_p29->push_back(r);
    }
    if (t_p30) t_p30->push_back(brain.network().ctx_gate_recs());
    if (t_p33) {
      const aibaby::Network& n = brain.network();
      P33Rec r;
      r.mode = n.ctx_listen_mode();
      r.guard = n.ctx_listen_guard();
      r.k = n.ctx_listen_counts();
      r.repl = n.ctx_repl_n();
      r.fs = n.ctx_fs_n();
      r.gap = n.ctx_listen_gap();
      t_p33->push_back(r);
    }
  }

  bool init(const std::vector<uint8_t>& blob, std::string& error) {
    const aibaby::DnaStatus ds = dna.load(blob.data(), blob.size());
    if (ds != aibaby::DnaStatus::kOk) {
      error = std::string("genome rejected: ") + aibaby::dna_status_string(ds);
      return false;
    }
    memory.assign(aibaby::Brain::required_bytes(dna), 0);
    const aibaby::BrainStatus bs =
        brain.init(blob.data(), blob.size(), memory.data(), memory.size());
    if (bs != aibaby::BrainStatus::kOk) {
      error = "brain init failed (" + std::to_string(int(bs)) + ")";
      return false;
    }
    // The live path prints this in its startup banner; an experiment used to
    // hatch in silence. An over-subscribed genome is exactly the kind of thing
    // that shows up as a plausible failed result rather than as an error — and
    // a dropped *reverse* entry is the worst kind, because that synapse still
    // depresses and can never potentiate again.
    const aibaby::Network& net = brain.network();
    if (net.dropped_synapses() > 0 || net.dropped_reverse() > 0) {
      std::printf("  WARNING  %u synapses and %u reverse entries dropped — this is not\n"
                  "           the brain the genome describes. Raise max_out_degree on:\n",
                  net.dropped_synapses(), net.dropped_reverse());
      for (uint32_t m = 0; m < net.module_count(); ++m) {
        const uint32_t fwd = net.dropped_synapses(m);
        const uint32_t rev = net.dropped_reverse(m);
        if (fwd == 0 && rev == 0) continue;
        std::printf("           %-12s cap %u — %u outgoing, %u incoming lost\n",
                    net.module_dna(m).name, net.module_dna(m).max_out_degree, fwd, rev);
      }
    }
    if (t_sleep_tap) {
      sleep_slot = int32_t(t_sleep_tap->first.size());
      t_sleep_tap->first.push_back(0);
    }
    if (t_p21_onset > 0) brain.network().set_ctx_onset_for_test(t_p21_onset);
    if (t_p22_rho >= 0.0f) brain.network().set_ctx_zerosum_for_test(aibaby::Scalar(t_p22_rho));
    if (t_p24_pool > 0) brain.network().set_ctx_kpp_for_test(t_p24_pool);
    if (t_p25_trace) brain.network().set_ctx_commit_trace_for_test(true);
    if (t_p26_m > 0) brain.network().set_ctx_replace_for_test(t_p26_m);
    if (t_p28_clear) brain.network().set_ctx_replace_clear_for_test(true);
    if (t_p30_m > 0) brain.network().set_ctx_gate_record_for_test(t_p30_m);
    if (t_p32_rival) brain.network().set_ctx_rival_for_test(true);
    if (t_p33_listen > 0) {
      if (!brain.network().set_ctx_listen_for_test(t_p33_listen)) {
        error = "probe 33: the listening switch refused this genome";
        return false;
      }
      if (t_p33_quiet) brain.network().set_ctx_listen_force_quiet_for_test(true);
      if (t_p34_self) brain.network().set_ctx_listen_force_self_for_test(true);
    }
    return true;
  }

  // Hatch from a snapshot instead of from birth (§8). `snap` must outlive the
  // session: the genome the brain runs on is the one embedded in those bytes.
  bool resume(const std::vector<uint8_t>& snap, std::string& error) {
    const void* blob = nullptr;
    size_t blob_size = 0;
    aibaby::SnapshotStatus s =
        aibaby::snapshot_genome(snap.data(), snap.size(), &blob, &blob_size);
    if (s != aibaby::SnapshotStatus::kOk) {
      error = std::string("snapshot: ") + aibaby::snapshot_status_string(s);
      return false;
    }
    const aibaby::DnaStatus ds = dna.load(blob, blob_size);
    if (ds != aibaby::DnaStatus::kOk) {
      error = std::string("genome in snapshot rejected: ") + aibaby::dna_status_string(ds);
      return false;
    }
    memory.assign(aibaby::Brain::required_bytes(dna), 0);
    s = aibaby::load_snapshot(brain, snap.data(), snap.size(), memory.data(), memory.size());
    if (s != aibaby::SnapshotStatus::kOk) {
      error = std::string("snapshot: ") + aibaby::snapshot_status_string(s);
      return false;
    }
    return true;
  }
};

// PROBE 10 (exploration, read-only): a per-tick tap on the drivers that call
// sleep_tap(). Off unless a probe sets it on its own thread. Per session (a new one
// starts when the network's tick goes back): a running FNV-1a over each tick's spike
// list, checkpointed every kP10Block ticks; the index's occupancy (ticks present, per
// slot); and the last value of the shared and factored cash-in counters.
constexpr uint64_t kP10Block = 1000;
struct P10Sess {
  uint64_t fnv = 1469598103934665603ull;
  std::vector<uint64_t> ck;  // the running hash at the end of each block
  uint64_t last = 0, ticks = 0, present = 0, occ[2] = {0, 0};
  uint64_t shared_n = 0, fac_n = 0;
  // PROBE 11, read-only: the centred branch's counters, the running mean's spread
  // (sampled at block ends), and the active slot's dwell (runs closed by a switch
  // or by the index going absent; the run open at session end is not counted).
  uint64_t cen_n = 0, cen_clamp_s = 0, cen_clamp_r = 0;
  uint32_t ubar_live = 0;
  double ubar_rms = 0.0;
  uint32_t last_a = UINT32_MAX;
  uint64_t run = 0, runs_short = 0, runs_long = 0, ticks_runs = 0, ticks_long = 0;
  // PROBE 11's S0 hook: a centred cash-in ran before alpha could be set to 0.
  bool alpha_late = false;
  uint64_t cen_seen = 0;
  // PROBE 13, read-only: the leak's call count, the rows' difference RMS (sampled at
  // block ends, so the last value is the session's end to within a block), and the
  // S0 hook's flag: a leak call ran before lambda could be set to 0.
  uint64_t leak_n = 0, leak_seen = 0, fac_cs = 0, fac_cr = 0;
  double row_diff = 0.0;
  bool lambda_late = false;
  // PROBE 16, read-only: the evidence-gated split's cash-in count, its gain g at each
  // block end (only under pad 7), and the S0 hook's flag: a pad-7 cash-in ran before
  // the forced gain was written.
  uint64_t eb_n = 0, eb_seen = 0;
  std::vector<float> eb_g;
  bool force_late = false;
  float eb_force = -1.0f;  // PROBE 17: ctx_eb_force() at the last tick
  uint64_t fs_n = 0;       // DNA v86: the fixed row share's cash-ins (pad 8)
  // PROBE 20, read-only (only while t_p20 is set): S1's running sums of the reward each
  // cash-in received, by active slot, and per block end the S1 value (eta^2) and S2's two
  // split-half energies (spec, shared) of the eb accumulators.
  uint64_t pe_last = 0, s1_cnt[2] = {0, 0};
  double s1_sum[2] = {0.0, 0.0}, s1_sq = 0.0;
  std::vector<double> s1_eta, s2_spec, s2_shared;
  // PROBE 21, read-only: the onset this network carries and its two counters, as of
  // the last tick (ticks whose presence the gate held false; ticks present at or
  // after the onset).
  uint64_t p21_onset = 0, p21_gated = 0, p21_after = 0;
  // PROBE 22, read-only: whether the zero-sum switch is on and its rho, as of the last
  // tick; its cash-in and clamp counters; and the largest |sum of a neuron's rows| seen
  // at any block end.
  bool zs_on = false;
  float zs_rho = -1.0f;
  uint64_t zs_n = 0, zs_cs = 0, zs_cr = 0;
  double zs_sum_max = 0.0;
};

// PROBE 20. S2's energies from probe 16's accumulators ([i][half][slot] sums and
// counts). Per neuron with every (half, slot) cell filled: m_h,c the mean step,
// s_h = mean over slots (the shared part), d_h,c = m_h,c - s_h (the specific part).
// spec = sum_i sum_c d_even,c * d_odd,c and shared = S * sum_i s_even * s_odd: split-half
// products, so independent noise in the halves averages out of both. Returns the
// number of neurons that contributed.
inline uint32_t p20_energy(const double* sum, const uint32_t* cnt, uint32_t cap, uint32_t S,
                           double& spec, double& shared) {
  spec = shared = 0.0;
  if (!sum || !cnt || S < 2u || S > 8u) return 0;
  uint32_t used = 0;
  for (uint32_t i = 0; i < cap; ++i) {
    double m[2][8];
    double s[2] = {0.0, 0.0};
    bool full = true;
    for (uint32_t h = 0; h < 2 && full; ++h)
      for (uint32_t c = 0; c < S; ++c) {
        const size_t k = (size_t(i) * 2 + h) * S + c;
        if (cnt[k] == 0) {
          full = false;
          break;
        }
        m[h][c] = sum[k] / double(cnt[k]);
        s[h] += m[h][c];
      }
    if (!full) continue;
    s[0] /= double(S);
    s[1] /= double(S);
    for (uint32_t c = 0; c < S; ++c) spec += (m[0][c] - s[0]) * (m[1][c] - s[1]);
    shared += double(S) * s[0] * s[1];
    ++used;
  }
  return used;
}
// S2 = spec / (|spec| + |shared|), in [-1, 1]; NaN only when both are exactly 0. Where
// both parts are positive it equals the draft's spec+ / (spec+ + shared+). The draft's
// clipped form left a quarter of the smoke's sessions undefined and pinned many at
// exactly 0 or 1 whenever one noisy split-half product dipped below 0 (ROADMAP
// "PROBE 20 BUILT"); this one is continuous there.
inline double p20_s2(double spec, double shared) {
  const double d = std::fabs(spec) + std::fabs(shared);
  return d > 0.0 ? spec / d : std::numeric_limits<double>::quiet_NaN();
}
struct P10Tap {
  std::vector<P10Sess> s;
};
inline thread_local P10Tap* t_p10_tap = nullptr;
// PROBE 11. The S0 cell only: freeze the centred branch's running mean at 0.
inline thread_local bool t_p11_alpha0 = false;
// PROBE 13. The S0 cell only: set the difference leak's lambda to 0.
inline thread_local bool t_p13_lambda0 = false;
// PROBE 16. The S0 cells only: a value in [0, 1] forces the split's gain; negative
// (the default) leaves the creature's own estimate.
inline thread_local float t_p16_force = -1.0f;
// PROBE 20. Read-only: S1's sums every cash-in and S1/S2 samples every block end.
inline thread_local bool t_p20 = false;
constexpr uint64_t kP11DwellMax = 6000;  // 1/10 of the mean's 60 s, in 1 ms ticks
inline void p10_tick_into(P10Tap& t, const Session& se) {
  const aibaby::Network& n = se.brain.network();
  const uint64_t now = n.tick();
  if (t.s.empty() || now <= t.s.back().last) t.s.emplace_back();
  P10Sess& p = t.s.back();
  p.last = now;
  p.p21_onset = n.ctx_onset();
  p.p21_gated = n.ctx_onset_gated();
  p.p21_after = n.ctx_onset_after();
  p.zs_on = n.ctx_zerosum();
  p.zs_rho = float(n.ctx_zs_rho());
  p.zs_n = n.ctx_zs_n();
  p.zs_cs = n.ctx_zs_clamp_shared();
  p.zs_cr = n.ctx_zs_clamp_row();
  const auto mix = [&p](uint32_t x) {
    for (int b = 0; b < 4; ++b) {
      p.fnv ^= (x >> (8 * b)) & 0xFFu;
      p.fnv *= 1099511628211ull;
    }
  };
  const uint32_t c = n.spike_count();
  const uint32_t* sp = n.spikes();
  mix(c);
  for (uint32_t k = 0; k < c; ++k) mix(sp[k]);
  ++p.ticks;
  if (n.context_present()) {
    ++p.present;
    const uint32_t a = n.active_context();
    if (a < 2u) ++p.occ[a];
  }
  p.shared_n = n.ctx_shared_n();
  p.fac_n = n.ctx_fac_n();
  // PROBE 11. The dwell of the active slot.
  const uint32_t a2 = n.context_present() ? n.active_context() : UINT32_MAX;
  if (a2 != p.last_a) {
    if (p.last_a != UINT32_MAX && p.run > 0) {
      if (p.run <= kP11DwellMax) {
        ++p.runs_short;
      } else {
        ++p.runs_long;
        p.ticks_long += p.run;
      }
      p.ticks_runs += p.run;
    }
    p.run = 0;
    p.last_a = a2;
  }
  if (a2 != UINT32_MAX) ++p.run;
  // PROBE 11's S0 hook, the one write: alpha 0 on the S0 cell's network, checked
  // every tick because a new network starts at the probe constant. A centred
  // cash-in counted before the write means the cell is not the frozen branch.
  if (t_p11_alpha0) {
    aibaby::Network& w = const_cast<aibaby::Network&>(n);
    if (w.ctx_cen_alpha() != aibaby::Scalar(0)) {
      if (w.ctx_cen_n() != p.cen_seen) p.alpha_late = true;
      w.set_ctx_cen_alpha_for_test(aibaby::Scalar(0));
    }
  }
  p.cen_seen = n.ctx_cen_n();
  p.cen_n = n.ctx_cen_n();
  p.cen_clamp_s = n.ctx_cen_clamp_shared();
  p.cen_clamp_r = n.ctx_cen_clamp_row();
  // PROBE 13's S0 hook, the same shape as probe 11's: lambda 0 on the S0 cell.
  if (t_p13_lambda0) {
    aibaby::Network& w = const_cast<aibaby::Network&>(n);
    if (w.ctx_leak_lambda() != aibaby::Scalar(0)) {
      if (w.ctx_leak_n() != p.leak_seen) p.lambda_late = true;
      w.set_ctx_leak_lambda_for_test(aibaby::Scalar(0));
    }
  }
  p.leak_seen = n.ctx_leak_n();
  p.leak_n = n.ctx_leak_n();
  p.fac_cs = n.ctx_fac_clamp_shared();
  p.fac_cr = n.ctx_fac_clamp_row();
  // PROBE 16's S0 hook, the same shape as probe 13's: the forced gain on the S0 cells.
  if (t_p16_force >= 0.0f) {
    aibaby::Network& w = const_cast<aibaby::Network&>(n);
    if (w.ctx_eb_force() != aibaby::Scalar(t_p16_force)) {
      if (w.ctx_eb_n() != p.eb_seen) p.force_late = true;
      w.set_ctx_eb_force_for_test(aibaby::Scalar(t_p16_force));
    }
  }
  p.eb_seen = n.ctx_eb_n();
  p.eb_n = n.ctx_eb_n();
  p.fs_n = n.ctx_fs_n();
  p.eb_force = float(n.ctx_eb_force());  // PROBE 17: the forced value, read back
  if (p.ticks % kP10Block == 0 && n.ctx_eb()) p.eb_g.push_back(float(n.ctx_eb_g()));
  // PROBE 20, read-only. A cash-in is a new plasticity event; the reward it used is
  // the brain's effective reward (neuromod is off in the shipped genome, so that one
  // scalar is what apply_reward received).
  if (t_p20) {
    const uint64_t pe = se.brain.plasticity_events();
    if (pe != p.pe_last) {
      p.pe_last = pe;
      if (n.context_present() && n.active_context() < 2u) {
        const double r = double(se.brain.reward().effective);
        const uint32_t a = n.active_context();
        p.s1_sum[a] += r;
        ++p.s1_cnt[a];
        p.s1_sq += r * r;
      }
    }
    if (p.ticks % kP10Block == 0) {
      const double N = double(p.s1_cnt[0] + p.s1_cnt[1]);
      double eta = std::numeric_limits<double>::quiet_NaN();
      if (p.s1_cnt[0] > 0 && p.s1_cnt[1] > 0) {
        const double m = (p.s1_sum[0] + p.s1_sum[1]) / N;
        const double sst = p.s1_sq - N * m * m;
        double ssb = 0.0;
        for (int c = 0; c < 2; ++c) {
          const double mc = p.s1_sum[c] / double(p.s1_cnt[c]);
          ssb += double(p.s1_cnt[c]) * (mc - m) * (mc - m);
        }
        if (sst > 0.0) eta = ssb / sst;
      }
      p.s1_eta.push_back(eta);
      double sp = 0.0, sh = 0.0;
      if (n.ctx_eb())
        p20_energy(n.ctx_eb_sums(), n.ctx_eb_cnts(), n.total_capacity(), n.context_slots(), sp,
                   sh);
      p.s2_spec.push_back(sp);
      p.s2_shared.push_back(sh);
    }
  }
  if (p.ticks % kP10Block == 0) {
    p.ck.push_back(p.fnv);
    if (n.context_slots() >= 2) p.row_diff = n.ctx_row_diff_rms();
    if (n.ctx_zerosum()) p.zs_sum_max = std::max(p.zs_sum_max, n.ctx_row_sum_max());
    if (n.ctx_centred()) {
      p.ubar_live = n.ctx_ubar_live();
      p.ubar_rms = n.ctx_ubar_rms();
    }
  }
}
inline void p10_tick(const Session& se) { p10_tick_into(*t_p10_tap, se); }

// §107 B-SLEEP: call after step(). A session resumed from a snapshot has no slot.
inline void sleep_tap(const Session& s) {
  if (t_p10_tap) p10_tick(s);
  if (!t_sleep_tap || s.sleep_slot < 0) return;
  uint64_t& f = t_sleep_tap->first[size_t(s.sleep_slot)];
  if (f == 0 && s.brain.asleep()) f = s.brain.network().tick();
}


// --- M2: does the baby discriminate an object from an empty field? ---------

// Coarse population binning of a module's spikes over a trial. Binning rather
// than one feature per neuron is what keeps the classifier honest: 400 raw
// counts against 50 training trials would let a linear readout memorise the
// noise, and the accuracy it reported would be about the classifier rather
// than about the baby.
constexpr uint32_t kFeatureBins = 32;


// A held-out linear readout: standardise each dimension on the training set,
// then take the nearest class centroid. No hyperparameters, nothing to tune,
// and nothing that can be quietly fitted to the test half.
//
// It is deliberately the weakest classifier that could work. The claim being
// made is about the brain, so any capacity in the readout is capacity that
// belongs to the wrong side of the question.
inline double holdout_accuracy(const std::vector<std::vector<double>>& x,
                        const std::vector<int>& y, size_t train_count) {
  if (x.empty() || train_count == 0 || train_count >= x.size()) return 0.0;
  // This is a TWO-class classifier and it indexes a size-2 array with the
  // label. A stray 2 walks off the end of `centroid` and corrupts the heap —
  // which is not hypothetical: a four-word session handed this 0..3 and the
  // crash surfaced inside free(), three frames away from the cause. Refusing
  // is the only safe answer; silently clamping would score a four-way problem
  // as a two-way one and report a number.
  for (int label : y) {
    if (label != 0 && label != 1) return 0.0;
  }
  const size_t dims = x[0].size();

  std::vector<double> mean(dims, 0.0), sd(dims, 0.0);
  for (size_t i = 0; i < train_count; ++i) {
    for (size_t d = 0; d < dims; ++d) mean[d] += x[i][d];
  }
  for (size_t d = 0; d < dims; ++d) mean[d] /= double(train_count);
  for (size_t i = 0; i < train_count; ++i) {
    for (size_t d = 0; d < dims; ++d) {
      const double dev = x[i][d] - mean[d];
      sd[d] += dev * dev;
    }
  }
  for (size_t d = 0; d < dims; ++d) {
    sd[d] = std::sqrt(sd[d] / double(train_count));
    if (sd[d] < 1e-9) sd[d] = 1e-9;
  }

  std::vector<double> centroid[2] = {std::vector<double>(dims, 0.0),
                                     std::vector<double>(dims, 0.0)};
  size_t n[2] = {0, 0};
  for (size_t i = 0; i < train_count; ++i) {
    const int c = y[i];
    ++n[c];
    for (size_t d = 0; d < dims; ++d) centroid[c][d] += (x[i][d] - mean[d]) / sd[d];
  }
  if (n[0] == 0 || n[1] == 0) return 0.0;
  for (int c = 0; c < 2; ++c) {
    for (size_t d = 0; d < dims; ++d) centroid[c][d] /= double(n[c]);
  }

  size_t correct = 0, total = 0;
  for (size_t i = train_count; i < x.size(); ++i) {
    double dist[2] = {0.0, 0.0};
    for (size_t d = 0; d < dims; ++d) {
      const double z = (x[i][d] - mean[d]) / sd[d];
      for (int c = 0; c < 2; ++c) {
        const double dev = z - centroid[c][d];
        dist[c] += dev * dev;
      }
    }
    const int guess = dist[1] < dist[0] ? 1 : 0;
    if (guess == y[i]) ++correct;
    ++total;
  }
  return total ? double(correct) / double(total) : 0.0;
}


// Nearest centroid by *correlation*, for population codes the z-scored
// classifier above cannot read.
//
// `holdout_accuracy` trains on the first half of the trials and tests on the
// second. That is only clean if the creature is stationary across the session,
// and this one is not: per-module homeostasis retunes gains as it runs. If a
// module's mean drifts between the two halves, every test trial can land on
// the same side of both training centroids, the guess never changes, and
// against m3probe's alternating labels a constant guess scores exactly 0.500 —
// which is indistinguishable from "this module carries nothing". Four
// creatures in a density sweep once read exactly 0.500 on `vocal`, and the
// odds of that being real chance are about 4e-5.
//
// Splitting by alternating *pairs* keeps the two classes balanced within each
// fold while spreading both folds across the whole session, so a slow drift
// hits train and test equally instead of separating them.
// Correlation between the classifier's guess and the trial's position in the
// test fold, using the identical classifier `holdout_accuracy` runs.
//
// This is the check that catches drift, and the reason it has to exist is a
// small proof. m3probe alternates its labels 0,1,0,1,..., so consider any
// classifier whose decision is a monotone function of trial index — it guesses
// class 0 for the first m test trials and class 1 for the remaining n-m. Half
// of the first stretch is genuinely class 0, so it gets m/2; half of the second
// is genuinely class 1, so it gets (n-m)/2. The total is n/2 for *every* m.
//
// A classifier reading nothing but session time therefore scores exactly 0.500,
// and it does so robustly rather than by luck. It is not a constant guess, so
// checking whether the guess ever changes does not catch it. Eight creatures in
// a row printed exactly 0.500 on `vocal` before this was understood; intrinsic
// plasticity runs on vocal, so its excitability adapts monotonically across a
// session and the per-neuron classifier locks onto that instead of the label.
inline double holdout_guess_time_corr(const std::vector<std::vector<double>>& x,
                                      const std::vector<int>& y, size_t train_count) {
  if (x.empty() || train_count == 0 || train_count >= x.size()) return -1.0;
  const size_t dims = x[0].size();
  std::vector<double> mean(dims, 0.0), sd(dims, 0.0);
  for (size_t i = 0; i < train_count; ++i) {
    for (size_t d = 0; d < dims; ++d) mean[d] += x[i][d];
  }
  for (size_t d = 0; d < dims; ++d) mean[d] /= double(train_count);
  for (size_t i = 0; i < train_count; ++i) {
    for (size_t d = 0; d < dims; ++d) {
      const double dev = x[i][d] - mean[d];
      sd[d] += dev * dev;
    }
  }
  for (size_t d = 0; d < dims; ++d) {
    sd[d] = std::sqrt(sd[d] / double(train_count));
    if (sd[d] < 1e-9) sd[d] = 1e-9;
  }
  std::vector<double> centroid[2] = {std::vector<double>(dims, 0.0),
                                     std::vector<double>(dims, 0.0)};
  size_t n[2] = {0, 0};
  for (size_t i = 0; i < train_count; ++i) {
    const int c = y[i];
    ++n[c];
    for (size_t d = 0; d < dims; ++d) centroid[c][d] += (x[i][d] - mean[d]) / sd[d];
  }
  if (n[0] == 0 || n[1] == 0) return -1.0;
  for (int c = 0; c < 2; ++c) {
    for (size_t d = 0; d < dims; ++d) centroid[c][d] /= double(n[c]);
  }
  std::vector<double> guess, pos;
  for (size_t i = train_count; i < x.size(); ++i) {
    double dist[2] = {0.0, 0.0};
    for (size_t d = 0; d < dims; ++d) {
      const double z = (x[i][d] - mean[d]) / sd[d];
      for (int c = 0; c < 2; ++c) {
        const double dev = z - centroid[c][d];
        dist[c] += dev * dev;
      }
    }
    guess.push_back(dist[1] < dist[0] ? 1.0 : 0.0);
    pos.push_back(double(i - train_count));
  }
  if (guess.size() < 2) return -1.0;
  double mg = 0.0, mp = 0.0;
  for (size_t i = 0; i < guess.size(); ++i) {
    mg += guess[i];
    mp += pos[i];
  }
  mg /= double(guess.size());
  mp /= double(pos.size());
  double num = 0.0, dg = 0.0, dp = 0.0;
  for (size_t i = 0; i < guess.size(); ++i) {
    const double a = guess[i] - mg, b = pos[i] - mp;
    num += a * b;
    dg += a * a;
    dp += b * b;
  }
  // A constant guess has no variance to correlate; report it as fully
  // time-locked, because it is just as much "not a score" as drift is.
  if (dg < 1e-12) return 1.0;
  if (dp < 1e-12) return -1.0;
  return num / std::sqrt(dg * dp);
}

inline void interleave_pairs(const std::vector<std::vector<double>>& x,
                             const std::vector<int>& y,
                             std::vector<std::vector<double>>& xo,
                             std::vector<int>& yo, size_t& train_count) {
  xo.clear();
  yo.clear();
  train_count = 0;
  for (int pass = 0; pass < 2; ++pass) {
    for (size_t i = 0; i < x.size() && i < y.size(); ++i) {
      if (int((i / 2) % 2) != pass) continue;
      xo.push_back(x[i]);
      yo.push_back(y[i]);
    }
    if (pass == 0) train_count = xo.size();
  }
}

// `holdout_accuracy` divides every dimension by its own training standard
// deviation, floored at 1e-9. On a dense module that is the right thing. On a
// sparse one it is a trap: a neuron that fired in one training probe out of
// forty-six has a tiny but non-zero sd, so its noise is amplified by orders of
// magnitude, and with a thousand such dimensions the distance is decided
// entirely by rare accidents. That penalty falls hardest on exactly the codes a
// hippocampus is built to produce, and the vision positive control cannot catch
// it because vision is dense.
//
// This one compares shapes rather than scaled distances, so silent neurons
// contribute nothing instead of contributing noise.
// --- partitions that do NOT get to see the labels --------------------------
//
// `holdout_accuracy` fits its centroids WITH the word labels: it is the
// ceiling, the best a linear readout of this population could do. What DNA v52
// actually runs is a FIXED cut of the same population, and what a
// lateral-competition build would run is an UNSUPERVISED one. The three are
// scored here on identical features and an identical split, so the only thing
// that changes between the numbers is who may see the labels and how the
// boundary is drawn.
//
// In all three the cluster-to-word map comes from the TRAIN half and is applied
// to the test half, exactly as the supervised centroids are. Choosing the map
// with train labels is not leakage -- an index only has to be CONSISTENT, and
// naming which slice is which is one bit that the creature's reward would
// supply for free.

// Best of the two cluster-to-word assignments, measured on the rows given.
inline double assign_accuracy(const std::vector<int>& cluster,
                              const std::vector<int>& y, size_t from, size_t to) {
  if (to <= from) return 0.0;
  size_t agree = 0;
  for (size_t i = from; i < to; ++i) {
    if (cluster[i] == y[i]) ++agree;
  }
  const size_t n = to - from;
  const size_t other = n - agree;
  return double(agree > other ? agree : other) / double(n);
}

// DNA v52's rule, exactly: cut the ordered feature vector into two equal
// contiguous halves and take whichever has the larger mean.
//
// NOT standardised, because v52 compares raw mean rates and standardising would
// be measuring a different rule. And note what this is an upper bound on: v52
// argmaxes EVERY TICK and its `p` is the share of ticks that agree, where this
// argmaxes the bin average once. Averaging before the argmax removes noise the
// live rule has to live with, so a gap between this and `ctxself`'s p is the
// per-tick noise rather than the cut.
inline double fixedcut_accuracy(const std::vector<std::vector<double>>& x,
                                const std::vector<int>& y, size_t train_count) {
  if (x.empty() || train_count == 0 || train_count >= x.size()) return 0.0;
  const size_t dims = x[0].size();
  if (dims < 2) return 0.0;
  const size_t mid = dims / 2;
  std::vector<int> cluster(x.size(), 0);
  for (size_t i = 0; i < x.size(); ++i) {
    double a = 0.0, b = 0.0;
    for (size_t d = 0; d < mid; ++d) a += x[i][d];
    for (size_t d = mid; d < dims; ++d) b += x[i][d];
    a /= double(mid);
    b /= double(dims - mid);
    cluster[i] = b > a ? 1 : 0;
  }
  // Which half means which word is fixed on the train rows, then applied.
  const double train_direct = assign_accuracy(cluster, y, 0, train_count);
  size_t agree = 0;
  for (size_t i = 0; i < train_count; ++i) if (cluster[i] == y[i]) ++agree;
  const bool flip = double(agree) / double(train_count) < 0.5;
  (void)train_direct;
  size_t hit = 0;
  for (size_t i = train_count; i < x.size(); ++i) {
    const int pred = flip ? 1 - cluster[i] : cluster[i];
    if (pred == y[i]) ++hit;
  }
  return double(hit) / double(x.size() - train_count);
}

// ONLINE competitive learning -- MacQueen's k-means, one pass, no restarts.
//
// THIS IS THE ONE THE CREATURE COULD ACTUALLY RUN, and the reason it exists is
// that `kmeans_accuracy` below is BATCH with EIGHT RESTARTS scored by inertia.
// A creature has one pass through its life and cannot restart it. Every gap
// between a proxy and a behaviour in this project has been of that shape, so
// the weaker rule is measured rather than assumed equivalent.
//
// The learning rate is 1/(wins) -- MacQueen's, which makes each prototype the
// running mean of what it has won. No constant is guessed: see the note in this
// project's own record about four guessed constants costing a run each.
//
// INIT IS THE WHOLE DIFFICULTY AND THIS FUNCTION MEASURES IT RATHER THAN
// SUFFERING IT. The first version seeded the two prototypes from the first two
// training rows, and that is a COIN FLIP BY CONSTRUCTION: with balanced labels
// those two rows are the same word about half the time, both prototypes start
// inside one cluster, and the loser never wins anything. It read 2 of 9
// creatures at 1.000 and the other 7 at chance -- bimodal, which is a dead unit
// and not a fact about competitive learning.
//
// So the prototypes are seeded from two RANDOM distinct training rows, the
// caller runs many draws, and what gets reported is the DISTRIBUTION: how often
// a single pass finds the split, not whether one particular pass did. That is
// also the quantity that maps onto the creature, where "how often" is "do the
// competing units differentiate" -- a question its lateral competition (v32)
// and per-module homeostasis exist to answer, and which more units make easier.
//
// Still one pass, still no restarts, still no labels, and the learning rate is
// MacQueen's 1/wins so no constant is guessed.
inline double online_competitive_accuracy(const std::vector<std::vector<double>>& x,
                                          const std::vector<int>& y, size_t train_count,
                                          bool standardise, double* busiest,
                                          uint64_t seed, bool conscience,
                                          bool zero_init = false, int rate_mode = 0,
                                          double drift = 0.0) {
  if (busiest) *busiest = 1.0;
  if (x.empty() || train_count < 4 || train_count >= x.size()) return 0.0;
  const size_t dims = x[0].size();
  if (dims == 0) return 0.0;
  std::vector<std::vector<double>> z = x;
  if (standardise) {
    std::vector<double> mean(dims, 0.0), sd(dims, 0.0);
    for (size_t i = 0; i < train_count; ++i)
      for (size_t d = 0; d < dims; ++d) mean[d] += x[i][d];
    for (size_t d = 0; d < dims; ++d) mean[d] /= double(train_count);
    for (size_t i = 0; i < train_count; ++i)
      for (size_t d = 0; d < dims; ++d) {
        const double dev = x[i][d] - mean[d];
        sd[d] += dev * dev;
      }
    for (size_t d = 0; d < dims; ++d) {
      sd[d] = std::sqrt(sd[d] / double(train_count));
      if (sd[d] < 1e-9) sd[d] = 1e-9;
    }
    for (size_t i = 0; i < z.size(); ++i)
      for (size_t d = 0; d < dims; ++d) z[i][d] = (x[i][d] - mean[d]) / sd[d];
  }
  // Synthetic DRIFT, for pricing a learning rate against the defect `ctxself`
  // measured: with frozen prototypes the index decays across a session in the
  // arm whose voice changes (0.697 -> 0.663) and is FLAT in the arm whose voice
  // does not (0.763 -> 0.764). A read-only probe cannot produce that on its own,
  // so it is injected here at a known size and the rules are compared as a
  // ROBUSTNESS CURVE rather than at one guessed magnitude.
  //
  // The direction is random and fixed per run -- neutral, favouring no rule --
  // and the size is in units of the data's own within-dimension SD, ramped
  // linearly across the rows so late rows sit `drift` SDs from early ones.
  aibaby::Rng rng;
  rng.seed(seed);
  if (drift > 0.0 && z.size() > 1) {
    std::vector<double> dir(dims, 0.0);
    double norm = 0.0;
    for (size_t d = 0; d < dims; ++d) {
      dir[d] = (double(rng.next() % 2001) / 1000.0) - 1.0;
      norm += dir[d] * dir[d];
    }
    norm = std::sqrt(norm > 0.0 ? norm : 1.0);
    std::vector<double> sd(dims, 0.0);
    for (size_t d = 0; d < dims; ++d) {
      double m = 0.0;
      for (size_t i = 0; i < z.size(); ++i) m += z[i][d];
      m /= double(z.size());
      double v = 0.0;
      for (size_t i = 0; i < z.size(); ++i) v += (z[i][d] - m) * (z[i][d] - m);
      sd[d] = std::sqrt(v / double(z.size()));
    }
    for (size_t i = 0; i < z.size(); ++i) {
      const double t = double(i) / double(z.size() - 1);
      for (size_t d = 0; d < dims; ++d) z[i][d] += drift * t * sd[d] * dir[d] / norm;
    }
  }
  size_t i0 = rng.next() % train_count;
  size_t i1 = rng.next() % train_count;
  for (uint32_t guard = 0; i1 == i0 && guard < 16; ++guard) i1 = rng.next() % train_count;
  std::vector<double> w[2] = {z[i0], z[i1]};
  double wins[2] = {1.0, 1.0};
  // `zero_init` reproduces what the KERNEL does: prototypes start at zero and
  // the conscience is the only thing that can pull them apart. Seeding from two
  // data rows is the probe's own convenience and the creature has no equivalent,
  // so the two are measured rather than assumed interchangeable.
  if (zero_init) {
    w[0].assign(dims, 0.0);
    w[1].assign(dims, 0.0);
    wins[0] = wins[1] = 0.0;
    i0 = i1 = train_count;  // consume no rows as seeds
  }
  // The CONSCIENCE, and why it is the creature's rule rather than an extra
  // knob. A unit that wins early becomes the running mean of everything it has
  // won, and in high dimensions a mean is closer to every point than any single
  // point is -- so it keeps winning and the other unit dies. That is DeSieno's
  // dead-unit problem, and the standard fix is to penalise a unit for winning
  // more than its share. **This creature already runs that fix**: per-module
  // homeostasis drives each unit's rate toward a target, and lateral
  // competition (v32) is what makes them compete in the first place. Measuring
  // the version WITHOUT it is measuring a rule the creature would never have.
  //
  // The strength is DERIVED, not guessed: the penalty is expressed in the data's
  // own distance units (`dscale`, the running mean distance from a sample to its
  // winner) and the target share is 1/K for K units, which is arithmetic. A unit
  // at its fair share is penalised nothing.
  double dscale = 0.0, dn = 0.0;
  // mode 2's running error statistics, one per prototype.
  std::vector<double> err_sum[2] = {std::vector<double>(dims, 0.0),
                                    std::vector<double>(dims, 0.0)};
  double err_n[2] = {0.0, 0.0}, err_msq[2] = {0.0, 0.0};
  for (size_t i = 0; i < train_count; ++i) {
    if (i == i0 || i == i1) continue;
    double d0 = 0.0, d1 = 0.0;
    for (size_t d = 0; d < dims; ++d) {
      const double e0 = z[i][d] - w[0][d], e1 = z[i][d] - w[1][d];
      d0 += e0 * e0;
      d1 += e1 * e1;
    }
    double s0 = d0, s1 = d1;
    if (conscience && dn > 0.0) {
      const double tot = wins[0] + wins[1];
      s0 += (2.0 * wins[0] / tot - 1.0) * (dscale / dn);
      s1 += (2.0 * wins[1] / tot - 1.0) * (dscale / dn);
    }
    const int k = s1 < s0 ? 1 : 0;
    wins[k] += 1.0;
    dscale += (k == 0 ? d0 : d1);
    dn += 1.0;
    // THE LEARNING RATE, and which question it answers is the whole point.
    //
    //  mode 0  MacQueen, lr = 1/wins. The prototype is the running mean of what
    //          it has won, and the rate REACHES ZERO -- correct under a
    //          stationary input, defenceless under a moving one.
    //
    //  mode 1  the REFUTED cap, n_eff = 4*dscale/gap^2. It asks "how long must
    //          I average to resolve the gap", which SHRINKS as the gap grows,
    //          so it adapts hardest when tracking matters least. In the creature
    //          it cost -0.146 of index on 8 of 9 seeds and made both arms decay.
    //          Kept so the comparison is against a measured failure, not a
    //          remembered one.
    //
    //  mode 2  the signal fraction. Random errors cancel and averaging is
    //          right; systematic errors add and the prototype must follow. The
    //          standard parameter-free test of which is which is the ratio of
    //          the squared MEAN error to the mean SQUARED error -- 0 when errors
    //          cancel, 1 when they all point one way -- and both terms are
    //          already formed by the update. lr = max(1/wins, f).
    double lr = 1.0 / wins[k];
    if (rate_mode == 1) {
      double gap = 0.0;
      for (size_t d = 0; d < dims; ++d) {
        const double e = w[0][d] - w[1][d];
        gap += e * e;
      }
      const double sc = dn > 0.0 ? dscale / dn : 0.0;
      if (gap > 0.0 && sc > 0.0) {
        const double n_eff = 4.0 * sc / gap;
        const double cap = n_eff > 1.0 ? n_eff : 1.0;
        if (wins[k] > cap) lr = 1.0 / cap;
      }
    } else if (rate_mode == 2) {
      double msq = 0.0, mean_sq = 0.0;
      for (size_t d = 0; d < dims; ++d) {
        const double e = z[i][d] - w[k][d];
        err_sum[k][d] += e;
        msq += e * e;
      }
      err_n[k] += 1.0;
      err_msq[k] += msq;
      for (size_t d = 0; d < dims; ++d) {
        const double me = err_sum[k][d] / err_n[k];
        mean_sq += me * me;
      }
      const double denom = err_msq[k] / err_n[k];
      const double f = denom > 0.0 ? mean_sq / denom : 0.0;
      if (f > lr) lr = f < 1.0 ? f : 1.0;
    }
    for (size_t d = 0; d < dims; ++d) w[k][d] += lr * (z[i][d] - w[k][d]);
  }
  std::vector<int> cluster(z.size(), 0);
  size_t occ[2] = {0, 0};
  for (size_t i = 0; i < z.size(); ++i) {
    double d0 = 0.0, d1 = 0.0;
    for (size_t d = 0; d < dims; ++d) {
      const double e0 = z[i][d] - w[0][d], e1 = z[i][d] - w[1][d];
      d0 += e0 * e0;
      d1 += e1 * e1;
    }
    cluster[i] = d1 < d0 ? 1 : 0;
    ++occ[cluster[i]];
  }
  if (busiest) {
    *busiest = double(occ[0] > occ[1] ? occ[0] : occ[1]) / double(z.size());
  }
  size_t agree = 0;
  for (size_t i = 0; i < train_count; ++i) if (cluster[i] == y[i]) ++agree;
  const bool flip = double(agree) / double(train_count) < 0.5;
  size_t hit = 0;
  for (size_t i = train_count; i < z.size(); ++i) {
    const int pred = flip ? 1 - cluster[i] : cluster[i];
    if (pred == y[i]) ++hit;
  }
  return double(hit) / double(z.size() - train_count);
}

// THE NAMING SCORE, GENERALISED TO K WORDS.
//
// The two-word version projects an utterance onto the axis joining the two
// targets, centred on the creature's own grand mean, and asks whether the SIGN
// matches the word. That closed both loopholes a fitted readout leaves open: an
// arbitrary-but-consistent mapping scores chance because its sign is
// uncorrelated with the word, and M1b's ECHO scores chance too -- measured at
// 0.503 while the same utterances were 0.610 discriminable, so imitation makes
// the voice tell words apart without moving it the right way.
//
// There is no single axis between four targets, so the sign test does not
// survive. What does is the thing the sign test was standing in for: **does the
// utterance deviate from the creature's own mean in the DIRECTION of the right
// target, rather than of a different one?** Take each utterance's deviation from
// the creature's grand mean, each target's deviation from the mean of all
// targets, and pick the word whose direction the utterance best aligns with.
// Chance is 1/k.
//
// **At k=2 this IS the axis measure**, because two targets give t0 = -t1 and the
// argmax of the dot product is the sign of the projection. That makes the
// generalisation checkable rather than asserted: run it at two words and it must
// reproduce the axis numbers.
//
// Nothing is fitted to the answer. The creature's mean uses no labels, and the
// targets come from the protocol -- the same knowledge the axis measure used.
// Formants are compared in LOG space, as `formant_error` does, because a 100 Hz
// difference means something different at 300 Hz and at 2500 Hz.
inline double direction_accuracy(const std::vector<double>& f1,
                                 const std::vector<double>& f2,
                                 const std::vector<int>& word,
                                 const std::vector<std::pair<double, double>>& targets) {
  const size_t k = targets.size();
  if (k < 2 || f1.size() != word.size() || f1.size() < 16) return 0.0;
  double m1 = 0.0, m2 = 0.0;
  size_t n = 0;
  for (size_t i = 0; i < f1.size(); ++i) {
    if (f1[i] <= 1.0 || f2[i] <= 1.0) continue;
    m1 += std::log(f1[i]);
    m2 += std::log(f2[i]);
    ++n;
  }
  if (n < 16) return 0.0;
  m1 /= double(n);
  m2 /= double(n);
  double t1 = 0.0, t2 = 0.0;
  for (size_t c = 0; c < k; ++c) {
    t1 += std::log(targets[c].first);
    t2 += std::log(targets[c].second);
  }
  t1 /= double(k);
  t2 /= double(k);
  // NORMALISED, because the question is which direction the utterance aligns
  // with and an unnormalised dot product is alignment TIMES magnitude. The four
  // targets' deviations differ by more than a factor of two (|d| 0.270 for /e/
  // against 0.643 for /i/), so without this the measure under-picks the targets
  // near the centroid — and with an uneven label distribution that prediction
  // bias correlates with the labels and leaves 1/k. Measured on an
  // informationless voice with labels drawn 40/30/20/10: 0.288-0.304 before,
  // 0.251-0.266 after.
  //
  // AT k=2 THIS CHANGES NOTHING, digit for digit: two targets give d0 = -d1, so
  // both vectors are scaled by the same constant and the argmax is untouched.
  // Every published two-word number stands.
  std::vector<double> d1(k), d2(k);
  for (size_t c = 0; c < k; ++c) {
    double a = std::log(targets[c].first) - t1;
    double b = std::log(targets[c].second) - t2;
    const double mag = std::sqrt(a * a + b * b);
    if (mag > 0.0) { a /= mag; b /= mag; }
    d1[c] = a;
    d2[c] = b;
  }
  size_t hit = 0, tot = 0;
  for (size_t i = 0; i < f1.size(); ++i) {
    if (f1[i] <= 1.0 || f2[i] <= 1.0) continue;
    if (word[i] < 0 || size_t(word[i]) >= k) continue;
    const double p1 = std::log(f1[i]) - m1;
    const double p2 = std::log(f2[i]) - m2;
    size_t best = 0;
    double bestdot = 0.0;
    for (size_t c = 0; c < k; ++c) {
      const double dot = p1 * d1[c] + p2 * d2[c];
      if (c == 0 || dot > bestdot) { bestdot = dot; best = c; }
    }
    if (int(best) == word[i]) ++hit;
    ++tot;
  }
  return tot ? double(hit) / double(tot) : 0.0;
}

// THE CHANCE LEVEL OF `direction_accuracy` IS NOT 1/k, AND THIS MEASURES IT.
//
// Normalising the target directions removes the magnitude bias but not a second,
// purely geometric one: the argmax carves the plane into wedges, one per target,
// and four vowels do not sit 90 degrees apart. The shipped four lie at -24.5,
// +126.3, -120.0 and +53.5 degrees, so an informationless voice is assigned to
// them 0.241 / 0.259 / 0.290 / 0.210 of the time. Combined with any imbalance in
// how many utterances carry each label, the aggregate floor moves off 1/k — and
// it moves by roughly the size of the effects being measured.
//
// So the floor is measured on the same utterances instead of assumed: shuffle
// the labels, which preserves their marginal distribution exactly and destroys
// only their relation to the voice, and score again. This is `pgprobe`'s
// matched-marginal control applied to the naming score.
//
// The mean over `kDirNullShuffles` is used as an OFFSET, not to derive a p-value
// from the rank of the observed score — a 32-permutation null cannot resolve one
// (see the audibility ruler). The seed is fixed so the floor is reproducible.
inline double direction_null(const std::vector<double>& f1,
                             const std::vector<double>& f2,
                             const std::vector<int>& word,
                             const std::vector<std::pair<double, double>>& targets) {
  constexpr uint32_t kDirNullShuffles = 64;
  if (word.size() < 16) return 0.0;
  std::vector<int> w = word;
  uint64_t rng = 0x9E3779B97F4A7C15ull ^ uint64_t(word.size());
  double sum = 0.0;
  for (uint32_t s = 0; s < kDirNullShuffles; ++s) {
    for (size_t i = w.size(); i > 1; --i) {
      rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
      const size_t j = size_t(rng % uint64_t(i));
      std::swap(w[i - 1], w[j]);
    }
    sum += direction_accuracy(f1, f2, w, targets);
  }
  return sum / double(kDirNullShuffles);
}

// K-way competitive learning, for the question "does any of this survive more
// than two words?"
//
// Everything DNA v53 was validated on is TWO vowels, and `partprobe` shows the
// ear separates those at 1.000 -- the easy case. The four-word set is harder BY
// DESIGN: /i/ and /u/ sit within 30 Hz on F1 and 1600 Hz apart on F2, so that
// pair is a nearly pure F2 discrimination, and /e/ sits between /a/ and /i/ on
// both formants. `coderprobe` reads one-of-eight at 0.981 SUPERVISED, which says
// nothing about whether an unsupervised rule can find the boundaries.
//
// Same rule as the two-way version and the same conscience -- a unit over its
// 1/K share is pushed away by a penalty in the data's own distance units -- so
// this is the shipped mechanism asked a harder question, not a new mechanism.
//
// The cluster-to-word map is the best of all k! assignments, taken on the TRAIN
// half and applied to the test half. k! is 24 at four words, which is cheap to
// enumerate and exact; a greedy match would understate a partition that is right
// but permuted.
inline double competitive_k_accuracy(const std::vector<std::vector<double>>& x,
                                     const std::vector<int>& y, size_t train_count,
                                     uint32_t k, uint64_t seed, bool conscience) {
  if (x.empty() || k < 2 || k > 8 || train_count < k * 4 || train_count >= x.size()) {
    return 0.0;
  }
  const size_t dims = x[0].size();
  if (dims == 0) return 0.0;
  aibaby::Rng rng;
  rng.seed(seed);
  std::vector<std::vector<double>> w(k, std::vector<double>(dims, 0.0));
  std::vector<double> wins(k, 0.0);
  double dscale = 0.0, dn = 0.0;
  for (size_t i = 0; i < train_count; ++i) {
    double best_score = 0.0, best_d = 0.0;
    uint32_t win = 0;
    double total = 0.0;
    for (uint32_t c = 0; c < k; ++c) total += wins[c];
    const double sc = dn > 0.0 ? dscale / dn : 0.0;
    for (uint32_t c = 0; c < k; ++c) {
      double d = 0.0;
      for (size_t q = 0; q < dims; ++q) {
        const double e = x[i][q] - w[c][q];
        d += e * e;
      }
      double score = d;
      if (conscience && total > 0.0 && sc > 0.0) {
        score += (double(k) * (wins[c] / total) - 1.0) * sc;
      }
      if (c == 0 || score < best_score) { best_score = score; best_d = d; win = c; }
    }
    wins[win] += 1.0;
    dscale += best_d;
    dn += 1.0;
    const double lr = 1.0 / wins[win];
    for (size_t q = 0; q < dims; ++q) w[win][q] += lr * (x[i][q] - w[win][q]);
  }
  std::vector<int> cluster(x.size(), 0);
  for (size_t i = 0; i < x.size(); ++i) {
    double bd = 0.0;
    uint32_t win = 0;
    for (uint32_t c = 0; c < k; ++c) {
      double d = 0.0;
      for (size_t q = 0; q < dims; ++q) {
        const double e = x[i][q] - w[c][q];
        d += e * e;
      }
      if (c == 0 || d < bd) { bd = d; win = c; }
    }
    cluster[i] = int(win);
  }
  // Best of all k! cluster-to-word assignments, chosen on TRAIN only.
  std::vector<uint32_t> perm(k);
  for (uint32_t c = 0; c < k; ++c) perm[c] = c;
  std::vector<uint32_t> best_perm = perm;
  double best_train = -1.0;
  do {
    size_t hit = 0;
    for (size_t i = 0; i < train_count; ++i) {
      if (int(perm[size_t(cluster[i])]) == y[i]) ++hit;
    }
    const double acc = double(hit) / double(train_count);
    if (acc > best_train) { best_train = acc; best_perm = perm; }
  } while (std::next_permutation(perm.begin(), perm.end()));
  size_t hit = 0;
  for (size_t i = train_count; i < x.size(); ++i) {
    if (int(best_perm[size_t(cluster[i])]) == y[i]) ++hit;
  }
  return double(hit) / double(x.size() - train_count);
}

// Two-means, fit on the train half WITHOUT labels. Restarts are chosen by
// within-cluster sum of squares -- the unsupervised criterion -- and never by
// accuracy, which would be exactly the leakage this measurement exists to
// avoid.
inline double kmeans_accuracy(const std::vector<std::vector<double>>& x,
                              const std::vector<int>& y, size_t train_count,
                              uint64_t seed, bool standardise) {
  if (x.empty() || train_count < 4 || train_count >= x.size()) return 0.0;
  const size_t dims = x[0].size();
  if (dims == 0) return 0.0;
  std::vector<std::vector<double>> z = x;
  if (standardise) {
    std::vector<double> mean(dims, 0.0), sd(dims, 0.0);
    for (size_t i = 0; i < train_count; ++i)
      for (size_t d = 0; d < dims; ++d) mean[d] += x[i][d];
    for (size_t d = 0; d < dims; ++d) mean[d] /= double(train_count);
    for (size_t i = 0; i < train_count; ++i)
      for (size_t d = 0; d < dims; ++d) {
        const double dev = x[i][d] - mean[d];
        sd[d] += dev * dev;
      }
    for (size_t d = 0; d < dims; ++d) {
      sd[d] = std::sqrt(sd[d] / double(train_count));
      if (sd[d] < 1e-9) sd[d] = 1e-9;
    }
    for (size_t i = 0; i < z.size(); ++i)
      for (size_t d = 0; d < dims; ++d) z[i][d] = (x[i][d] - mean[d]) / sd[d];
  }
  aibaby::Rng rng;
  rng.seed(seed);
  std::vector<double> best_c[2];
  double best_inertia = -1.0;
  for (uint32_t restart = 0; restart < 8; ++restart) {
    std::vector<double> c[2];
    c[0] = z[rng.next() % train_count];
    c[1] = z[rng.next() % train_count];
    std::vector<int> a(train_count, 0);
    for (uint32_t it = 0; it < 50; ++it) {
      bool moved = false;
      for (size_t i = 0; i < train_count; ++i) {
        double d0 = 0.0, d1 = 0.0;
        for (size_t d = 0; d < dims; ++d) {
          const double e0 = z[i][d] - c[0][d], e1 = z[i][d] - c[1][d];
          d0 += e0 * e0;
          d1 += e1 * e1;
        }
        const int pick = d1 < d0 ? 1 : 0;
        if (pick != a[i]) { a[i] = pick; moved = true; }
      }
      std::vector<double> sum[2] = {std::vector<double>(dims, 0.0),
                                    std::vector<double>(dims, 0.0)};
      size_t n[2] = {0, 0};
      for (size_t i = 0; i < train_count; ++i) {
        for (size_t d = 0; d < dims; ++d) sum[a[i]][d] += z[i][d];
        ++n[a[i]];
      }
      for (int k = 0; k < 2; ++k) {
        if (n[k] == 0) continue;
        for (size_t d = 0; d < dims; ++d) c[k][d] = sum[k][d] / double(n[k]);
      }
      if (!moved) break;
    }
    double inertia = 0.0;
    for (size_t i = 0; i < train_count; ++i) {
      for (size_t d = 0; d < dims; ++d) {
        const double e = z[i][d] - c[a[i]][d];
        inertia += e * e;
      }
    }
    if (best_inertia < 0.0 || inertia < best_inertia) {
      best_inertia = inertia;
      best_c[0] = c[0];
      best_c[1] = c[1];
    }
  }
  if (best_c[0].empty()) return 0.0;
  std::vector<int> cluster(z.size(), 0);
  for (size_t i = 0; i < z.size(); ++i) {
    double d0 = 0.0, d1 = 0.0;
    for (size_t d = 0; d < dims; ++d) {
      const double e0 = z[i][d] - best_c[0][d], e1 = z[i][d] - best_c[1][d];
      d0 += e0 * e0;
      d1 += e1 * e1;
    }
    cluster[i] = d1 < d0 ? 1 : 0;
  }
  size_t agree = 0;
  for (size_t i = 0; i < train_count; ++i) if (cluster[i] == y[i]) ++agree;
  const bool flip = double(agree) / double(train_count) < 0.5;
  size_t hit = 0;
  for (size_t i = train_count; i < z.size(); ++i) {
    const int pred = flip ? 1 - cluster[i] : cluster[i];
    if (pred == y[i]) ++hit;
  }
  return double(hit) / double(z.size() - train_count);
}

inline double holdout_accuracy_corr(const std::vector<std::vector<double>>& x,
                             const std::vector<int>& y, size_t train_count) {
  if (x.empty() || train_count == 0 || train_count >= x.size()) return 0.0;
  // This is a TWO-class classifier and it indexes a size-2 array with the
  // label. A stray 2 walks off the end of `centroid` and corrupts the heap —
  // which is not hypothetical: a four-word session handed this 0..3 and the
  // crash surfaced inside free(), three frames away from the cause. Refusing
  // is the only safe answer; silently clamping would score a four-way problem
  // as a two-way one and report a number.
  for (int label : y) {
    if (label != 0 && label != 1) return 0.0;
  }
  const size_t dims = x[0].size();

  std::vector<double> centroid[2] = {std::vector<double>(dims, 0.0),
                                     std::vector<double>(dims, 0.0)};
  size_t n[2] = {0, 0};
  for (size_t i = 0; i < train_count; ++i) {
    const int c = y[i];
    ++n[c];
    for (size_t d = 0; d < dims; ++d) centroid[c][d] += x[i][d];
  }
  if (n[0] == 0 || n[1] == 0) return 0.0;
  for (int c = 0; c < 2; ++c) {
    for (size_t d = 0; d < dims; ++d) centroid[c][d] /= double(n[c]);
  }

  auto corr = [&](const std::vector<double>& a, const std::vector<double>& b) {
    double ma = 0, mb = 0;
    for (size_t d = 0; d < dims; ++d) { ma += a[d]; mb += b[d]; }
    ma /= double(dims); mb /= double(dims);
    double num = 0, va = 0, vb = 0;
    for (size_t d = 0; d < dims; ++d) {
      const double da = a[d] - ma, db = b[d] - mb;
      num += da * db; va += da * da; vb += db * db;
    }
    const double den = std::sqrt(va * vb);
    return den > 1e-12 ? num / den : 0.0;
  };

  size_t correct = 0, total = 0;
  for (size_t i = train_count; i < x.size(); ++i) {
    const double r0 = corr(x[i], centroid[0]);
    const double r1 = corr(x[i], centroid[1]);
    if ((r1 > r0 ? 1 : 0) == y[i]) ++correct;
    ++total;
  }
  return total ? double(correct) / double(total) : 0.0;
}


// What a population code looks like, past the single number a classifier gives.
//
// A held-out accuracy says how much a distinction survives; it does not say
// whether it survives as a strong signal in a few neurons or a weak one spread
// over many, and those two call for opposite fixes. `informative` counts the
// neurons that individually separate the classes, `mean_d` is how well the
// average neuron does, and `sparseness` is the Treves-Rolls measure of how
// distributed the code is at all (near 1 dense, near 1/n sparse).
struct CodeStats {
  double informative = 0;  // fraction of neurons with |d'| > 0.5
  double mean_d = 0;       // mean |d'| over neurons
  double sparseness = 1;   // population sparseness, averaged over probes
  // The three above are all biased against a sparse code, which matters
  // because sparseness is exactly what a hippocampus is for. A module whose
  // neurons are mostly silent has most of its dimensions contributing nothing
  // to `mean_d` while still counting in its denominator, so a sparse code is
  // penalised for being sparse. These four are the unbiased readings.
  double active = 1;       // fraction of neurons that vary at all
  double mean_d_active = 0;// mean |d'| over only those
  // Pattern separation as it is actually defined: overlap between
  // representations, not linear discriminability. `r_between` is the mean
  // correlation between probes of *different* classes, `r_within` between
  // probes of the same class. Separation is r_within - r_between, and a
  // hippocampus can improve it while a centroid classifier on raw rates sees
  // nothing.
  double r_within = 0, r_between = 0;
};


inline CodeStats code_stats(const std::vector<std::vector<double>>& x,
                     const std::vector<int>& y) {
  CodeStats cs;
  if (x.empty() || x[0].empty()) return cs;
  const size_t dims = x[0].size();

  double sum[2] = {0, 0}, sq[2] = {0, 0};
  size_t n[2] = {0, 0};
  double informative = 0, absd = 0;
  size_t active_dims = 0;
  for (size_t d = 0; d < dims; ++d) {
    sum[0] = sum[1] = sq[0] = sq[1] = 0;
    n[0] = n[1] = 0;
    for (size_t i = 0; i < x.size(); ++i) {
      const int c = y[i];
      sum[c] += x[i][d];
      sq[c] += x[i][d] * x[i][d];
      ++n[c];
    }
    if (!n[0] || !n[1]) continue;
    const double m0 = sum[0] / double(n[0]), m1 = sum[1] / double(n[1]);
    const double v0 = sq[0] / double(n[0]) - m0 * m0;
    const double v1 = sq[1] / double(n[1]) - m1 * m1;
    const double pooled = std::sqrt(0.5 * ((v0 > 0 ? v0 : 0) + (v1 > 0 ? v1 : 0)));
    if (pooled < 1e-9) continue;  // a silent neuron discriminates nothing
    ++active_dims;
    const double d_prime = std::fabs(m1 - m0) / pooled;
    absd += d_prime;
    if (d_prime > 0.5) informative += 1.0;
  }
  cs.informative = informative / double(dims);
  cs.mean_d = absd / double(dims);
  cs.active = active_dims ? double(active_dims) / double(dims) : 0.0;
  cs.mean_d_active = active_dims ? absd / double(active_dims) : 0.0;

  // Representation overlap. Correlation rather than distance, so it does not
  // care that a sparse module fires a tenth as much as a dense one.
  auto corr = [&](const std::vector<double>& a, const std::vector<double>& b) {
    double ma = 0, mb = 0;
    for (size_t d = 0; d < dims; ++d) { ma += a[d]; mb += b[d]; }
    ma /= double(dims); mb /= double(dims);
    double num = 0, va = 0, vb = 0;
    for (size_t d = 0; d < dims; ++d) {
      const double da = a[d] - ma, db = b[d] - mb;
      num += da * db; va += da * da; vb += db * db;
    }
    const double den = std::sqrt(va * vb);
    return den > 1e-12 ? num / den : 0.0;
  };
  double within = 0, between = 0;
  size_t nw = 0, nb = 0;
  for (size_t i = 0; i < x.size(); ++i) {
    for (size_t j = i + 1; j < x.size(); ++j) {
      const double r = corr(x[i], x[j]);
      if (y[i] == y[j]) { within += r; ++nw; } else { between += r; ++nb; }
    }
  }
  if (nw) cs.r_within = within / double(nw);
  if (nb) cs.r_between = between / double(nb);

  double sp = 0;
  size_t sp_n = 0;
  for (size_t i = 0; i < x.size(); ++i) {
    double s = 0, s2 = 0;
    for (size_t d = 0; d < dims; ++d) { s += x[i][d]; s2 += x[i][d] * x[i][d]; }
    const double mean = s / double(dims), meansq = s2 / double(dims);
    if (meansq > 1e-12) { sp += mean * mean / meansq; ++sp_n; }
  }
  if (sp_n) cs.sparseness = sp / double(sp_n);
  return cs;
}


// The separability decomposition of a set of articulator rows, pooled over the
// dimensions so the answer is one number per creature rather than seven:
//
//   `mu`       grand mean activity -- did reward change the vocal drive at all?
//   `within`   pooled within-word variance  (repeatability; LOWER is better)
//   `between`  between-word centroid variance (separability; HIGHER is better)
//   `sep`      between / within, the F-like ratio accuracy actually tracks
//
// `echoname` and `exsweep` each carried an inline copy of this arithmetic. They
// are one call now, and the two flags are what made that possible without
// moving either instrument's published output:
//
//   `decomposed`  both passes ran; mu/within/between are populated.
//   `ok`          the same AND within > 0, so `sep` is a finite ratio.
//
// They differ only for a creature whose scored rows are bit-identical within
// every word, which is NOT a theoretical branch: the taught arm runs at a
// voiced fraction of 0.082, and an all-zero articulator row is what silence
// looks like here. On that creature `echoname` publishes the partial
// decomposition with `sep` 0 and `exsweep` publishes nothing, and both of those
// are the behaviour each one already had.
//
// HOW THE DEDUP WAS GATED, because a published-log diff was the wrong gate.
// `results/echoname-audit-full.log` predates eight commits to `core/` and the
// genome (v73, v74, v75, v76, v82, v83), so a character-identity check against
// it would have failed for reasons with nothing to do with this change. Both
// implementations are pure deterministic functions of (rows, labels, words), so
// what a dedup can actually break is the FLOAT ACCUMULATION ORDER -- and that
// was checked directly, by computing both in place on real rows and asserting
// bit-equality on all four values before the inline copy was deleted. The loop
// order below is therefore load-bearing: it is the accumulation order the
// published columns were produced with.
//
// IT PASSED ON 51 OF 51 CELLS, all four values identical to 17 significant
// digits -- a truncated `echoname` on a freshly generated context genome, which
// is all the check needs since both sides see the same rows. **Every one of
// those cells landed in the `within > 0` branch**, so the degenerate branch was
// verified separately, and these are the values it must keep returning:
//
//   rows                                     labels   -> dec ok  mu   within between sep
//   {}                                       {}          0   0   0    0      0       0
//   {{1}}                             words=0 {0}         0   0   0    0      0       0
//   {{1},{2}}                                 {0}         0   0   0    0      0       0
//   {{1},{2},{5}}                             {0,0,1}     0   0   0    0      0       0
//   {{1,1},{1,1},{3,3},{3,3}}                 {0,0,1,1}   1   0   2    0      4       0
//   {{1,1},{2,2},{},{3,3},{4,4}}              {0,0,1,1,1} 1   1   2.5  0.5    4       8
//   {{1,1},{2,2},{9},{3,3},{4,4}}             {0,0,1,1,1} 1   1   2.5  0.5    4       8
//   {{1,1},{2,2},{3,3},{4,4},{9,9}}           {0,0,1,1,7} 1   1   2.5  0.5    4       8
//   {{1,1},{2,2},{5,5},{6,6}}                 {0,0,1,1}   1   1   3.5  0.5    16      32
//
// Row 4 is a word with one repeat; row 5 is the degenerate one (identical rows
// within each word, so `within` is exactly 0 and `sep` is undefined); rows 6-8
// are an empty row, a ragged row and an out-of-range label, each of which must
// be SKIPPED rather than counted, which is why those three agree exactly.
struct ArticSpread {
  bool ok = false;
  bool decomposed = false;
  double mu = 0.0, within = 0.0, between = 0.0, sep = 0.0;
};

inline ArticSpread artic_spread(const std::vector<std::vector<double>>& rows,
                                const std::vector<int>& labels, uint32_t words) {
  ArticSpread out;
  if (rows.size() != labels.size() || words == 0) return out;
  std::vector<std::vector<double>> wmu(words);
  std::vector<uint32_t> wn(words, 0);
  std::vector<double> grand;
  uint32_t n_used = 0;
  for (size_t t = 0; t < labels.size(); ++t) {
    const int L = labels[t];
    if (L < 0 || L >= int(words) || rows[t].empty()) continue;
    if (grand.empty()) grand.assign(rows[t].size(), 0.0);
    if (rows[t].size() != grand.size()) continue;
    if (wmu[L].empty()) wmu[L].assign(rows[t].size(), 0.0);
    for (size_t d = 0; d < rows[t].size(); ++d) {
      wmu[L][d] += rows[t][d];
      grand[d] += rows[t][d];
    }
    ++wn[L];
    ++n_used;
  }
  for (uint32_t k = 0; k < words; ++k) {
    if (wn[k] < 2) return out;  // a within-word variance needs two repeats
  }
  if (n_used <= words || grand.empty()) return out;
  const size_t D = grand.size();
  for (double& v : grand) v /= double(n_used);
  for (uint32_t k = 0; k < words; ++k) {
    for (double& v : wmu[k]) v /= double(wn[k]);
  }
  double within = 0.0, between = 0.0, mu = 0.0;
  for (size_t t = 0; t < labels.size(); ++t) {
    const int L = labels[t];
    if (L < 0 || L >= int(words) || rows[t].size() != D) continue;
    for (size_t d = 0; d < D; ++d) {
      const double e = rows[t][d] - wmu[L][d];
      within += e * e;
    }
  }
  for (uint32_t k = 0; k < words; ++k) {
    for (size_t d = 0; d < D; ++d) {
      const double e = wmu[k][d] - grand[d];
      between += double(wn[k]) * e * e;
    }
  }
  for (size_t d = 0; d < D; ++d) mu += grand[d];
  within /= double((n_used - words) * D);
  between /= double((words - 1) * D);
  out.decomposed = true;
  out.mu = mu / double(D);
  out.within = within;
  out.between = between;
  if (!(within > 0.0)) return out;  // `sep` is undefined; `ok` stays false
  out.ok = true;
  out.sep = between / within;
  return out;
}


// Population binning of per-neuron counts. The classifier never sees one
// feature per neuron: 400 counts against 50 training trials would let even a
// centroid rule fit the noise, and what it reported would be a fact about the
// readout rather than about the baby.
inline std::vector<double> rebin(const std::vector<double>& per_neuron, uint32_t bins) {
  std::vector<double> out(bins, 0.0);
  const size_t n = per_neuron.size();
  if (n == 0) return out;
  for (size_t i = 0; i < n; ++i) {
    const size_t b = n > 1 ? i * (bins - 1) / (n - 1) : 0;
    out[b] += per_neuron[i];
  }
  return out;
}


// How many slices of a retinal frame the time-resolved readout uses. Four is
// enough to separate "fired as soon as the frame landed" from "fired late",
// which is the distinction the retina's latency code is made of, without
// splitting the window so finely that each slice holds too few spikes to
// average.
constexpr uint32_t kPhaseBins = 4;


// The same population binning, but resolved by *when in the frame* the spike
// happened.
//
// This exists because the retina and every readout in this file disagree about
// what a representation is. The retina spends time: a cell fires once per
// frame, early if it responded strongly, so the picture is carried by the
// order of a volley rather than by how many spikes it contains (§5.1). Every
// feature above then accumulates a plain count over a window hundreds of ticks
// long, which is precisely the operation that discards spike order. A module
// could hold the shape perfectly in its timing and still score at chance.
//
// `counts` is indexed [neuron * kPhaseBins + phase]. The result concatenates
// one spatial histogram per phase, so a caller asking for `bins_per_phase` gets
// `bins_per_phase * kPhaseBins` features in total — which is how the comparison
// is kept fair. Against the same number of features, a spatial-only histogram
// and this one differ in what they describe and in nothing else.
inline std::vector<double> rebin_phases(const std::vector<double>& counts, uint32_t begin,
                                 uint32_t count, uint32_t bins_per_phase) {
  std::vector<double> out;
  out.reserve(size_t(bins_per_phase) * kPhaseBins);
  std::vector<double> slice(count, 0.0);
  for (uint32_t p = 0; p < kPhaseBins; ++p) {
    for (uint32_t k = 0; k < count; ++k) {
      slice[k] = counts[size_t(begin + k) * kPhaseBins + p];
    }
    const std::vector<double> binned = rebin(slice, bins_per_phase);
    out.insert(out.end(), binned.begin(), binned.end());
  }
  return out;
}


// Divides out the overall level, leaving only the shape of the activity.
inline std::vector<double> normalise(const std::vector<double>& v) {
  double total = 0.0;
  for (double x : v) total += x;
  std::vector<double> out(v.size(), 0.0);
  if (total <= 0.0) return out;
  for (size_t i = 0; i < v.size(); ++i) out[i] = v[i] / total;
  return out;
}


constexpr uint32_t kM2Replicates = 5;


// One delayed piece of caregiver feedback: when it lands, and whether it was
// "good baby" or "no".
struct Praise {
  uint64_t tick;
  float value;
};


// --- M3: cross-modal association (G3) --------------------------------------

// The caregiver's two words. Far apart in formant space, because what B2
// receives is a 24-band mel frame and two words that differ only in pitch
// would arrive as very nearly the same picture. An /a/ and an /i/ differ in
// the one dimension the filterbank resolves best.
struct Word {
  float f0, f1, f2;
  // §46. LAST, AND DEFAULTED, ON PURPOSE: every existing `{f0, f1, f2}` initialiser
  // in this codebase zero-fills it, and at `render_f3_gain = 0` -- which is what
  // `dna/default.toml` ships -- the renderer never reads f3 at all. So adding this
  // field is bit-identical for every caller, and `verify` is asked to prove it
  // rather than asked to take it on trust (§46 clause 1).
  //
  // A ZERO HERE MEANS "NOT SPECIFIED", NEVER "2613.7 Hz" and never "0 Hz". A word
  // whose f3 is unset cannot be scored on axis 3, and `formant_error_axis` refuses
  // it rather than returning a ratio against zero.
  float f3 = 0.0f;
};

// A TARGET THAT MOVES, for `staircase`. Tumer & Brainard drive pitch shifts in
// adult songbirds with a threshold held for three days and then STEPPED each
// morning; the bird is never asked for a jump it cannot straddle, and the target
// recedes as it improves.
//
// WHY THIS PROJECT NEEDS ONE. `travelsweep` found the shipped reward
// bit-identically blind to how far the target is, because the bar is an EMA of
// the creature's own error and a further target only adds a constant to that
// error. The invariance holds ONLY while the creature never crosses its target.
// A ramp guarantees it always does: the demand stays local, always visible, and
// total travel accumulates across steps instead of being asked for in one jump.
//
// The ramp is a fixed SCHEDULE, not a performance-gated loop, which is both
// faithful to the songbird protocol (the threshold moved daily, not on
// criterion) and free of any oracle reading the creature's state.
// A TARGET THAT TRACKS THE CREATURE, which is what the songbird paradigm
// actually does and what `staircase` got wrong.
//
// WHY THE FIXED RAMP FAILED. `staircase` moved the target on a trial-count
// schedule. The creature delivers 0.28 and the schedule passed 0.28 at trial 107
// of 1214, so 91% of the session ran with the target outside the voice's span --
// back in exactly the invariant regime the whole line is trying to escape. A
// fixed schedule cannot recover: once the demand passes what the voice delivers,
// it never comes back.
//
// WHAT THE ANIMAL PROTOCOL DOES INSTEAD. The white-noise threshold is set from
// the BIRD'S OWN pitch distribution -- around the 20th percentile of baseline --
// so it sits INSIDE the current variability and most renditions escape. That
// guarantees straddling by construction, and it needs no hand-chosen rate.
// Reading the creature's own output distribution is not an oracle: it is not a
// hidden variable, it is the thing the experimenter measures.
//
// THE FIRST VERSION OF THIS RULE COLLAPSED, and the reason is worth keeping.
// It put the targets at the 20th and 80th percentiles of the creature's F1
// POOLED ACROSS BOTH WORDS. That has a DOWNWARD fixed point: rewarding the
// creature toward two specific points reduces its variability, the pooled
// percentiles move inward, and the demand shrinks with it. Measured: the target
// ended at 0.13 and the voice delivered 0.105, tracking it faithfully all the
// way down. The creature obeyed; the rule walked it backwards.
//
// SO THE QUANTITY TRACKED IS THE BETWEEN-WORD SEPARATION, which is the thing
// the milestone actually wants, and the target RATCHETS: it is set to the
// creature's current delivered separation plus `offset` and is NEVER allowed to
// decrease. Always a little beyond what the voice just did, never a retreat.
// Pooled variability cannot drag it down, because pooled variability is no
// longer what it reads.
//
// The centre follows the creature too, so the demand is on SEPARATION alone and
// the creature is never asked to move its mean as well.
//
// THE POLARITY IS UNCHANGED from every other experiment in this line: target 0
// is the LOW F1 and pairs with word 0, which is the high-F1 vowel /a/. That is
// deliberately the ANTI-ECHO mapping -- see the note on the targets fighting the
// echo -- and it is kept so this run stays comparable with `jump`.
struct TargetChase {
  uint32_t window = 150;        // scored trials of history defining "currently delivered"
  uint32_t update_every = 50;   // recompute this often
  double offset = 0.06;         // how far beyond current delivery to ask
  double s_min = 0.15;          // where the ratchet starts
  double s_max = 1.50;          // above the milestone's 0.89 on purpose, so it can pass it
  double rest_f2 = 1651.0;      // F2 pinned: this is a one-axis demand, as before
};

struct TargetRamp {
  double s_start = 0.0;       // separation in log units at trial 0
  double s_final = 0.0;       // ...and after the ramp completes
  double rest_f1 = 623.0;     // the pair is symmetric about rest on F1
  double rest_f2 = 1651.0;    // F2 pinned, so this is a one-axis demand
  uint32_t ramp_trials = 0;   // linear in log units over this many trials, then held
};

// APPENDED to, never reordered. Every other experiment indexes kWords[0] and
// kWords[1] by name-of-object, so adding entries at the end is bit-identical
// for all of them and swapping any two would silently redefine what "cube"
// means in a dozen places.
//
// The first two are maximally far apart on both formants, which is what a
// two-alternative milestone wants and also what makes it a weak test of
// *repeating*: a creature that transmits nothing but "how bright is this
// sound" would pass it. 2 and 3 exist to break that tie.
constexpr Word kWords[8] = {
    {190.0f, 780.0f, 1180.0f},   // "ball" — an open /a/
    {250.0f, 320.0f, 2500.0f},   // "cube" — a close /i/
    // /u/: F1 within 30 Hz of /i/ and F2 1600 Hz away from it. The pair
    // (1, 2) is therefore a nearly pure F2 discrimination — if imitation is
    // one loud spectral axis, this is the pair that exposes it.
    {200.0f, 350.0f, 900.0f},    // "boot" — a close back /u/
    // /e/: sits between /a/ and /i/ on both formants, so its pairs are the
    // adjacent-vowel case rather than the corner-vowel one.
    {215.0f, 550.0f, 1850.0f},   // "bed"  — a mid front /e/
    // Appended for `vocab`, which asks how many words this creature can hold
    // apart at once. Chosen to CROWD the four above rather than to sit in the
    // gaps: /o/ is 50 Hz from /u/ on F1, /ae/ is 140 from /a/ on F1 and 20 on
    // F2, /^/ sits between /a/ and /e/, and /I/ is a close front vowel 550 Hz
    // below /i/ on F2. A vocabulary that only grows into empty space measures
    // the size of the space, not the creature.
    //
    // *** THESE FOUR ARE A MEASUREMENT SET, NOT A RECOMMENDED VOCABULARY. ***
    // They were chosen to COLLIDE, and the archive has since established that
    // colliding is the one thing a command set must not do:
    //   - `orthovocab`: an orthogonal second lesson does 77% LESS DAMAGE than a
    //     colliding one, at 10.7 SE, and learns better while doing it.
    //   - `axispower` (n=60, third seed family): a lesson SILENT about another's
    //     axis costs it NOTHING -- 1.024 +- 0.062 against 0.116 +- 0.048, a
    //     +11.5 SE contrast. "Silent about" is the operative property, and it is
    //     stronger than distance: `axiscollide` showed two second-lessons at the
    //     SAME L1 distance retain -0.06 and 2.83 depending on axis.
    // So the design that WORKS is a factorial grid, where each word shares each
    // coordinate with exactly one other and the two bits are separate demands --
    // `kGridWords` in experiments_milestones.cpp, which `ctxgrid` named at 4 words
    // and `ctxvocab` extended to 9 with the total naming excess conserved.
    // **Do not copy kWords[4..7] as a vocabulary.** Copy the grid.
    {205.0f, 450.0f, 850.0f},    // "boat" — /o/,  crowds /u/
    {195.0f, 690.0f, 1700.0f},   // "bat"  — /ae/, crowds /a/ and /e/
    {210.0f, 620.0f, 1200.0f},   // "but"  — /^/,  crowds /a/
    {235.0f, 400.0f, 1950.0f},   // "bit"  — /I/,  crowds /i/ and /e/
};
// The four the milestones are scored on. `imitate` and everything before it
// index this, so it must NOT grow: adding words to the table above is
// bit-identical for them only while this stays 4.
constexpr uint32_t kWordCount = 4;
// The whole table, for `vocab`.
constexpr uint32_t kVocabCount = 8;

// Distance between what the creature said and what it heard, in log formant
// space. Log because a formant difference of 100 Hz means something very
// different at 300 Hz and at 2500 Hz, and the two words this is scored on are
// 780/1180 against 320/2500.
//
// §51 MOVED THIS HERE from experiments_milestones.cpp's anonymous namespace,
// unchanged. It belongs beside `kWords`, which is the only table it reads, and
// §51's caregiver lives in experiments_probes.cpp -- the other translation unit
// -- because that is where the retina and the toy are. Duplicating a two-line
// scoring function into a second TU is exactly what `shared-constants-audit` is
// about, so it is shared rather than copied.
//
// A -1 return means "not voiced enough to have formants" and is NOT an error
// code a caller may average: `vocallearn` skips those trials rather than
// scoring them as maximum error, because otherwise "say less" wins.
inline double formant_error(double f1, double f2, const Word& w) {
  if (f1 <= 1.0 || f2 <= 1.0) return -1.0;
  return std::fabs(std::log(f1 / double(w.f1))) + std::fabs(std::log(f2 / double(w.f2)));
}

// M1c's reward baseline rate. The caregiver praises a moment that lands closer
// than this creature USUALLY gets, so it needs a running mean of how close that
// is, and 0.02 per evaluation is the published one (`teachsound`, d' 5.57).
constexpr double kTSBaselineAlpha = 0.02;


// The two toys. A cube is a square and a ball is a disc, and the disc is drawn
// with the radius that gives it the *same area* as the square: 2/sqrt(pi).
//
// Without that they differ by 27% in area, and a milestone about telling a
// cube from a ball could be passed by a brightness meter. Matching the areas
// costs real accuracy — what is left is corners against curvature and nothing
// else — and it is the difference between a claim about form and a claim about
// how much of the field is lit.
constexpr float kAreaMatch = 1.1283791671f;


// Where the toy is held. The retina is foveated at a fixed gaze (§5.1), so it
// has no translation invariance to offer: an object moved by half a fovea is a
// different image to it, not the same image somewhere else. A caregiver holds a
// toy up in front of a baby, and the jitter here is what that is worth — a
// pixel or so, well under one foveal cell. Size varies more, because holding
// something nearer is the ordinary thing that happens to it.
struct Toy {
  SceneSource::Shape shape;
  float cx, cy, radius;
};


inline Toy m3_toy(aibaby::Rng& rng, int object) {
  Toy t;
  t.shape = object == 1 ? SceneSource::Shape::kSquare : SceneSource::Shape::kDisc;
  t.cx = 0.5f + 0.02f * float(rng.signed_uniform());
  t.cy = 0.5f + 0.02f * float(rng.signed_uniform());
  const float half_width = 0.095f + 0.020f * float(rng.uniform());
  t.radius = object == 1 ? half_width : half_width * kAreaMatch;
  return t;
}


// §49: the two G3 objects with EVERY NUISANCE REMOVED -- fixed centre, fixed
// size, and the shapes still area-matched by kAreaMatch so brightness cannot
// give the answer away. `m3_toy` jitters position by +-1.28 px and half-width
// over 0.095-0.115 (~20%), and an UNSUPERVISED partition of retinal rates takes
// whichever direction carries the most variance. Size and position are much
// larger variance sources than disc-versus-square, so a partition that splits on
// a nuisance rather than on identity is the thing to rule out before concluding
// the object is not in the rate code. This arm is what rules it out.
inline Toy m3_toy_fixed(int object) {
  Toy t;
  t.shape = object == 1 ? SceneSource::Shape::kSquare : SceneSource::Shape::kDisc;
  t.cx = 0.5f;
  t.cy = 0.5f;
  const float half_width = 0.105f;  // the mid-size the jittered draw centres on
  t.radius = object == 1 ? half_width : half_width * kAreaMatch;
  return t;
}


// The same toy at a chosen place, with the size jitter removed. For probes that
// sweep POSITION and need everything else held: a toy that also changed size
// would confound "the eye cannot find it out there" with "it got smaller".
inline Toy m3_toy_at(double cx, double cy) {
  Toy t;
  t.shape = SceneSource::Shape::kDisc;
  t.cx = float(cx);
  t.cy = float(cy);
  t.radius = 0.105f * kAreaMatch;  // the mid-size disc m3_toy draws
  return t;
}


// One presentation: the object is in view for the whole trial and the
// caregiver says its name over the first part of it. Praise accompanies the
// naming — and it is deliberately *identical* for both words, so reward
// carries no information about which object this is. Everything that
// distinguishes the two classes has to travel picture -> sound -> voice, which
// is the claim M3 is making.
constexpr uint64_t kM3TrialTicks = 1400;

constexpr uint64_t kM3LabelTicks = 900;

constexpr uint64_t kM3SettleTicks = 500;

// The probe: same object, no word, no praise. This is where the baby's own
// vocalisations are recorded, and it is the only thing the classifier sees.
//
// The settle window is more than twice the trial's, and that is not caution:
// the articulators have 800 ms of inertia (§5.3), so half a second after a
// trial ends the vocal tract is still largely holding the posture the *last*
// one left it in. Measuring a probe too early measures the trial before it.
constexpr uint64_t kM3ProbeTicks = 2000;

constexpr uint64_t kM3ProbeSettleTicks = 1100;

// How many named presentations between probes. Frequent enough that the probes
// span the session — the classifier is split by time, so probes bunched at the
// end would give it nothing to generalise across.
constexpr uint32_t kM3TrainPerProbe = 3;


// What one trial leaves behind: the vocal tract averaged over the recorded
// window, and B1's population activity over the same window.
//
// `f0`/`f1`/`f2` are in Hz and are what the tract actually did, rather than the
// group values it was derived from. They are kept separately because the
// acoustic measure below has to render a sound, and re-deriving hertz from a
// group value would mean a second copy of the group->formant mapping that
// `senses.cpp` owns — which is exactly the sort of duplicate description that
// goes quietly out of date.
struct M3Record {
  double group[aibaby::kVocalGroups] = {};
  double act[aibaby::kVocalGroups] = {};   // the same groups read as RATES
  double amplitude = 0.0;
  double f0 = 0.0, f1 = 0.0, f2 = 0.0;
  uint64_t voiced = 0, frames = 0;
  std::vector<double> b1;
  bool slept = false;
};


// --- What does it SOUND like? ----------------------------------------------
//
// Every number this project reports about the creature's voice is a classifier
// on motor parameters, and a classifier will happily score 0.9 on a difference
// no ear can resolve. Nothing here has ever measured whether two utterances are
// *audible* as different, which for a milestone whose headline is "cube and
// ball produce distinguishable vocalisations" is the question itself.
//
// This renders a posture through the same two-formant tract the creature speaks
// with, pushes it through the same cochlea its ear uses, and takes the
// cepstrum. It is the measurement path only and never touches a brain — see the
// note on `Mfcc` for why a DCT must not feed a creature whose auditory encoder
// is tonotopic.
//
// Two honest limits. The renderer is `VowelSource`, so F3 and the bandwidths
// the browser's three-resonator voice also has are absent — the same limit the
// `--wav` files carry. And a posture is rendered as a steady vowel, which is
// what the trial actually is: 800 ms of articulator inertia over a 900-tick
// window means the tract is holding one shape, and that shape is the thing a
// listener would name.
class Timbre {
 public:
  bool configure(const aibaby::DnaAudio& audio, std::string& error) {
    if (!cochlea_.configure(audio, error)) return false;
    // Twelve coefficients is the usual speech-recognition choice and it is well
    // clear of the 24 bands, so the DCT is a rotation rather than a fit.
    if (!mfcc_.configure(cochlea_.channels(), 12, 22.0f, error)) return false;
    rate_ = audio.sample_rate;
    return true;
  }

  // Mean cepstrum over a steady vowel. Returns empty if the posture produced
  // too few frames to average.
  std::vector<double> of(double f0, double f1, double f2, double amplitude) {
    const size_t n = size_t(rate_) * 500 / 1000;  // 500 ms, ~31 mel frames
    pcm_.assign(n, 0.0f);
    VowelSource voice(rate_);
    voice.render(float(f0), float(f1), float(f2), float(amplitude), pcm_.data(), n);
    cochlea_.reset_stream();
    cochlea_.clear_frames();
    cochlea_.push(pcm_.data(), n);
    const std::vector<float>& mel = cochlea_.frames();
    const uint32_t ch = cochlea_.channels();
    const size_t frames = ch ? mel.size() / ch : 0;
    // The resonators start from silence, so the first frames are an onset
    // transient rather than the vowel. A listener naming a vowel is not
    // listening to its attack.
    const size_t skip = frames > 12 ? 6 : 0;
    if (frames <= skip) return {};
    std::vector<double> sum(mfcc_.coefficients(), 0.0);
    for (size_t f = skip; f < frames; ++f) {
      const std::vector<float>& c = mfcc_.transform(&mel[f * ch], ch);
      for (size_t k = 0; k < sum.size(); ++k) sum[k] += double(c[k]);
    }
    const double inv = 1.0 / double(frames - skip);
    for (double& v : sum) v *= inv;
    return sum;
  }

  uint32_t coefficients() const { return mfcc_.coefficients(); }

  // §41 run 2f. The RMS of the SAME waveform `frames_of` would hand the ear, so
  // that a level confound can be MEASURED and compensated rather than argued
  // about. Widening a resonator lowers its peak gain, so `bw_gain` changes the
  // output level at a FIXED `amplitude` -- and `axisamp` showed this ruler gets
  // better as level falls, which is enough to manufacture a benefit out of
  // nothing. Deriving the compensation needs the level, so the level is exposed.
  double rms_of(double f0, double f1, double f2, double f3, double bw1,
                double bw2, double bw3, double amplitude, float f3_gain,
                float bw_gain) {
    const size_t n = size_t(rate_) * 500 / 1000;  // the same 500 ms
    pcm_.assign(n, 0.0f);
    VowelSource voice;
    voice.configure(rate_, f3_gain, bw_gain);
    voice.render(float(f0), float(f1), float(f2), float(f3), float(bw1),
                 float(bw2), float(bw3), float(amplitude), pcm_.data(), n);
    double acc = 0.0;
    for (float v : pcm_) acc += double(v) * double(v);
    return n ? std::sqrt(acc / double(n)) : 0.0;
  }

  // DNA v83, for §41 run 2. The same path as `of` above, with two differences
  // that it needs and `of` must not have: the four parameters the renderer used
  // to discard, and the PER-FRAME cepstra rather than their mean.
  //
  // Per-frame because `cepstral_dprime` needs a DISTRIBUTION per class, and the
  // frame-to-frame wander of one held posture is exactly the denominator that
  // d' is supposed to have -- "how much the same sound already varies". A mean
  // would leave one sample per class and no scale to divide by.
  //
  // The gains are arguments rather than genome reads so that one run can show
  // the SAME posture pair at both settings. That contrast is the dose-response
  // which proves the renderer change did something, and it is the check whose
  // absence let f3 and the bandwidths be discarded unnoticed for the whole
  // project's history.
  std::vector<std::vector<double>> frames_of(double f0, double f1, double f2,
                                             double f3, double bw1, double bw2,
                                             double bw3, double amplitude,
                                             float f3_gain, float bw_gain) {
    const size_t n = size_t(rate_) * 500 / 1000;  // 500 ms, as `of` uses
    pcm_.assign(n, 0.0f);
    VowelSource voice;
    voice.configure(rate_, f3_gain, bw_gain);
    voice.render(float(f0), float(f1), float(f2), float(f3), float(bw1),
                 float(bw2), float(bw3), float(amplitude), pcm_.data(), n);
    cochlea_.reset_stream();
    cochlea_.clear_frames();
    cochlea_.push(pcm_.data(), n);
    const std::vector<float>& mel = cochlea_.frames();
    const uint32_t ch = cochlea_.channels();
    const size_t frames = ch ? mel.size() / ch : 0;
    const size_t skip = frames > 12 ? 6 : 0;   // the onset transient, as `of` does
    std::vector<std::vector<double>> out;
    if (frames <= skip) return out;
    for (size_t f = skip; f < frames; ++f) {
      const std::vector<float>& c = mfcc_.transform(&mel[f * ch], ch);
      out.emplace_back(c.begin(), c.end());
    }
    return out;
  }

 private:
  Cochlea cochlea_;
  Mfcc mfcc_;
  std::vector<float> pcm_;
  uint32_t rate_ = 16000;
};


// How far apart two sets of sounds are, in units of how much the creature's
// own utterances of the *same* word already wander.
//
// Each coefficient is divided by its pooled within-class spread before the
// distance is taken, which is diagonal Mahalanobis: C0 carries overall loudness
// and is numerically enormous next to C9, and an unweighted distance would be a
// loudness measure wearing a cepstrum's clothes.
//
// The result is a d-prime, and it has a meaning outside this project: at
// d' = 1 a listener gets about 76% right in a two-alternative forced choice.
// That is the bar "audibly different" should be held to, rather than a
// classifier accuracy that says nothing about ears.
//
// `unbiased` removes the estimator's floor, and it is the difference between a
// ruler that can answer this question and one that cannot. A squared
// Mahalanobis distance built from two *sample* means is positively biased: even
// for two identical distributions each coefficient contributes
// E[z_k^2] = 1/n0 + 1/n1, because that is the variance of a difference of
// sample means in sigma units. Summed over d coefficients,
//
//     E[d'^2 | identical] = d * (1/n0 + 1/n1)
//
// which at m3's ~20 probes and 12 coefficients is 2.4, i.e. d' = 1.55 — and the
// shuffled-label null measures 1.57. The floor was never a property of the
// creature. Subtracting it analytically makes two identical sounds read ~0 at
// *any* sample size, turns the shuffled row from a floor into a check, and lets
// a real separation smaller than 1.5 be seen at all.
//
// Returned as a **signed squared** distance when `unbiased` is set, not as a
// d-prime, and that is deliberate. The correction is unbiased in d'^2 and not
// in d': clamping at zero and taking a root per creature before averaging over
// creatures puts the bias straight back — measured, it left the shuffled null
// reading 0.43 instead of ~0. Callers must average the squared values across
// creatures and take the root once, at the end. Negative is a real answer here;
// it means "no separation, and the sample says so".
//
// The raw d-prime is still what comes back when `unbiased` is false, so every
// number recorded before this existed stays reproducible.
inline double cepstral_dprime(const std::vector<std::vector<double>>& x,
                              const std::vector<int>& y,
                              std::vector<double>* sigma_out = nullptr,
                              bool unbiased = false) {
  if (x.empty() || x.size() != y.size()) return 0.0;
  const size_t d = x[0].size();
  std::vector<double> mean[2] = {std::vector<double>(d, 0.0), std::vector<double>(d, 0.0)};
  double n[2] = {0.0, 0.0};
  for (size_t i = 0; i < x.size(); ++i) {
    const int c = y[i] ? 1 : 0;
    for (size_t k = 0; k < d; ++k) mean[c][k] += x[i][k];
    n[c] += 1.0;
  }
  if (n[0] < 2.0 || n[1] < 2.0) return 0.0;
  for (int c = 0; c < 2; ++c) {
    for (size_t k = 0; k < d; ++k) mean[c][k] /= n[c];
  }
  std::vector<double> var(d, 0.0);
  for (size_t i = 0; i < x.size(); ++i) {
    const int c = y[i] ? 1 : 0;
    for (size_t k = 0; k < d; ++k) {
      const double e = x[i][k] - mean[c][k];
      var[k] += e * e;
    }
  }
  const double dof = n[0] + n[1] - 2.0;
  double acc = 0.0;
  std::vector<double> sigma(d, 0.0);
  for (size_t k = 0; k < d; ++k) {
    sigma[k] = std::sqrt(var[k] / dof);
    if (sigma[k] > 1e-9) {
      const double z = (mean[0][k] - mean[1][k]) / sigma[k];
      acc += z * z;
    }
  }
  if (sigma_out) *sigma_out = sigma;
  if (unbiased) {
    // Only the dimensions that actually contributed are counted: a coefficient
    // with no spread was skipped above and carries no bias either.
    double dims = 0.0;
    for (size_t k = 0; k < d; ++k) {
      if (sigma[k] > 1e-9) dims += 1.0;
    }
    // The second-order term, and it is not negligible where this is used most.
    // sigma_k is itself estimated, and E[1/sigma_hat^2] = (1/sigma^2) *
    // dof/(dof-2), so every z^2 is inflated by that factor before it is summed.
    // At the ~200 probes of a long m3 run it is a 1% correction and ignorable;
    // at the ~20 of a short one it is 12.5%, which left the corrected null
    // reading 0.58 instead of ~0 inside verify-long — a floor again, in the
    // one place the instrument is run most often.
    const double dof = n[0] + n[1] - 2.0;
    const double inflate = dof > 2.0 ? dof / (dof - 2.0) : 1.0;
    return acc - dims * (1.0 / n[0] + 1.0 / n[1]) * inflate;  // signed d'^2
  }
  return std::sqrt(acc);
}


// The same distance between two fixed postures, measured on a ruler somebody
// else's utterances provided. This is what turns a d-prime into a sentence:
// "as different as [i] from [a]" rather than "1.7".
inline double cepstral_dprime_between(const std::vector<double>& a,
                                      const std::vector<double>& b,
                                      const std::vector<double>& sigma) {
  if (a.size() != b.size() || a.size() != sigma.size()) return 0.0;
  double acc = 0.0;
  for (size_t k = 0; k < a.size(); ++k) {
    if (sigma[k] > 1e-9) {
      const double z = (a[k] - b[k]) / sigma[k];
      acc += z * z;
    }
  }
  return std::sqrt(acc);
}


// The nine groups as CENTROIDS and the nine as RATES, scored separately on the
// same trials. Added 2026-08-19 to ask which half of a group's reading carries
// the object, now that `vision->vocal` has put an object at the larynx to
// carry. Only the centroids reach the vocal tract's articulators; if the rates
// are what carry it, the decoder is discarding the signal by construction and
// that is a fixable readout rather than a missing one.
inline std::vector<double> m3_centroid_features(const M3Record& r) {
  std::vector<double> f;
  if (r.frames == 0) return f;
  for (uint32_t g = 0; g < aibaby::kVocalGroups; ++g) f.push_back(r.group[g] / double(r.frames));
  return f;
}

inline std::vector<double> m3_activity_features(const M3Record& r) {
  std::vector<double> f;
  if (r.frames == 0) return f;
  for (uint32_t g = 0; g < aibaby::kVocalGroups; ++g) f.push_back(r.act[g] / double(r.frames));
  return f;
}

// The milestone's feature: everything the vocal tract did. Nine motor groups,
// how loud it was, and how much of the time the glottis was open.
inline std::vector<double> m3_vocal_features(const M3Record& r) {
  std::vector<double> f;
  if (r.frames == 0) return f;
  const double n = double(r.frames);
  for (uint32_t g = 0; g < aibaby::kVocalGroups; ++g) f.push_back(r.group[g] / n);
  f.push_back(r.amplitude / n);
  f.push_back(double(r.voiced) / n);
  return f;
}


// The guard: the articulator groups only — F0, the three formants, the three
// bandwidths. Loudness and voicing are dropped entirely, so this cannot pass
// on "the cube makes it noisier". It is the difference between two *sounds*
// and two amounts of sound, and M2 is the reason to insist on it: most of what
// B1 carries about an object turned out to be how hard it was working.
inline std::vector<double> m3_timbre_features(const M3Record& r) {
  std::vector<double> f;
  if (r.frames == 0) return f;
  const double n = double(r.frames);
  const uint32_t articulators[7] = {0, 2, 3, 4, 5, 6, 7};
  for (uint32_t k = 0; k < 7; ++k) f.push_back(r.group[articulators[k]] / n);
  return f;
}


struct M3Run {
  bool ok = false;
  // §82. The peak auditory drive reached while ASLEEP, after each bout's first
  // second and outside §3.6 replay. On the shipped genome it is 0 by
  // construction — `hear()` drops the frame — so a non-zero value means DNA
  // v85's dream reached the cochlea. Read-only; it changes nothing.
  double peak_audio_asleep = 0;
  // §82 stage 1, the birdsong readout. The acoustic d'^2 on the N probes
  // immediately BEFORE the sleep bout and the N immediately AFTER it, N matched
  // so the two estimates carry the same small-sample bias — scoring 168 against
  // 61 would read the difference in their corrections as a deterioration.
  // `decay_ok` is false unless there was exactly ONE bout, both windows hold at
  // least 12 probes, and both windows contain both classes.
  double dsq_pre = 0, dsq_post = 0;
  uint32_t window_n = 0, sleep_bouts = 0;
  bool decay_ok = false;
  double vocal = 0;       // held-out accuracy on the baby's voice — the milestone
  double timbre = 0;      // the same with loudness dropped
  // THE CONTROLS, AND WHICH READOUT EACH ONE BOUNDS -- because "the same again"
  // used to sit under `timbre` and read as though it controlled it, while the
  // code shuffled labels against `probe_vocal`. `timbre` had NO null for the
  // whole life of this instrument, and it is the readout with the different
  // feature matrix, so `vocal`'s control never bounded it.
  double shuffled = 0;         // probe_VOCAL with labels shuffled
  double timbre_shuffled = 0;  // probe_TIMBRE, the same permutation
  // The same trials, scored on what they SOUND like rather than on the motor
  // parameters that produced them. `acoustic` is directly comparable to
  // `vocal`; `dprime` is the one that answers the milestone's own sentence,
  // because a classifier accuracy says nothing about whether an ear could do
  // it. `anchor_*` are fixed vowel contrasts rendered through the same tract
  // and measured on this creature's own ruler, so the d-prime has a scale.
  double acoustic = 0;
  double acoustic_shuffled = 0;
  double motor_interleaved = 0;  // `vocal` on the same split, so it compares
  double dprime = 0;
  // d' estimated from a finite sample is biased upward by roughly
  // sqrt(D * (1/n_A + 1/n_B)) — with 12 coefficients and eight probes a side
  // that is about 1.7 for two IDENTICAL sounds. So the number above is
  // unreadable without this one beside it.
  double dprime_null = 0;
  // The same two quantities with that bias subtracted analytically rather than
  // merely displayed, and held as **signed d'^2** because that is the domain
  // the correction is unbiased in — averaged across creatures and rooted once,
  // by the caller. These are the ones to read: the first is what a listener
  // faces, and the second is a *check* that has to sit near zero rather than a
  // floor the signal has to clear.
  double dprime_unb_sq = 0;
  double dprime_null_unb_sq = 0;
  double anchor_ia = 0;   // [i] vs [a] — nobody would confuse these
  double anchor_near = 0; // [ɑ] vs [ʌ] — neighbours, still two vowels
  double anchor_sd = 0;   // the creature's own delivered F1 spread
  double echo = 0;        // voice *while* the word is playing: the ceiling
  double b1_shape = 0;    // B1 during a silent probe: is the shape even in there
  double alignment = 0;   // see below
  double reward = 0;      // mean |R - E[R]| actually reaching the synapses
  double reward_named = 0, reward_probe = 0;  // and its mean sign in each phase
  double curve[4] = {0, 0, 0, 0};    // alignment over each quarter of the session
  uint32_t taught[4] = {0, 0, 0, 0}; // presentations heard by the end of each
  uint32_t probes = 0, presentations = 0, skipped = 0;
};


// How far apart two sets of trials drove the voice, as a vector in feature
// space.
inline std::vector<double> mean_difference(const std::vector<std::vector<double>>& x,
                                    const std::vector<int>& y) {
  if (x.empty()) return {};
  std::vector<double> sum[2] = {std::vector<double>(x[0].size(), 0.0),
                                std::vector<double>(x[0].size(), 0.0)};
  size_t n[2] = {0, 0};
  for (size_t i = 0; i < x.size(); ++i) {
    const int c = y[i];
    ++n[c];
    for (size_t d = 0; d < x[i].size(); ++d) sum[c][d] += x[i][d];
  }
  if (n[0] == 0 || n[1] == 0) return {};
  std::vector<double> out(x[0].size(), 0.0);
  for (size_t d = 0; d < out.size(); ++d) {
    out[d] = sum[1][d] / double(n[1]) - sum[0][d] / double(n[0]);
  }
  return out;
}


// The mechanism, measured directly instead of through a classifier.
//
// Teaching is supposed to work like this: the word puts the vocal tract into a
// posture, and the picture that arrives with it learns to evoke the same one.
// So there are two directions in vocal-feature space — the one the two *words*
// drive the voice along, and the one the two *pictures* drive it along — and
// the claim is that after teaching they point the same way.
//
// Worth having because held-out accuracy over a few dozen probes is a blunt
// instrument: it is quantised to 1/n, and it throws away the size and the
// direction of the effect. A cosine over the same trials uses all of both, and
// it can say "moving the right way, not yet far enough", which an accuracy of
// 0.52 cannot.
inline double alignment(const std::vector<double>& a, const std::vector<double>& b) {
  if (a.size() != b.size() || a.empty()) return 0.0;
  double dot = 0.0, na = 0.0, nb = 0.0;
  for (size_t i = 0; i < a.size(); ++i) {
    dot += a[i] * b[i];
    na += a[i] * a[i];
    nb += b[i] * b[i];
  }
  if (na <= 0.0 || nb <= 0.0) return 0.0;
  return dot / (std::sqrt(na) * std::sqrt(nb));
}


// One creature, one upbringing.
//
// `paired` is the experiment: the word the caregiver says is the object's name.
// When it is false the caregiver says a word drawn independently of what is in
// front of the baby — the same objects, the same two words in the same
// proportions, the same praise, and no consistent relationship between them.
// That is the control that makes the number mean something: a creature whose
// two shapes already drive its voice apart before any teaching would score
// just as well in both conditions, and would have learned nothing.
// How the caregiver behaves while naming things. Reward is the gate on
// three-factor learning (§3.1), and where that gate opens relative to the
// teaching decides what gets written — so it is a parameter of the experiment,
// not a constant buried in it.
struct Caregiver {
  float praise = kPraiseValue;   // 0 leaves curiosity as the only reward
  uint64_t period = kFeedbackPeriodTicks;
};


constexpr uint32_t kM3Replicates = 5;


// --- Two things every scored table has to carry --------------------------
//
// Both of these exist because of a specific wrong answer that was believed for
// most of a day, and neither was caught by the experiment suite: in each case
// the number sat next to the control that refuted it and the control was not
// read. Making the instrument say it out loud is the only version of this that
// survives a tired reader.


// Who produced this table, and off which trial sequence.
//
// An arm scored 0.871 on apicalprobe against a 0.820 baseline from m3probe and
// was recorded as an improvement. Re-run with one instrument on both arms it
// was 0.813 against 0.820 — nothing. The probes derive their trial RNG from the
// genome seed by different constants, so they draw different toys in a
// different order, and at 300 trials that alone is worth about +/-0.05. Two
// numbers from two probes cannot share a column, and the only reliable way to
// enforce that is to make the instrument visible on every table it prints.
inline void instrument(const char* probe, uint64_t trial_seed, uint64_t count,
                       const char* unit) {
  std::printf("  instrument        %s   trial seed %016llx   %llu %s\n", probe,
              (unsigned long long)trial_seed, (unsigned long long)count, unit);
  std::printf("                    another probe is another trial sequence: its numbers\n"
              "                    are not comparable with these (~0.05 at 300 trials)\n");
}


// Which module the context index is read from, printed by every experiment that
// sets the index's RESOLUTION and inherits its SIGNAL.
//
// `tools/audit_inherited.py` lists five functions that write `context_slots` and
// never write `context_source`. They also inject a CtxDrive, and the inherited
// source decides whether that drive is visible to the index at all: source 0 or 1
// reads the CONTEXT module, which is where the drive lands, while >= 2 reads the
// AUDITORY module, which the drive never touches. So the same experiment code is
// an oracle on one genome and a derived-index run on another, under one arm name.
//
// It has already been wrong once in this project's record. `ctxgrid`'s "oracle"
// arm reads ctx_match 0.7498 on results/ctxgrid.toml where `ctxfour`'s genuine one
// reads 1.000 — the arm was running the creature's own derived index while being
// named and cited as a ceiling. The standing prohibition that came out of it is
// "do not trust an arm's label over its ctx_match", and a prohibition no log can
// be checked against is not enforceable: the log has to say the source.
//
// DISCLOSURE ONLY. It changes no behaviour and no number, which is the point — the
// experiments it was added to have published results, and a reader reinterpreting
// those logs needs them to stay comparable with the runs that produced them.
inline void disclose_index_source(const aibaby::Dna& dna, const char* probe) {
  const uint32_t csrc = dna.header().exploration.context_source;
  std::printf("  INDEX SOURCE %u, inherited from the genome and NOT set by %s.\n"
              "  %s\n"
              "  An \"oracle\" arm is only an oracle when the drive and the index use the\n"
              "  SAME module: ctx_match reads 1.000 for a genuine host-written index and\n"
              "  well below it for a derived one.\n",
              csrc, probe,
              csrc >= 2u
                  ? "The index reads the AUDITORY module, so a CtxDrive injected into the\n"
                    "  context module is IGNORED by it -- such an arm is DERIVED, not an\n"
                    "  oracle."
                  : "The index reads the CONTEXT module, which is where a CtxDrive\n"
                    "  injects -- a host-written arm here is a genuine oracle.");
}


// The row that is known to carry the signal, checked before anything is read
// off the rows that are not.
//
// A null is only evidence about the creature if the instrument could have seen
// a positive. eligprobe reads its size-matched arcuate — a tract that certainly
// carries a conditional trace — at 0.570 against a chance of 0.510 at the
// default tick count, and at 0.892 at 600k. A whole DNA v26 sweep was run and
// discarded at the first number, and the table it printed looked entirely
// normal. Returning false makes the experiment red, because a probe that cannot
// see is a broken instrument and not a result.
inline bool positive_control(const char* probe, const char* row, double value,
                             double floor, const char* remedy) {
  if (value >= floor) return true;
  std::printf("\n  UNDERPOWERED — %s's positive control (%s) reads %.3f,\n"
              "  under the %.3f this instrument needs. That row is KNOWN to carry\n"
              "  the signal, so every null above is a fact about the instrument and\n"
              "  not about the creature. %s\n",
              probe, row, value, floor, remedy);
  return false;
}


// Defined in experiments_milestones.cpp.
bool run_determinism(const std::vector<uint8_t>&, uint64_t, bool, uint64_t* hash_out = nullptr);
bool run_audio(const std::vector<uint8_t>&, uint64_t, bool);
bool run_vision(const std::vector<uint8_t>&, uint64_t, bool);
bool run_sleep(const std::vector<uint8_t>&, uint64_t, bool);
bool run_babble(const std::vector<uint8_t>&, uint64_t, bool, const Capture&);
bool run_m2(const std::vector<uint8_t>&, uint64_t, bool);
bool run_imitate(const std::vector<uint8_t>&, uint64_t, bool);
bool run_turntake(const std::vector<uint8_t>&, uint64_t, bool);
bool run_vocallearn(const std::vector<uint8_t>&, uint64_t, bool);
bool run_teachsound(const std::vector<uint8_t>&, uint64_t, bool, const Capture&);
bool run_retain(const std::vector<uint8_t>&, uint64_t, bool);
bool run_capacity(const std::vector<uint8_t>&, uint64_t, bool);
bool run_credit(const std::vector<uint8_t>&, uint64_t, bool);
bool run_driftprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_metaprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_trajprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_vocab(const std::vector<uint8_t>&, uint64_t, bool);
bool run_seqprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_topoprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_m3(const std::vector<uint8_t>&, uint64_t, const Caregiver&, uint32_t, bool,
            const Capture&);
bool run_dreamprobe(const std::vector<uint8_t>&, uint64_t, bool);  // §82
bool run_dreamsmoke(const std::vector<uint8_t>&, uint64_t, bool);  // §82
bool run_interoprobe(const std::vector<uint8_t>&, uint64_t, bool);     // §83 G-INTERO
bool run_sleepdecay(const std::vector<uint8_t>&, uint64_t, bool);      // §82 stage 1
bool run_sleepdecaylong(const std::vector<uint8_t>&, uint64_t, bool);  // §82 stage 1, re-powered
bool run_facilprobe(const std::vector<uint8_t>&, uint64_t, bool);      // §84 facilitation
bool run_facilquiet(const std::vector<uint8_t>&, uint64_t, bool);      // §85 silenced control
bool run_comprobe(const std::vector<uint8_t>&, uint64_t, bool);       // §87 stage 2
bool run_comnoise(const std::vector<uint8_t>&, uint64_t, bool);       // §87 stage 3
bool run_comquiet(const std::vector<uint8_t>&, uint64_t, bool);       // §88
bool run_comcount(const std::vector<uint8_t>&, uint64_t, bool);       // §89
bool run_novpre(const std::vector<uint8_t>&, uint64_t, bool);         // §90 stage 0
bool run_novans(const std::vector<uint8_t>&, uint64_t, bool);         // §90 stage 1
bool run_novonset(const std::vector<uint8_t>&, uint64_t, bool);       // §91
bool run_shipcost(const std::vector<uint8_t>&, uint64_t, bool);       // §92
bool run_shipcost_op(const std::vector<uint8_t>&, uint64_t, bool);    // §94 -> §92 s2
bool run_calcmp(const std::vector<uint8_t>&, uint64_t, bool);         // §93
bool run_calop(const std::vector<uint8_t>&, uint64_t, bool);          // §94
bool run_calseedspre(const std::vector<uint8_t>&, uint64_t, bool);    // §95 stage 0
bool run_calseeds(const std::vector<uint8_t>&, uint64_t, bool);       // §95 stage 1
bool run_calmean(const std::vector<uint8_t>&, uint64_t, bool);        // §96
bool run_calmeanfresh(const std::vector<uint8_t>&, uint64_t, bool);   // §97 stage 1
bool run_calderive(const std::vector<uint8_t>&, uint64_t, bool);      // §97 stage 0
bool run_echopowpre(const std::vector<uint8_t>&, uint64_t, bool);     // §97 stage 3b, stage 0
bool run_echopow(const std::vector<uint8_t>&, uint64_t, bool);        // §97 stage 3b, stage 1
bool run_g2condpowpre(const std::vector<uint8_t>&, uint64_t, bool);   // §98 stage 0 pre-flight
bool run_g2condpow(const std::vector<uint8_t>&, uint64_t, bool);      // §98 stage 0 measurement
bool run_g2poolpre(const std::vector<uint8_t>&, uint64_t, bool);      // §98 stage 1 pre-flight
bool run_g2pool(const std::vector<uint8_t>&, uint64_t, bool);         // §98 stage 1 measurement
bool run_g2mixpre(const std::vector<uint8_t>&, uint64_t, bool);       // §98 stage 1b pre-flight
bool run_g2mix(const std::vector<uint8_t>&, uint64_t, bool);          // §98 stage 1b measurement
bool run_g2s2pre(const std::vector<uint8_t>&, uint64_t, bool);       // §98 stage 2 pre-flight
bool run_g2s2(const std::vector<uint8_t>&, uint64_t, bool);          // §98 stage 2 measurement
bool run_pwbpre(const std::vector<uint8_t>&, uint64_t, bool);        // §99 DRAFT pre-flight
bool run_pwb(const std::vector<uint8_t>&, uint64_t, bool);           // §99 DRAFT measurement
bool run_g2nullpre(const std::vector<uint8_t>&, uint64_t, bool);     // §100 pre-flight
bool run_g2null(const std::vector<uint8_t>&, uint64_t, bool);        // §100 measurement
bool run_g2nullread(const std::vector<uint8_t>&, uint64_t, bool);    // §100 reading branches
bool run_g2centrepre(const std::vector<uint8_t>&, uint64_t, bool);   // §101 pre-flight (draft, flagged)
bool run_g2centre(const std::vector<uint8_t>&, uint64_t, bool);      // §101 measurement (draft, flagged)
bool run_g2centreread(const std::vector<uint8_t>&, uint64_t, bool);  // §101 reading branches
bool run_g2tractpre(const std::vector<uint8_t>&, uint64_t, bool);   // §102 pre-flight
bool run_g2tract(const std::vector<uint8_t>&, uint64_t, bool);      // §102 measurement
bool run_g2tractread(const std::vector<uint8_t>&, uint64_t, bool);  // §102 reading branches
bool run_g2ctractpre(const std::vector<uint8_t>&, uint64_t, bool);   // §103 pre-flight
bool run_g2ctract(const std::vector<uint8_t>&, uint64_t, bool);      // §103 measurement
bool run_g2ctractread(const std::vector<uint8_t>&, uint64_t, bool);  // §103 margin rule + branches
bool run_g2criticpre(const std::vector<uint8_t>&, uint64_t, bool);   // §104 pre-flight
bool run_g2critic(const std::vector<uint8_t>&, uint64_t, bool);      // §104 measurement
bool run_g2criticread(const std::vector<uint8_t>&, uint64_t, bool);  // §104 identities + branches
bool run_g2shippre(const std::vector<uint8_t>&, uint64_t, bool);     // §106 pre-flight
bool run_g2ship(const std::vector<uint8_t>&, uint64_t, bool);        // §106 measurement
bool run_g2shipread(const std::vector<uint8_t>&, uint64_t, bool);    // §106 branches + power table
bool run_g2ctxpre(const std::vector<uint8_t>&, uint64_t, bool);      // §109 pre-flight
bool run_g2ctx(const std::vector<uint8_t>&, uint64_t, bool);         // §109 measurement
bool run_g2ctxread(const std::vector<uint8_t>&, uint64_t, bool);     // §109 index score + branches
bool run_d2count(const std::vector<uint8_t>&, uint64_t, bool);       // D2 draft's desk count
bool run_eibatpre(const std::vector<uint8_t>&, uint64_t, bool);      // §110 Stage 1 pre-flight
bool run_eibat(const std::vector<uint8_t>&, uint64_t, bool);         // §110 Stage 1
bool run_eibatread(const std::vector<uint8_t>&, uint64_t, bool);     // §110 Stage 1 unit tests
bool run_eibatfid(const std::vector<uint8_t>&, uint64_t, bool);      // §110 amendment OFF fidelity
bool run_eibatreprice(const std::vector<uint8_t>&, uint64_t, bool);   // §110 re-pricing, table
bool run_eibatrepricefac(const std::vector<uint8_t>&, uint64_t, bool);  // §110 re-pricing, factored
bool run_eibatreprice7(const std::vector<uint8_t>&, uint64_t, bool);    // §110 re-pricing, the seven
bool run_factorchk(const std::vector<uint8_t>&, uint64_t, bool);     // §111 build checks
bool run_g2facpre(const std::vector<uint8_t>&, uint64_t, bool);      // §111 pre-flight
bool run_g2fac(const std::vector<uint8_t>&, uint64_t, bool);         // §111 measurement
bool run_g2facread(const std::vector<uint8_t>&, uint64_t, bool);     // §111 unit tests
bool run_probe1cons(const std::vector<uint8_t>&, uint64_t, bool);    // probe 1 (exploration)
bool run_probe2tau(const std::vector<uint8_t>&, uint64_t, bool);     // probe 2 (exploration)
bool run_probe2ident(const std::vector<uint8_t>&, uint64_t, bool);   // probe 2 identity check
bool run_probe3slots(const std::vector<uint8_t>&, uint64_t, bool);   // probe 3 (exploration)
bool run_probe4soft(const std::vector<uint8_t>&, uint64_t, bool);    // probe 4 (exploration)
bool run_probe5row(const std::vector<uint8_t>&, uint64_t, bool);     // probe 5 (exploration)
bool run_probe6oracle(const std::vector<uint8_t>&, uint64_t, bool);  // probe 6 (exploration)
bool run_probe7collapse(const std::vector<uint8_t>&, uint64_t, bool);  // probe 7 (exploration)
bool run_probe8seed(const std::vector<uint8_t>&, uint64_t, bool);  // probe 8 part 0 (exploration)
bool run_probe9level(const std::vector<uint8_t>&, uint64_t, bool);  // probe 9 (exploration)
bool run_probe10split(const std::vector<uint8_t>&, uint64_t, bool);  // probe 10 (exploration)
bool run_probe11centre(const std::vector<uint8_t>&, uint64_t, bool);  // probe 11 (exploration)
bool run_probe12fixed(const std::vector<uint8_t>&, uint64_t, bool);   // probe 12 (exploration)
bool run_probe13leak(const std::vector<uint8_t>&, uint64_t, bool);    // probe 13 (exploration)
bool run_probe14leak(const std::vector<uint8_t>&, uint64_t, bool);    // probe 14 (exploration)
bool run_probe15readout(const std::vector<uint8_t>&, uint64_t, bool); // probe 15 (exploration)
bool run_probe17fixed(const std::vector<uint8_t>&, uint64_t, bool);   // probe 17 (exploration)
bool run_probe18ladder(const std::vector<uint8_t>&, uint64_t, bool);  // probe 18 (exploration)
bool run_probe19upper(const std::vector<uint8_t>&, uint64_t, bool);  // probe 19 (exploration)
bool run_probe20sep(const std::vector<uint8_t>&, uint64_t, bool);  // probe 20 (exploration)
bool run_rowsharechk(const std::vector<uint8_t>&, uint64_t, bool);  // DNA v86 build checks
bool run_s112share(const std::vector<uint8_t>&, uint64_t, bool);  // §112 (ship track)
bool run_s112read(const std::vector<uint8_t>&, uint64_t, bool);   // §112 labels as unit tests
bool run_s113price(const std::vector<uint8_t>&, uint64_t, bool);  // §113 step B
bool run_s113bat(const std::vector<uint8_t>&, uint64_t, bool);    // §113 step C
bool run_s113read(const std::vector<uint8_t>&, uint64_t, bool);   // §113 rule as unit tests
bool run_probe21crit(const std::vector<uint8_t>&, uint64_t, bool);  // probe 21 (exploration)
bool run_probe22zero(const std::vector<uint8_t>&, uint64_t, bool);  // probe 22 (exploration)
bool run_probe23vs(const std::vector<uint8_t>&, uint64_t, bool);    // probe 23 (exploration)
bool run_zerosumchk(const std::vector<uint8_t>&, uint64_t, bool);  // DNA v87 build checks
bool run_s114zs(const std::vector<uint8_t>&, uint64_t, bool);      // §114 (ship track)
bool run_s114read(const std::vector<uint8_t>&, uint64_t, bool);    // §114 labels as unit tests
bool run_probe24kpp(const std::vector<uint8_t>&, uint64_t, bool);  // probe 24 (exploration)
bool run_probe25dies(const std::vector<uint8_t>&, uint64_t, bool);  // probe 25 (exploration)
bool run_probe26repl(const std::vector<uint8_t>&, uint64_t, bool);  // probe 26 (exploration)
bool run_probe27census(const std::vector<uint8_t>&, uint64_t, bool);  // probe 27 (exploration)
bool run_probe28clear(const std::vector<uint8_t>&, uint64_t, bool);   // probe 28 (exploration)
bool run_replacechk(const std::vector<uint8_t>&, uint64_t, bool);    // §115 step 1 (DNA v88)
bool run_s115census(const std::vector<uint8_t>&, uint64_t, bool);    // §115 step 2 (ship track)
bool run_s115census2(const std::vector<uint8_t>&, uint64_t, bool);   // §115 step 2, run 2
bool run_s115bat(const std::vector<uint8_t>&, uint64_t, bool);       // §115 step 3
bool run_probe29idle(const std::vector<uint8_t>&, uint64_t, bool);   // probe 29
bool run_probe30gate(const std::vector<uint8_t>&, uint64_t, bool);   // probe 30 stage A
bool run_probe31drift(const std::vector<uint8_t>&, uint64_t, bool);  // probe 31
bool run_probe32push(const std::vector<uint8_t>&, uint64_t, bool);   // probe 32
bool run_probe33listen(const std::vector<uint8_t>&, uint64_t, bool);  // probe 33
bool run_probe34self(const std::vector<uint8_t>&, uint64_t, bool);    // probe 34
bool run_probe35three(const std::vector<uint8_t>&, uint64_t, bool);   // probe 35
bool run_probe35run2(const std::vector<uint8_t>&, uint64_t, bool);    // probe 35, run 2
bool run_probe36lesson(const std::vector<uint8_t>&, uint64_t, bool);  // probe 36
bool run_probe36run2(const std::vector<uint8_t>&, uint64_t, bool);    // probe 36, run 2
bool run_probe37voice(const std::vector<uint8_t>&, uint64_t, bool);   // probe 37
bool run_probe38pitch(const std::vector<uint8_t>&, uint64_t, bool);   // probe 38
bool run_probe39pair(const std::vector<uint8_t>&, uint64_t, bool);    // probe 39
bool run_probe40voices(const std::vector<uint8_t>&, uint64_t, bool);  // probe 40
bool run_probe41sorter(const std::vector<uint8_t>&, uint64_t, bool);  // probe 41
bool run_probe42price(const std::vector<uint8_t>&, uint64_t, bool);  // probe 42
bool run_probe43sleep(const std::vector<uint8_t>&, uint64_t, bool);  // probe 43
bool run_probe44slot(const std::vector<uint8_t>&, uint64_t, bool);   // probe 44
bool run_probe45long(const std::vector<uint8_t>&, uint64_t, bool);   // probe 45
bool run_probe46pause(const std::vector<uint8_t>&, uint64_t, bool);  // probe 46
bool run_probe47step(const std::vector<uint8_t>&, uint64_t, bool);   // probe 47
bool run_probe47run2(const std::vector<uint8_t>&, uint64_t, bool);   // probe 47, run 2
bool run_rowstepchk(const std::vector<uint8_t>&, uint64_t, bool);    // §116 step 1 (DNA v89)
bool run_s116benefit(const std::vector<uint8_t>&, uint64_t, bool);   // §116 step 2
bool run_s116price(const std::vector<uint8_t>&, uint64_t, bool);     // §116 step 3, step B
bool run_s116bat(const std::vector<uint8_t>&, uint64_t, bool);       // §116 step 4
bool run_probe48echo(const std::vector<uint8_t>&, uint64_t, bool);   // PROBE 48
bool run_probe49self(const std::vector<uint8_t>&, uint64_t, bool);   // PROBE 49
bool run_probe16split(const std::vector<uint8_t>&, uint64_t, bool);   // probe 16 (exploration)
bool run_criticinert(const std::vector<uint8_t>&, uint64_t, bool);   // §107 A2
bool run_criticspot(const std::vector<uint8_t>&, uint64_t, bool);    // §107 A3
bool run_criticreplay(const std::vector<uint8_t>&, uint64_t, bool);  // §107 B-REPLAY
bool run_critbatpre(const std::vector<uint8_t>&, uint64_t, bool);    // §107 pre-flight
bool run_critbat(const std::vector<uint8_t>&, uint64_t, bool);       // §107 battery
bool run_critbatread(const std::vector<uint8_t>&, uint64_t, bool);   // §107 unit tests
bool run_g2kcriticpre(const std::vector<uint8_t>&, uint64_t, bool);  // §105 pre-flight
bool run_g2kcritic(const std::vector<uint8_t>&, uint64_t, bool);     // §105 measurement
bool run_g2kcriticread(const std::vector<uint8_t>&, uint64_t, bool); // §105 unit tests
bool run_g2nowpre(const std::vector<uint8_t>&, uint64_t, bool);       // §98 timing stage T pre-flight
bool run_g2now(const std::vector<uint8_t>&, uint64_t, bool);          // §98 timing stage T measurement
bool run_g2(const std::vector<uint8_t>&, uint64_t, bool, const Regime&);
bool run_g4(const std::vector<uint8_t>&, uint64_t, bool);
bool run_calibrate(const std::vector<uint8_t>&, uint64_t, bool);
bool run_snapshot(const std::vector<uint8_t>&, uint64_t, bool);
bool run_thrpatch(const std::vector<uint8_t>&, uint64_t, bool);
bool run_footprint(const std::vector<uint8_t>&, uint64_t, bool);
bool run_shapeprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_vocabcurve(const std::vector<uint8_t>&, uint64_t, bool);
bool run_curriculum(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxlearn(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ipctx(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxbias(const std::vector<uint8_t>&, uint64_t, bool);
bool run_areax(const std::vector<uint8_t>&, uint64_t, bool);
bool run_rpeprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxsrc(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxself(const std::vector<uint8_t>&, uint64_t, bool);
bool run_partprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxfour(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxscale(const std::vector<uint8_t>&, uint64_t, bool);
bool run_boundprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_baseprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_bankprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxgain(const std::vector<uint8_t>&, uint64_t, bool);
bool run_baseref(const std::vector<uint8_t>&, uint64_t, bool);
bool run_poolbeta(const std::vector<uint8_t>&, uint64_t, bool);
bool run_stageprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ippool(const std::vector<uint8_t>&, uint64_t, bool);
bool run_interleave(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxretain(const std::vector<uint8_t>&, uint64_t, bool);
bool run_maskretain(const std::vector<uint8_t>&, uint64_t, bool);
bool run_orthovocab(const std::vector<uint8_t>&, uint64_t, bool);
bool run_movability(const std::vector<uint8_t>&, uint64_t, bool);
bool run_orthoname(const std::vector<uint8_t>&, uint64_t, bool);
bool run_travelsweep(const std::vector<uint8_t>&, uint64_t, bool);
bool run_absbar(const std::vector<uint8_t>&, uint64_t, bool);
bool run_staircase(const std::vector<uint8_t>&, uint64_t, bool);
bool run_chase(const std::vector<uint8_t>&, uint64_t, bool);
bool run_compartprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_blockfloor(const std::vector<uint8_t>&, uint64_t, bool);
bool run_blockwhere(const std::vector<uint8_t>&, uint64_t, bool);
bool run_phaseteach(const std::vector<uint8_t>&, uint64_t, bool);
bool run_hcsweep(const std::vector<uint8_t>&, uint64_t, bool);
bool run_phasemask(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axisphase(const std::vector<uint8_t>&, uint64_t, bool);
bool run_tutor(const std::vector<uint8_t>&, uint64_t, bool);
bool run_tutorchain(const std::vector<uint8_t>&, uint64_t, bool);
bool run_tutorwide(const std::vector<uint8_t>&, uint64_t, bool);
bool run_tutorgrid(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxfactor(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxaxis(const std::vector<uint8_t>&, uint64_t, bool);
bool run_cost(const std::vector<uint8_t>&, uint64_t, bool);
bool run_leakprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_duty(const std::vector<uint8_t>&, uint64_t, bool);
bool run_dutyname(const std::vector<uint8_t>&, uint64_t, bool);
bool run_blockanchor(const std::vector<uint8_t>&, uint64_t, bool);
bool run_leverprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_blockflip(const std::vector<uint8_t>&, uint64_t, bool);
bool run_gapwrite(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axiscollide(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axisfree(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axispower(const std::vector<uint8_t>&, uint64_t, bool);
bool run_bumpwalk(const std::vector<uint8_t>&, uint64_t, bool);
bool run_babblerhythm(const std::vector<uint8_t>&, uint64_t, bool);
bool run_framecopy(const std::vector<uint8_t>&, uint64_t, bool);
bool run_framehold(const std::vector<uint8_t>&, uint64_t, bool);
bool run_glide(const std::vector<uint8_t>&, uint64_t, bool);
bool run_selfloop(const std::vector<uint8_t>&, uint64_t, bool);
bool run_salience(const std::vector<uint8_t>&, uint64_t, bool);
bool run_salrew(const std::vector<uint8_t>&, uint64_t, bool);
bool run_syllf1(const std::vector<uint8_t>&, uint64_t, bool);
bool run_syllf1b(const std::vector<uint8_t>&, uint64_t, bool);
bool run_voiceprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_adaptclock(const std::vector<uint8_t>&, uint64_t, bool);
bool run_halfcenter(const std::vector<uint8_t>&, uint64_t, bool);
bool run_regionband(const std::vector<uint8_t>&, uint64_t, bool);
bool run_credgate(const std::vector<uint8_t>&, uint64_t, bool);
bool run_vigmile(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxfeat(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxpc(const std::vector<uint8_t>&, uint64_t, bool);
bool run_pgprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_g2cond(const std::vector<uint8_t>&, uint64_t, bool);
bool run_coderprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_selfcode(const std::vector<uint8_t>&, uint64_t, bool);
bool run_aimgain(const std::vector<uint8_t>&, uint64_t, bool);
bool run_aimhold(const std::vector<uint8_t>&, uint64_t, bool);
bool run_aimfloor(const std::vector<uint8_t>&, uint64_t, bool);
bool run_aimsense(const std::vector<uint8_t>&, uint64_t, bool);
bool run_sensefit(const std::vector<uint8_t>&, uint64_t, bool);
bool run_aimslice(const std::vector<uint8_t>&, uint64_t, bool);
bool run_aimaxes(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axisgrid(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axisear(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axisjit(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axislev(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axisamp(const std::vector<uint8_t>&, uint64_t, bool);
bool run_axisbw2(const std::vector<uint8_t>&, uint64_t, bool);
bool run_bitsnr(const std::vector<uint8_t>&, uint64_t, bool);
bool run_f3name(const std::vector<uint8_t>&, uint64_t, bool);
bool run_f3grid(const std::vector<uint8_t>&, uint64_t, bool);
bool run_f3comp(const std::vector<uint8_t>&, uint64_t, bool);
bool run_f3seq(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxgrid(const std::vector<uint8_t>&, uint64_t, bool);
bool run_echoname(const std::vector<uint8_t>&, uint64_t, bool);
bool run_dirbudget(const std::vector<uint8_t>&, uint64_t, bool);
bool run_dlvry(const std::vector<uint8_t>&, uint64_t, bool);
bool run_silence(const std::vector<uint8_t>&, uint64_t, bool);
bool run_quietecho(const std::vector<uint8_t>&, uint64_t, bool);
bool run_exsweep(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxvocab(const std::vector<uint8_t>&, uint64_t, bool);

// What `m3probe` measured, keyed by module name, for a caller that needs the
// numbers rather than the table. It is an out-parameter on the existing runner
// rather than a second session function on purpose: two implementations of one
// measurement drift apart, which is the exact failure `restate` exists to
// catch, and it would be absurd for the drift detector to introduce one.
struct M3ProbeScores {
  struct Row {
    std::string module;
    double per_neuron = 0;
    double interleaved = 0;
  };
  std::vector<Row> visual;    // two shapes in silence
  std::vector<Row> auditory;  // two words to an empty field

  double get(bool vis, const char* name, bool interleaved = false) const {
    for (const Row& r : (vis ? visual : auditory)) {
      if (r.module == name) return interleaved ? r.interleaved : r.per_neuron;
    }
    return -1.0;  // "not measured" is distinguishable from any real score
  }
};

// Defined in experiments_probes.cpp.
bool run_v1probe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_m3probe(const std::vector<uint8_t>&, uint64_t, bool, M3ProbeScores* = nullptr);
bool run_restate(const std::vector<uint8_t>&, uint64_t, bool);
bool run_g3probe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_pcprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_audprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_eligprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_dwprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_projprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_condprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_pairprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_apicalprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_oscprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_gazeprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_invprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_visprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_objname(const std::vector<uint8_t>&, uint64_t, bool);
bool run_objword(const std::vector<uint8_t>&, uint64_t, bool);
bool run_wordruler(const std::vector<uint8_t>&, uint64_t, bool);
bool run_slotdose(const std::vector<uint8_t>&, uint64_t, bool);
bool run_writerate(const std::vector<uint8_t>&, uint64_t, bool);
bool run_switchrate(const std::vector<uint8_t>&, uint64_t, bool);
bool run_slotdrift(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ctxfreeze(const std::vector<uint8_t>&, uint64_t, bool);
bool run_slotwin(const std::vector<uint8_t>&, uint64_t, bool);
bool run_slotmat(const std::vector<uint8_t>&, uint64_t, bool);
bool run_slotexp(const std::vector<uint8_t>&, uint64_t, bool);
bool run_hush(const std::vector<uint8_t>&, uint64_t, bool);
bool run_hushgate(const std::vector<uint8_t>&, uint64_t, bool);
bool run_samediff(const std::vector<uint8_t>&, uint64_t, bool);
bool run_echopred(const std::vector<uint8_t>&, uint64_t, bool);
bool run_overlapgate(const std::vector<uint8_t>&, uint64_t, bool);
bool run_repdrift(const std::vector<uint8_t>&, uint64_t, bool);
bool run_cpprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_stpprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_burstprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_pruneprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_tauprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_ipprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_mechverify(const std::vector<uint8_t>&, uint64_t, bool);
bool run_errprobe(const std::vector<uint8_t>&, uint64_t, bool);
bool run_relayprobe(const std::vector<uint8_t>&, uint64_t, bool);

}  // namespace aibaby_host

#endif  // AIBABY_HOST_EXPERIMENTS_COMMON_H
