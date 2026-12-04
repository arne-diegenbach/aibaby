// §105, behind a flag. A VALUE critic: what the creature expects the caregiver to
// say, predicted from what it has heard, and subtracted from what she does say.
//
// NOT the curiosity `Critic` (critic.h). That one is a forward model of the next
// sound and pays out learning progress. This one predicts PRAISE, and its only
// output is the number `Brain::praise` subtracts. Like that one it never sends a
// spike anywhere, so it pays no awake-spike fatigue tax (§83).
//
// It is §104's harness critic (`G2Critic`) without the harness's clock:
//   - INPUT: the auditory module's spikes, binned into kCriticBins, counted only
//     on ticks when the creature is awake AND its glottis is closed. That is a
//     corollary-discharge gate (Eliades & Wang 2003; Crapse & Sommer 2008): the
//     creature's own vocal state, not a trial clock, keeps its voice out.
//   - WHEN: praise arrives in BOUTS. A praise event more than kValueCriticGapMs
//     after the previous one starts a bout, and the critic LATCHES there:
//     features x = (counts since the last latch - their cumulative mean over
//     earlier latches), scaled to unit length, and V = b + w.x. Every event in
//     the bout is delivered as raw - V.
//   - LEARNING: when the NEXT bout starts, the finished bout's mean RAW value f
//     updates it: e = f - V, b += alpha e / 2, w += alpha e x / 2 (§101's and
//     §104's rule, alpha = 1/3). No event is ever centred by a V that has seen it.
//
// OFF (`neuromod.pad` = 0, every shipped genome) it is never touched: no state
// changes, nothing is written to a snapshot, and `Brain::praise` is what it was.
// State is inline (~100 floats), not in the arena, so turning it on re-rolls
// neither the wiring nor the noise.

#ifndef AIBABY_VALUE_CRITIC_H
#define AIBABY_VALUE_CRITIC_H

#include "aibaby/config.h"
#include "aibaby/network.h"

namespace aibaby {

class SnapshotReader;
class SnapshotWriter;

class ValueCritic {
 public:
  // The auditory module's index, and the bout gap in ticks. The module's range is
  // re-read every tick, as §104's harness read it, because M4 growth moves it.
  void configure(uint32_t module, uint64_t gap_ticks);
  void set_gap_ticks(uint64_t gap_ticks) { gap_ticks_ = gap_ticks; }

  // Every tick, after the network has stepped. Counts this tick's auditory
  // spikes into the accumulator if and only if `gate_open`.
  void hear(const Network& net, bool gate_open);

  // One caregiver judgement, `raw` already clamped to [-1, 1], arriving at
  // `tick`. Latches (and learns from the previous bout) when it starts a bout.
  // Returns raw - V, unclamped; the caller clamps.
  Scalar judge(Scalar raw, uint64_t tick);

  // Read-only accessors, for the harness's ledger and for G-BOUT.
  Scalar value() const { return v_; }       // V of the current bout
  Scalar bias() const { return b_; }
  Scalar wnorm() const;
  uint64_t bouts() const { return bouts_; }
  Scalar heard() const;                      // total of the open accumulator
  const Scalar* features() const { return x_; }

  // Test seam: add `c` to accumulator bin `bin`, as hear() would.
  void add(uint32_t bin, Scalar c) {
    if (bin < kCriticBins) acc_[bin] += c;
  }

  void save_state(SnapshotWriter& w) const;
  void load_state(SnapshotReader& r);

 private:
  void latch();
  Scalar predict(const Scalar* x) const;

  Scalar w_[kCriticBins] = {};
  Scalar b_ = kZero;
  Scalar cbar_[kCriticBins] = {};   // cumulative mean of earlier latches' counts
  Scalar acc_[kCriticBins] = {};    // counts since the last latch
  Scalar x_[kCriticBins] = {};      // the current bout's features
  Scalar v_ = kZero;                // the current bout's V
  Scalar bout_sum_ = kZero;         // the current bout's raw values
  uint32_t bout_n_ = 0;
  uint64_t seen_ = 0;               // latches folded into cbar_
  uint64_t bouts_ = 0;
  uint64_t last_tick_ = 0;
  uint32_t module_ = 0;
  bool configured_ = false;
  uint64_t gap_ticks_ = 0;
};

}  // namespace aibaby

#endif  // AIBABY_VALUE_CRITIC_H
