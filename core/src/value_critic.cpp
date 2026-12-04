#include "aibaby/value_critic.h"

#include <math.h>  // sqrtf, at a bout latch only: never on the tick path

#include "aibaby/snapshot_io.h"

namespace aibaby {

void ValueCritic::configure(uint32_t module, uint64_t gap_ticks) {
  module_ = module;
  configured_ = true;
  gap_ticks_ = gap_ticks;
}

void ValueCritic::hear(const Network& net, bool gate_open) {
  if (!gate_open || !configured_) return;
  const ModuleState& ms = net.module(module_);
  if (ms.count == 0) return;
  const uint32_t* fired = net.spikes();
  const uint32_t n = net.spike_count();
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t i = fired[k];
    if (i >= ms.begin && i < ms.begin + ms.count) {
      // The same binning as G2Critic's harness.
      acc_[((i - ms.begin) * kCriticBins) / ms.count] += kOne;
    }
  }
}

Scalar ValueCritic::predict(const Scalar* x) const {
  Scalar v = b_;
  for (uint32_t i = 0; i < kCriticBins; ++i) v += w_[i] * x[i];
  return v;
}

Scalar ValueCritic::wnorm() const {
  Scalar s = kZero;
  for (uint32_t i = 0; i < kCriticBins; ++i) s += w_[i] * w_[i];
  return sqrtf(s);
}

Scalar ValueCritic::heard() const {
  Scalar s = kZero;
  for (uint32_t i = 0; i < kCriticBins; ++i) s += acc_[i];
  return s;
}

// A bout starts. In this order, which is G2Critic's order across two trials:
// learn from the bout that just ended (its x and V are still latched), then
// form this bout's features against the mean of EARLIER latches, read V, and
// only then fold these counts into the mean.
void ValueCritic::latch() {
  if (bouts_ > 0 && bout_n_ > 0) {
    const Scalar f = bout_sum_ / Scalar(bout_n_);
    const Scalar e = f - predict(x_);
    const Scalar step = kValueCriticAlpha * e / Scalar(2);
    b_ += step;
    for (uint32_t i = 0; i < kCriticBins; ++i) w_[i] += step * x_[i];
  }
  Scalar nn = kZero;
  for (uint32_t i = 0; i < kCriticBins; ++i) {
    x_[i] = acc_[i] - cbar_[i];
    nn += x_[i] * x_[i];
  }
  const Scalar norm = sqrtf(nn);
  for (uint32_t i = 0; i < kCriticBins; ++i) x_[i] = norm > kZero ? x_[i] / norm : kZero;
  v_ = predict(x_);
  ++seen_;
  for (uint32_t i = 0; i < kCriticBins; ++i) {
    cbar_[i] += (acc_[i] - cbar_[i]) / Scalar(seen_);
    acc_[i] = kZero;
  }
  bout_sum_ = kZero;
  bout_n_ = 0;
  ++bouts_;
}

Scalar ValueCritic::judge(Scalar raw, uint64_t tick) {
  if (bouts_ == 0 || tick - last_tick_ > gap_ticks_) latch();
  last_tick_ = tick;
  bout_sum_ += raw;
  ++bout_n_;
  return raw - v_;
}

void ValueCritic::save_state(SnapshotWriter& w) const {
  for (uint32_t i = 0; i < kCriticBins; ++i) w.put(w_[i]);
  w.put(b_);
  for (uint32_t i = 0; i < kCriticBins; ++i) w.put(cbar_[i]);
  for (uint32_t i = 0; i < kCriticBins; ++i) w.put(acc_[i]);
  for (uint32_t i = 0; i < kCriticBins; ++i) w.put(x_[i]);
  w.put(v_);
  w.put(bout_sum_);
  w.put(bout_n_);
  w.put(seen_);
  w.put(bouts_);
  w.put(last_tick_);
}

void ValueCritic::load_state(SnapshotReader& r) {
  for (uint32_t i = 0; i < kCriticBins; ++i) r.get(w_[i]);
  r.get(b_);
  for (uint32_t i = 0; i < kCriticBins; ++i) r.get(cbar_[i]);
  for (uint32_t i = 0; i < kCriticBins; ++i) r.get(acc_[i]);
  for (uint32_t i = 0; i < kCriticBins; ++i) r.get(x_[i]);
  r.get(v_);
  r.get(bout_sum_);
  r.get(bout_n_);
  r.get(seen_);
  r.get(bouts_);
  r.get(last_tick_);
}

}  // namespace aibaby
