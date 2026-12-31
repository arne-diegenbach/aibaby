#include "aibaby/network.h"

#include <math.h>  // sqrtf/expf — build path only; the tick loop stays free of them

#include "aibaby/snapshot_io.h"

namespace aibaby {
namespace {

inline Scalar clampf(Scalar v, Scalar lo, Scalar hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

inline Scalar absf(Scalar v) { return v < kZero ? -v : v; }

// DNA v28. The density a tract is *born* at, before experience prunes it back.
// Clamped at 1: a projection cannot be denser than all-to-all, and a genome
// asking for that has made an arithmetic error rather than a request. Build
// path only — this is read while wiring and never again.
inline Scalar birth_density(const DnaProjection& p) {
  const Scalar e = p.exuberance > 0.0f ? Scalar(p.exuberance) : kOne;
  const Scalar d = Scalar(p.density) * e;
  return d > kOne ? kOne : d;
}

// DNA v30. The weight a tract is *born* at, before experience strengthens or
// prunes it. The companion to birth_density and the reason exuberance can
// select at all: overproducing contacts already at adult strength is a
// permanent density increase, not a developmental surplus. Build path only.
inline Scalar birth_weight(const DnaProjection& p) {
  return Scalar(p.weight) * (p.birth_weight > 0.0f ? Scalar(p.birth_weight) : kOne);
}

// Per-tick (or per-interval) multiplier for an exponential decay. Evaluated
// only at build time so the kernel itself never calls expf.
inline Scalar decay_per(Scalar step_ms, Scalar tau_ms) {
  if (tau_ms <= kZero) return kZero;
  return Scalar(expf(-float(step_ms) / float(tau_ms)));
}

// DNA v71. The per-neuron factor on an intrinsic constant, drawn from a stream
// seeded by (genome seed, neuron index, which field) and nothing else. Log-normal,
// so the MEDIAN stays at the genome value — the field keeps meaning "the typical
// neuron" however wide the spread is set — and a positive constant can never be
// drawn negative. Build time only, like decay_per above.
//
// WHY A PRIVATE STREAM, and this is why the first implementation was thrown away.
// Drawing from the build-time `rng` consumes values from it and shifts every later
// draw: positions, E/I assignment, every wiring decision. An arm with sigma > 0
// was then not "the same creature with a spread" but a DIFFERENT CREATURE.
// Measured before the fix: at sigma 0.02 — a ±2% spread — `vocal`'s free-running
// rate moved 4.12 → 4.88 Hz, about 1.1 of the seed-to-seed sd. That was the
// wiring, not the heterogeneity. It is `n_max re-rolls the wiring` rebuilt from
// scratch, and it would have made every arm of this experiment uninterpretable.
//
// Seeding per NEURON rather than carrying one stream also makes each draw a pure
// function of the neuron's identity, so growth order cannot change what a grown
// neuron receives, and sigma 0 returns the genome value having touched nothing.
inline Scalar het_scaled(uint64_t seed, uint32_t i, Scalar base, Scalar sigma,
                         Scalar lo, Scalar hi, uint32_t field) {
  if (sigma <= kZero) return base;
  Rng r;
  r.seed(seed ^ (uint64_t(field) << 60) ^ (uint64_t(i) * 0x9E3779B97F4A7C15ULL));
  return clampf(base * Scalar(expf(float(sigma) * float(r.normal()))), lo, hi);
}

// Cortical magnification (DnaProjection::rf_magnification). Maps a uniform
// coordinate in [0,1] onto the retina, pulled toward the centre: k = 1 is the
// identity, larger k spends more of the cortex on the fovea. Signed about the
// midpoint so the warp is symmetric and the centre stays the centre.
inline Scalar magnify(Scalar t, Scalar k) {
  const Scalar s = Scalar(2) * t - kOne;
  const Scalar m = Scalar(powf(float(s < kZero ? -s : s), float(k)));
  return Scalar(0.5) * (kOne + (s < kZero ? -m : m));
}

inline void hash_bytes(uint64_t& h, const void* data, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < len; ++i) {
    h ^= p[i];
    h *= 0x100000001B3ULL;
  }
}

inline void hash_scalar(uint64_t& h, Scalar v) {
  // Collapse -0.0 onto +0.0 first: the two compare equal but hash apart, and
  // a determinism check that trips on the sign of a zero teaches us nothing.
  if (v == kZero) v = kZero;
  hash_bytes(h, &v, sizeof(v));
}

}  // namespace

// PROBE 30 (ROADMAP "PROBE 30 DRAFT"): Geary's (1935) ratio on a split half. Fit rows (even
// index) give the first principal direction by power iteration; test rows (odd index) are
// projected on it. Under one normal cluster the ratio is sqrt(2/pi) with an asymptotic SD of
// sqrt(1 - 3/pi)/sqrt(n). Double throughout, deterministic, no RNG; only probe 30 calls it.
double Network::ctx_gate_geary(const Scalar* rows, uint32_t n, uint32_t dim, double* bound,
                               double* var_share, uint32_t* iters, uint32_t* n_test,
                               std::vector<double>* z_out) {
  const double kNan = NAN;
  if (z_out) z_out->clear();
  const uint32_t nf = (n + 1u) / 2u, nt = n / 2u;
  *bound = kNan;
  *var_share = kNan;
  *iters = 0;
  *n_test = nt;
  if (nf < 2u || nt < 2u || dim == 0u) return kNan;
  *bound = sqrt(2.0 / M_PI) + 2.0 * sqrt(1.0 - 3.0 / M_PI) / sqrt(double(nt));
  std::vector<double> mu(dim, 0.0), v(dim, 0.0), w(dim, 0.0), c(dim, 0.0);
  for (uint32_t i = 0; i < n; i += 2u)
    for (uint32_t k = 0; k < dim; ++k) mu[k] += double(rows[size_t(i) * dim + k]);
  for (uint32_t k = 0; k < dim; ++k) mu[k] /= double(nf);
  double tot = 0.0, far = -1.0;
  uint32_t far_i = 0;
  for (uint32_t i = 0; i < n; i += 2u) {
    double d2 = 0.0;
    for (uint32_t k = 0; k < dim; ++k) {
      const double e = double(rows[size_t(i) * dim + k]) - mu[k];
      d2 += e * e;
    }
    tot += d2;
    if (d2 > far) {
      far = d2;
      far_i = i;
    }
  }
  if (!(tot > 0.0)) return kNan;
  double nv = 0.0;
  for (uint32_t k = 0; k < dim; ++k) {
    v[k] = double(rows[size_t(far_i) * dim + k]) - mu[k];
    nv += v[k] * v[k];
  }
  nv = sqrt(nv);
  for (uint32_t k = 0; k < dim; ++k) v[k] /= nv;
  for (uint32_t it = 0; it < 500u; ++it) {
    for (uint32_t k = 0; k < dim; ++k) w[k] = 0.0;
    for (uint32_t i = 0; i < n; i += 2u) {
      double p = 0.0;
      for (uint32_t k = 0; k < dim; ++k) {
        c[k] = double(rows[size_t(i) * dim + k]) - mu[k];
        p += c[k] * v[k];
      }
      for (uint32_t k = 0; k < dim; ++k) w[k] += p * c[k];
    }
    double nw = 0.0;
    for (uint32_t k = 0; k < dim; ++k) nw += w[k] * w[k];
    nw = sqrt(nw);
    *iters = it + 1u;
    if (!(nw > 0.0)) break;
    double diff = 0.0;
    for (uint32_t k = 0; k < dim; ++k) {
      w[k] /= nw;
      diff += (w[k] - v[k]) * (w[k] - v[k]);
      v[k] = w[k];
    }
    if (diff < 1e-18) break;
  }
  double lam = 0.0;
  for (uint32_t i = 0; i < n; i += 2u) {
    double p = 0.0;
    for (uint32_t k = 0; k < dim; ++k)
      p += (double(rows[size_t(i) * dim + k]) - mu[k]) * v[k];
    lam += p * p;
  }
  *var_share = lam / tot;
  std::vector<double> z(nt, 0.0);
  double zbar = 0.0;
  for (uint32_t j = 0; j < nt; ++j) {
    const uint32_t i = 2u * j + 1u;
    double p = 0.0;
    for (uint32_t k = 0; k < dim; ++k) p += double(rows[size_t(i) * dim + k]) * v[k];
    z[j] = p;
    zbar += p;
  }
  zbar /= double(nt);
  double md = 0.0, var = 0.0;
  for (uint32_t j = 0; j < nt; ++j) {
    const double e = z[j] - zbar;
    md += fabs(e);
    var += e * e;
  }
  md /= double(nt);
  var /= double(nt);
  if (z_out) *z_out = z;
  if (!(var > 0.0)) return kNan;
  return md / sqrt(var);
}

namespace {
// Geary's ratio of e about its own mean; NaN if its variance is 0.
double p31_geary(const std::vector<double>& e) {
  if (e.empty()) return NAN;
  double m = 0.0;
  for (double x : e) m += x;
  m /= double(e.size());
  double md = 0.0, var = 0.0;
  for (double x : e) {
    md += fabs(x - m);
    var += (x - m) * (x - m);
  }
  if (!(var > 0.0)) return NAN;
  return (md / double(e.size())) / sqrt(var / double(e.size()));
}
}  // namespace

double Network::ctx_gate_drift(const std::vector<double>& z, double* a_lin, double* r2,
                               double* eta2) {
  const double kNan = NAN;
  const size_t nt = z.size();
  *a_lin = kNan;
  *r2 = kNan;
  *eta2 = kNan;
  if (nt < 16u) return kNan;
  double zbar = 0.0, jbar = 0.5 * double(nt - 1u);
  for (double x : z) zbar += x;
  zbar /= double(nt);
  double sst = 0.0, sjz = 0.0, sjj = 0.0;
  for (size_t j = 0; j < nt; ++j) {
    const double dz = z[j] - zbar, dj = double(j) - jbar;
    sst += dz * dz;
    sjz += dj * dz;
    sjj += dj * dj;
  }
  if (!(sst > 0.0)) return kNan;
  const double slope = sjz / sjj;
  std::vector<double> e(nt, 0.0);
  double ssr = 0.0;
  for (size_t j = 0; j < nt; ++j) {
    e[j] = z[j] - zbar - slope * (double(j) - jbar);
    ssr += e[j] * e[j];
  }
  *r2 = 1.0 - ssr / sst;
  *a_lin = p31_geary(e);
  double bsum[8] = {}, bn[8] = {};
  for (size_t j = 0; j < nt; ++j) {
    const size_t b = (8u * j) / nt;
    bsum[b] += z[j];
    bn[b] += 1.0;
  }
  double ssw = 0.0;
  for (size_t j = 0; j < nt; ++j) {
    const size_t b = (8u * j) / nt;
    e[j] = z[j] - bsum[b] / bn[b];
    ssw += e[j] * e[j];
  }
  *eta2 = 1.0 - ssw / sst;
  return p31_geary(e);
}

double Network::ctx_rival_push(const Scalar* wc, Scalar* wr, const Scalar* x, uint32_t dim,
                               Scalar lr) {
  double dcr2 = 0.0, dcx2 = 0.0;
  for (uint32_t n = 0; n < dim; ++n) {
    const double a = double(wc[n]) - double(wr[n]);
    const double b = double(wc[n]) - double(x[n]);
    dcr2 += a * a;
    dcx2 += b * b;
  }
  const double dcr = sqrt(dcr2), dcx = sqrt(dcx2);
  const double p = dcr > 0.0 ? (dcx < dcr ? dcx : dcr) / dcr : 1.0;
  const double k = double(lr) * p;
  for (uint32_t n = 0; n < dim; ++n)
    wr[n] = Scalar(double(wr[n]) - k * (double(x[n]) - double(wr[n])));
  return p;
}

size_t Network::required_bytes(const Dna& dna) {
  size_t capacity = 0;
  size_t synapse_pool = 0;
  bool lateral = false;
  for (uint32_t m = 0; m < dna.module_count(); ++m) {
    const DnaModule& dm = dna.module(m);
    capacity += dm.n_max;
    synapse_pool += size_t(dm.n_max) * dm.max_out_degree;
    if (dm.lateral_gain > 0.0f) lateral = true;
  }
  // DNA v36. Dynamic synapses carry two numbers per synapse and one per neuron,
  // and only a genome that asks for them pays.
  bool stp = false;
  for (uint32_t i = 0; i < dna.header().projection_count; ++i) {
    if (dna.projection(i).stp_use > 0.0f) stp = true;
  }
  // DNA v37. Two traces per neuron, and only for a genome with a burst code.
  bool burst = false;
  for (uint32_t m = 0; m < dna.module_count(); ++m) {
    if (dna.module(m).burst_ms > 0.0f) burst = true;
  }

  // Mirrors the allocation block in build(), in the same order.
  // 23 since DNA v72: leak_alpha0, leak_log, leak_jit. This count MIRRORS the
  // allocation block in build() and nothing checks that it does — getting it wrong
  // costs the arena, and `brain init failed (2)` is the whole diagnostic, which is
  // exactly how the first v72 build failed.
  const size_t per_neuron = 23 * sizeof(Scalar)     // v, v_rest, threshold, target_rate,
                                                    // leak, noise, rate, rate_fast, x, y,
                                                    // z, perturb, bias, trace_pre,
                                                    // trace_post, w_in_target, w_in_struct,
                                                    // ffi_w (DNA v24), v_apical (v25),
                                                    // adapt (DNA v56),
                                                    // leak_alpha0, leak_log, leak_jit (v72)
                            + 4 * sizeof(uint32_t)  // refrac_until, last_spike, syn_base,
                                                    // plateau_until (DNA v25)
                            + 4 * sizeof(uint16_t)  // syn_count, syn_cap, in_count, refrac
                            + 3 * sizeof(uint8_t);  // module_of, is_inhib, dead
  const size_t per_synapse = 3 * sizeof(uint32_t)   // target, source, reverse entry
                             + 4 * sizeof(Scalar)   // weight, elig, elig mean, traffic
                             + 2 * sizeof(uint16_t);  // delay, birth delay

  size_t total = capacity * per_neuron + synapse_pool * per_synapse;
  // Two delay rings since DNA v25: one per compartment.
  total += 2 * capacity * size_t(dna.header().sim.max_delay_ticks) * sizeof(Scalar);
  total += capacity * sizeof(uint32_t);  // spike_list
  // DNA v32's lateral scratch, and only when a module asks for it — so a
  // genome with the mechanism off gets an arena byte-for-byte the size it was
  // before the mechanism existed.
  if (lateral) total += capacity * sizeof(Scalar);
  if (stp) total += capacity * sizeof(uint32_t) + 2 * synapse_pool * sizeof(Scalar);
  if (burst) total += 2 * capacity * sizeof(Scalar);
  // DNA v41. Two moments per neuron, and only a genome that gates on them pays.
  if (dna.header().exploration.meta_window > 0.0f) total += 2 * capacity * sizeof(Scalar);
  if (dna.header().exploration.meta_flow > 0.0f) total += capacity * sizeof(Scalar);
  if (dna.header().consolidate.prune_compete > 0.0f) total += capacity * sizeof(Scalar);
  // DNA v51. One bias table per context, and only a genome that asks for more
  // than one pays. Mirrors the guard in build(): 0 and 1 both mean the shared
  // bias alone, so a v50 genome's arena is byte-for-byte the size it was.
  if (dna.header().exploration.context_slots > 1) {
    const size_t slots = size_t(dna.header().exploration.context_slots);
    total += capacity * slots * sizeof(Scalar);
    // DNA v54's per-group gains. Budgeted unconditionally alongside the table
    // they replace: 18 scalars is smaller than the rounding on this arena, and
    // this guard has been got wrong twice, so it is written without a condition
    // to get wrong.
    total += size_t(slots) * kVocalGroups * sizeof(Scalar);
    // ...and the per-neuron ramp/group lookup that keeps the drive cheap.
    total += capacity * (sizeof(Scalar) + sizeof(uint32_t));
    // The consolidation bank, always budgeted alongside the table it banks from.
    // Written together with the allocation in build() BECAUSE this guard has
    // been got wrong twice; a bank that is budgeted and not allocated wastes a
    // few kilobytes, and one allocated and not budgeted fails init.
    total += capacity * slots * sizeof(Scalar);
    // The slow store, per context. Guarded on BOTH flags exactly as build() is:
    // the arena budget and the allocation must agree or init fails, and this
    // guard has been got wrong twice on this project (v51, and v53's `>= 2`
    // against `== 2`).
    if (dna.header().exploration.meta_flow > 0.0f) {
      total += capacity * slots * sizeof(Scalar);
    }
    // DNA v53. Source 2 adds one prototype per context over the SOURCE module,
    // plus one accumulator. The source module is not known here without a role
    // lookup, so budget the largest module -- an over-estimate of at most a few
    // kilobytes, where under-estimating is a failed init.
    if (dna.header().exploration.context_source >= 2) {
      size_t widest = 0;
      for (uint32_t m = 0; m < dna.module_count(); ++m) {
        if (dna.module(m).n_max > widest) widest = dna.module(m).n_max;
      }
      total += widest * (slots + 1) * sizeof(Scalar);
    }
    // Probe 2's context-only feature EMA, one per neuron. Budgeted on the same
    // fields build() allocates on (a budget/allocation mismatch fails init).
    const uint32_t src = dna.header().exploration.context_source;
    if ((src == 4u || src == 5u) && dna.header().interneuron.pad > 0u) {
      total += capacity * sizeof(Scalar);
    }
    // Probe 5's per-row traces, (slots + 1) per neuron. Same guard as build().
    const uint32_t cp = dna.header().exploration.ctx_param;
    if (cp == 4u || cp == 5u) total += capacity * (slots + 1) * sizeof(Scalar);
    // Probe 11's running mean step. Same guard as build(): pad 3 inside slots > 1.
    if (dna.header().consolidate.pad == 3u) total += capacity * sizeof(Scalar);
    // Probe 16's split-half evidence. Same guard as build(): pad 7 inside slots > 1.
    if (dna.header().consolidate.pad == 7u) {
      total += capacity * 2 * slots * (sizeof(double) + sizeof(uint32_t)) +
               capacity * (sizeof(uint32_t) + 2 * sizeof(double)) + 4 * 16;
    }
  }

  // Slack for per-allocation alignment padding.
  total += 1024;
  return total;
}

BuildNote g_build_note = nullptr;

bool Network::build(const Dna& dna, Arena& arena, Rng& rng) {
  if (g_build_note) g_build_note(dna);  // instrument only; see network.h
  dna_ = dna;
  rng_ = &rng;
  // PROBE 33: off before anything below can call init_neuron, so a rebuilt network never
  // mirrors into a copy sized for its previous genome (the full reset is further down).
  ctx_listen_mode_ = 0;
  ctx_listen_.clear();
  tick_ = 0;
  spike_count_ = 0;
  dropped_synapses_ = 0;
  dropped_reverse_ = 0;
  for (uint32_t m = 0; m < kMaxModules; ++m) {
    dropped_by_module_[m] = 0;
    dropped_reverse_by_module_[m] = 0;
  }
  last_reward_ = kZero;

  const DnaHeader& h = dna.header();
  module_count_ = h.module_count;
  dt_ms_ = Scalar(h.sim.dt_ms);
  delay_slots_ = h.sim.max_delay_ticks;

  // A 1-second EMA for homeostasis, a 50 ms one for the motor readout, and
  // the Hz value a single spike represents.
  rate_alpha_ = dt_ms_ / Scalar(1000);
  // DNA v68. Was a hardcoded 50. The genome default is 50.0, so this is the
  // same float and the pinned hash does not move; it is a field because it is
  // one of the two cascaded lags that set the measured 3 Hz ring, and it was
  // the one that no sweep could reach.
  rate_fast_alpha_ = clampf(dt_ms_ / Scalar(h.sim.rate_fast_tau_ms > 0.0f
                                                ? h.sim.rate_fast_tau_ms
                                                : 50.0f),
                            kZero, kOne);
  spike_rate_unit_ = Scalar(1000) / dt_ms_;

  pre_decay_ = decay_per(dt_ms_, Scalar(h.stdp.tau_plus_ms));
  post_decay_ = decay_per(dt_ms_, Scalar(h.stdp.tau_minus_ms));
  const Scalar interval_ms = dt_ms_ * Scalar(h.sim.plasticity_interval_ticks);
  elig_decay_ = decay_per(interval_ms, Scalar(h.stdp.tau_elig_ms));
  // DNA v39. Per-module, and identical to the global value wherever the scale
  // is 1 — decay_per is deterministic, so a genome that scales nothing gets
  // the same float in every slot and the same brain it had before v39.
  for (uint32_t m = 0; m < kMaxModules; ++m) elig_decay_mod_[m] = elig_decay_;
  for (uint32_t m = 0; m < dna.module_count() && m < kMaxModules; ++m) {
    const Scalar sc = Scalar(dna.module(m).elig_tau_scale);
    elig_decay_mod_[m] = decay_per(interval_ms, Scalar(h.stdp.tau_elig_ms) * sc);
  }
  // Per cash-in, not per tick: the baseline is only ever read and written in
  // apply_reward(), so its time constant is expressed on that clock.
  elig_pre_centre_ = Scalar(h.stdp.elig_pre_centre);
  {
    const Scalar tau = Scalar(h.interneuron.tau_ms);
    const Scalar dt = Scalar(h.sim.dt_ms);
    pool_alpha_ = tau > kZero ? clampf(dt / tau, kZero, kOne) : kOne;
  }
  // DNA v23: fold the per-pathway Hebbian rates into a (src, dst) matrix. Two
  // projections sharing a pair would overwrite rather than sum, which is worth
  // knowing but does not arise in the shipped genome.
  for (uint32_t a = 0; a < kMaxModules; ++a) {
    for (uint32_t b = 0; b < kMaxModules; ++b) stp_id_[a][b] = -1;
  }
  stp_paths_ = 0;
  for (uint32_t pi = 0; pi < dna.header().projection_count; ++pi) {
    const DnaProjection& pr = dna.projection(pi);
    if (pr.src >= kMaxModules || pr.dst >= kMaxModules) continue;
    hebb_pair_[pr.src][pr.dst] = Scalar(pr.hebb);
    if (pr.hebb != 0.0f) any_hebb_pair_ = true;
    // DNA v37, same fold and the same caveat about a shared pair. The genome
    // loader has already refused a pathway whose target has no burst code and
    // a genome with no baseline time constant, so this needs no second guard.
    burst_pair_[pr.src][pr.dst] = Scalar(pr.burst_learn);
    if (pr.burst_learn != 0.0f) any_burst_pair_ = true;
    // DNA v25, same fold and the same caveat. A tract is apical only if the
    // module it lands on actually has a compartment for it to land in — a
    // genome that marks a projection apical but leaves the target's threshold
    // at zero would otherwise post spikes into a ring nothing ever reads, and
    // that is silent weight loss rather than a configuration.
    if (pr.apical != 0 && dna.module(pr.dst).apical_threshold > 0.0f) {
      apical_pair_[pr.src][pr.dst] = true;
      any_apical_ = true;
    }
    // DNA v36. One parameter set per (source, target) pair, with its two decay
    // tables built here so the delivery loop never calls expf. A pair that
    // appears twice keeps the first set rather than the last, which is the
    // opposite of what `hebb` above does — but a second tract onto the same
    // pair silently *replacing* a filter is worse than one silently sharing it,
    // and the genome that does either is a mistake in both cases.
    if (pr.stp_use > 0.0f && stp_id_[pr.src][pr.dst] < 0) {
      if (stp_paths_ < kMaxStpPaths) {
        const uint32_t id = stp_paths_++;
        stp_id_[pr.src][pr.dst] = int8_t(id);
        stp_u_[id] = Scalar(pr.stp_use);
        stp_inv_u_[id] = kOne / Scalar(pr.stp_use);
        for (uint32_t k = 0; k < kStpCoarse; ++k) {
          stp_rec_lo_[id][k] = decay_per(dt_ms_ * Scalar(k), Scalar(pr.stp_recover_ms));
          stp_fac_lo_[id][k] = decay_per(dt_ms_ * Scalar(k), Scalar(pr.stp_facil_ms));
        }
        for (uint32_t k = 0; k < kStpCoarseSteps; ++k) {
          const Scalar step = dt_ms_ * Scalar(k * kStpCoarse);
          stp_rec_hi_[id][k] = decay_per(step, Scalar(pr.stp_recover_ms));
          stp_fac_hi_[id][k] = decay_per(step, Scalar(pr.stp_facil_ms));
        }
        // decay_per returns 0 for a zero time constant, and that is exactly
        // what "no facilitation" has to mean here: the factor is 0 at every
        // gap, so u falls straight back to U between spikes and the synapse
        // is purely depressing. Validation guarantees the recovery constant is
        // never zero while the mechanism is on.
        any_stp_ = true;
      }
    }
  }
  // DNA v25 per-module compartment parameters. Only read when any_apical_.
  for (uint32_t m = 0; m < module_count_ && m < kMaxModules; ++m) {
    const DnaModule& dm = dna.module(m);
    apical_leak_[m] = dm.apical_tau_ms > 0.0f
                          ? clampf(dt_ms_ / Scalar(dm.apical_tau_ms), kZero, kOne)
                          : kOne;
    apical_thresh_[m] = Scalar(dm.apical_threshold);
    apical_gain_[m] = Scalar(dm.apical_gain);
    apical_ticks_[m] = uint32_t(Scalar(dm.apical_plateau_ms) / dt_ms_ + Scalar(0.5));
    if (apical_ticks_[m] == 0) apical_ticks_[m] = 1;
    // DNA v29. The gate is armed only where a plateau can actually happen: the
    // module needs a compartment *and* a tract landing on it. A compartment
    // with no afferent never crosses threshold, so the gate would shut
    // permanently and multiply all learning by (1 - gate) — a mechanism that
    // switches learning off while looking like it ran. `dna.cpp` rejects that
    // genome outright; this is the same defence a second time.
    bool fed = false;
    for (uint32_t src = 0; src < module_count_ && src < kMaxModules; ++src) {
      if (apical_pair_[src][m]) { fed = true; break; }
    }
    plateau_gate_[m] = fed ? clampf(Scalar(dm.plateau_gate), kZero, kOne) : kZero;
    if (plateau_gate_[m] > kZero) any_plateau_gate_ = true;
  }
  // DNA v40. The dendritic error microcircuit, per module.
  for (uint32_t m = 0; m < module_count_ && m < kMaxModules; ++m) {
    const DnaModule& dm = dna.module(m);
    ffi_apical_[m] = dm.ffi_apical != 0;
    ffi_learn_[m] = Scalar(dm.ffi_learn);
    if (ffi_learn_[m] > kZero) any_ffi_learn_ = true;
  }

  // DNA v50. Inhibitory synaptic plasticity (Vogels et al. 2011), per module.
  for (uint32_t m = 0; m < module_count_ && m < kMaxModules; ++m) {
    isp_gain_[m] = Scalar(dna.module(m).isp_gain);
    if (isp_gain_[m] > kZero) any_isp_ = true;
  }

  // DNA v37. The burst code, per module. `burst_ticks_` is the ISI at or under
  // which a spike is scored as part of a burst, and it is a *tick* count
  // because the comparison happens against last_spike_ in the tick loop.
  burst_base_alpha_ = h.stdp.burst_baseline_tau_ms > 0.0f
                          ? clampf(dt_ms_ / Scalar(h.stdp.burst_baseline_tau_ms), kZero, kOne)
                          : kZero;
  for (uint32_t m = 0; m < module_count_ && m < kMaxModules; ++m) {
    const DnaModule& dm = dna.module(m);
    burst_ticks_[m] = 0;
    burst_refrac_[m] = kOne;
    if (dm.burst_ms <= 0.0f) continue;
    burst_ticks_[m] = uint32_t(Scalar(dm.burst_ms) / dt_ms_ + Scalar(0.5));
    if (burst_ticks_[m] == 0) burst_ticks_[m] = 1;
    burst_refrac_[m] = clampf(Scalar(dm.burst_refrac_scale), kZero, kOne);
    any_burst_ = true;
  }

  // DNA v26 oscillations. The phase increment is cycles-per-tick scaled to a
  // full uint32 turn: at 1 kHz and 6 Hz theta that is 0.006 of a turn per tick,
  // and the truncation to an integer costs less than a millionth of a cycle.
  {
    const double two_pi = 6.283185307179586;
    for (uint32_t i = 0; i < kSinSize; ++i) {
      sin_table_[i] = Scalar(sinf(float(two_pi * double(i) / double(kSinSize))));
    }
    const double turn = 4294967296.0;  // 2^32
    for (uint32_t m = 0; m < module_count_ && m < kMaxModules; ++m) {
      const DnaModule& dm = dna.module(m);
      const double per_tick = double(dt_ms_) / 1000.0;
      osc_theta_inc_[m] = uint32_t(uint64_t(double(dm.theta_hz) * per_tick * turn));
      osc_gamma_inc_[m] = uint32_t(uint64_t(double(dm.gamma_hz) * per_tick * turn));
      osc_theta_amp_[m] = Scalar(dm.theta_amp);
      osc_gamma_amp_[m] = Scalar(dm.gamma_amp);
      osc_coupling_[m] = clampf(Scalar(dm.gamma_theta_coupling), kZero, kOne);
      if (dm.theta_amp != 0.0f || dm.gamma_amp != 0.0f) any_osc_ = true;
      if (dm.critical_tau_ms > 0.0f) any_critical_ = true;
    }
  }
  elig_mean_alpha_ = h.stdp.elig_baseline_tau_ms > 0.0f
                         ? (interval_ms / Scalar(h.stdp.elig_baseline_tau_ms) > kOne
                                ? kOne
                                : interval_ms / Scalar(h.stdp.elig_baseline_tau_ms))
                         : kZero;
  // Traffic is the myelination counter (§3.5), read by myelinate() and by the
  // pruning half of consolidate().
  traffic_decay_ = decay_per(interval_ms, Scalar(h.consolidate.traffic_tau_ms));
  inhib_plastic_ = h.homeo.inhib_plastic != 0;
  structural_ = StructuralStats{};

  // Lay modules out contiguously at full n_max so growth appends in place.
  capacity_ = 0;
  synapse_pool_ = 0;
  for (uint32_t m = 0; m < module_count_; ++m) {
    const DnaModule& dm = dna.module(m);
    modules_[m].begin = capacity_;
    modules_[m].count = dm.neurons;
    modules_[m].capacity = dm.n_max;
    modules_[m].spikes = 0;
    modules_[m].dead = 0;
    modules_[m].mean_rate = kZero;
    modules_[m].mean_rate_fast = kZero;
    modules_[m].norm = kOne;  // no division until a tick has measured something
    capacity_ += dm.n_max;
    synapse_pool_ += dm.n_max * dm.max_out_degree;
  }

  // DNA v32. Lateral competition. The width is kept as the fraction the genome
  // states rather than as a filter coefficient: a module's neuron count can
  // grow (§3.4), and a coefficient baked at birth would quietly describe a
  // field narrower than the one it runs over. It is turned into a one-pole per
  // field in step(), which costs one divide per field per tick.
  for (uint32_t m = 0; m < module_count_ && m < kMaxModules; ++m) {
    const DnaModule& dm = dna.module(m);
    lateral_gain_[m] = kZero;
    lateral_sigma_[m] = kZero;
    lateral_fields_[m] = 1;
    if (!(dm.lateral_gain > 0.0f)) continue;
    lateral_gain_[m] = Scalar(dm.lateral_gain);
    lateral_sigma_[m] = Scalar(dm.lateral_sigma);
    lateral_fields_[m] = dm.lateral_fields > 1 ? dm.lateral_fields : 1;
    any_lateral_ = true;
  }

  v_ = arena.alloc_zeroed<Scalar>(capacity_);
  v_rest_ = arena.alloc_zeroed<Scalar>(capacity_);
  threshold_ = arena.alloc_zeroed<Scalar>(capacity_);
  target_rate_ = arena.alloc_zeroed<Scalar>(capacity_);
  leak_alpha_ = arena.alloc_zeroed<Scalar>(capacity_);
  noise_amp_ = arena.alloc_zeroed<Scalar>(capacity_);
  rate_ema_ = arena.alloc_zeroed<Scalar>(capacity_);
  rate_fast_ = arena.alloc_zeroed<Scalar>(capacity_);
  adapt_ = arena.alloc_zeroed<Scalar>(capacity_);
  pos_x_ = arena.alloc_zeroed<Scalar>(capacity_);
  pos_y_ = arena.alloc_zeroed<Scalar>(capacity_);
  pos_z_ = arena.alloc_zeroed<Scalar>(capacity_);
  perturb_ = arena.alloc_zeroed<Scalar>(capacity_);
  leak_alpha0_ = arena.alloc_zeroed<Scalar>(capacity_);
  leak_log_ = arena.alloc_zeroed<Scalar>(capacity_);
  leak_jit_ = arena.alloc_zeroed<Scalar>(capacity_);
  bias_ = arena.alloc_zeroed<Scalar>(capacity_);
  trace_pre_ = arena.alloc_zeroed<Scalar>(capacity_);
  trace_post_ = arena.alloc_zeroed<Scalar>(capacity_);
  w_in_target_ = arena.alloc_zeroed<Scalar>(capacity_);
  w_in_struct_ = arena.alloc_zeroed<Scalar>(capacity_);
  ffi_w_ = arena.alloc_zeroed<Scalar>(capacity_);
  v_apical_ = arena.alloc_zeroed<Scalar>(capacity_);
  refrac_until_ = arena.alloc_zeroed<uint32_t>(capacity_);
  last_spike_ = arena.alloc_zeroed<uint32_t>(capacity_);
  plateau_until_ = arena.alloc_zeroed<uint32_t>(capacity_);
  syn_base_ = arena.alloc_zeroed<uint32_t>(capacity_);
  syn_count_ = arena.alloc_zeroed<uint16_t>(capacity_);
  syn_cap_ = arena.alloc_zeroed<uint16_t>(capacity_);
  in_count_ = arena.alloc_zeroed<uint16_t>(capacity_);
  refrac_ticks_ = arena.alloc_zeroed<uint16_t>(capacity_);
  module_of_ = arena.alloc_zeroed<uint8_t>(capacity_);
  is_inhib_ = arena.alloc_zeroed<uint8_t>(capacity_);
  dead_ = arena.alloc_zeroed<uint8_t>(capacity_);

  syn_target_ = arena.alloc_zeroed<uint32_t>(synapse_pool_);
  syn_source_ = arena.alloc_zeroed<uint32_t>(synapse_pool_);
  syn_in_ = arena.alloc_zeroed<uint32_t>(synapse_pool_);
  syn_weight_ = arena.alloc_zeroed<Scalar>(synapse_pool_);
  syn_elig_ = arena.alloc_zeroed<Scalar>(synapse_pool_);
  syn_elig_mean_ = arena.alloc_zeroed<Scalar>(synapse_pool_);
  syn_traffic_ = arena.alloc_zeroed<Scalar>(synapse_pool_);
  syn_delay_ = arena.alloc_zeroed<uint16_t>(synapse_pool_);
  syn_delay0_ = arena.alloc_zeroed<uint16_t>(synapse_pool_);
  if (any_lateral_) lateral_ = arena.alloc_zeroed<Scalar>(capacity_);
  prune_compete_ = Scalar(h.consolidate.prune_compete);
  prune_compete_min_in_ = h.consolidate.prune_compete_min_in;
  if (prune_compete_ > kZero) in_mean_ = arena.alloc_zeroed<Scalar>(capacity_);
  // DNA v41. Allocated whenever the mechanism is on, and NOT folded into the
  // burst block above: these two are read by a gate that has nothing to do with
  // bursting, and hiding them behind another mechanism's flag is how they came
  // back null on the shipped genome the first time.
  if (h.exploration.meta_window > 0.0f) {
    meta_m1_ = arena.alloc_zeroed<Scalar>(capacity_);
    meta_m2_ = arena.alloc_zeroed<Scalar>(capacity_);
  }
  if (h.exploration.meta_flow > 0.0f) meta_slow_ = arena.alloc_zeroed<Scalar>(capacity_);
  // DNA v51. One bias table per context, allocated only when the genome asks
  // for more than one -- 0 and 1 both mean "the shared bias alone", so a v50
  // genome allocates nothing and hashes exactly as it did.
  ctx_slots_ = h.exploration.context_slots > 1 ? h.exploration.context_slots : 0;
  ctx_proto_gate_ = h.exploration.ctx_proto_gate;
  ctx_vigilance_ = Scalar(h.exploration.ctx_vigilance);
  // DNA v70. A genome 0 selects the SHIPPED strength rather than disabling the conscience,
  // because the shipped creature runs it at gain 1 wherever it runs at all and the usual
  // "0 is off" reading would make every existing genome a different creature.
  ctx_conscience_gain_ = h.exploration.ctx_conscience_gain > 0.0f
                             ? Scalar(h.exploration.ctx_conscience_gain)
                             : kOne;
  ctx_committed_ = 0;
  ctx_proto_lr_floor_ = h.exploration.ctx_proto_tau_ms > 0u
                            ? dt_ms_ / Scalar(h.exploration.ctx_proto_tau_ms)
                            : kZero;
  ctx_source_ = h.exploration.context_source;
  ctx_param_ = h.exploration.ctx_param;
  // §111; 0 in every shipped genome. Probe 13's pads 4 and 5 and probe 14's pad 6
  // are the factored cash-in plus the difference leak, so they take this branch too.
  ctx_factored_ = h.consolidate.pad == 1u || h.consolidate.pad == 4u ||
                  h.consolidate.pad == 5u || h.consolidate.pad == 6u;
  // Probes 13 and 14; never shipped.
  ctx_leak_ = h.consolidate.pad == 4u || h.consolidate.pad == 5u || h.consolidate.pad == 6u;
  ctx_leak_lambda_ = h.consolidate.pad == 4u   ? Scalar(1) / Scalar(100)
                     : h.consolidate.pad == 5u ? Scalar(1) / Scalar(100000)
                     : h.consolidate.pad == 6u ? Scalar(3) / Scalar(1000000)
                                               : kZero;
  ctx_shared_ = h.consolidate.pad == 2u;    // probe 10; never in a shipped genome
  ctx_centred_ = h.consolidate.pad == 3u;   // probe 11; never in a shipped genome
  ctx_eb_ = h.consolidate.pad == 7u;        // probe 16; never in a shipped genome
  ctx_eb_force_ = Scalar(-1);
  ctx_onset_ = 0;           // probe 21; never set by a creature
  ctx_onset_gated_ = 0;
  ctx_onset_after_ = 0;
  ctx_blank_ = false;       // probe 44; never set by a creature
  ctx_blank_n_ = 0;
  // Probe 22's switch, and since DNA v87 the genome's pad 9 (`consolidate.zero_sum`;
  // dna.cpp holds rho inside (0, 0.5] there): the field drives the code the probes ran.
  ctx_zs_pad_ = h.consolidate.pad == 9u;
  ctx_zs_ = ctx_zs_pad_;
  ctx_zs_rho_ = ctx_zs_pad_ ? Scalar(h.consolidate.zero_sum) : kZero;
  ctx_zs_n_ = 0;
  ctx_zs_clamp_s_ = 0;
  ctx_zs_clamp_r_ = 0;
  // Probe 24; never set by a creature (set_ctx_kpp_for_test runs after configure).
  ctx_kpp_n_ = 0;
  ctx_kpp_have_ = 0;
  ctx_kpp_fired_ = 0;
  ctx_kpp_event_ = 0;
  ctx_kpp_nodraw_ = false;
  ctx_kpp_pool_.clear();
  ctx_kpp_x2_.clear();
  for (uint32_t c = 0; c < aibaby::kMaxContextSlots; ++c) {
    ctx_kpp_pick_[c] = -1;
    ctx_kpp_pick_x2_[c] = 0.0;
  }
  // Probe 26's switch, and since DNA v88 the genome's `exploration.ctx_replace_m` (§115;
  // dna.cpp admits it only on source 4 with two slots): the field drives the code the probes
  // ran. set_ctx_replace_for_test still runs after configure and overrides it.
  ctx_repl_m_ = h.exploration.ctx_replace_m;
  ctx_repl_field_ = h.exploration.ctx_replace_m != 0u;
  ctx_repl_n_ = 0;
  ctx_repl_first_event_ = 0;
  ctx_repl_first_x2_ = 0.0;
  ctx_repl_first_live_p2_ = 0.0;
  // Probe 28; never set by a creature (set_ctx_replace_clear_for_test runs after configure).
  ctx_repl_clear_ = false;
  // Probe 30 stage A; never set by a creature (the setter runs after configure).
  ctx_gate_m_ = 0;
  ctx_gate_len_ = 0;
  ctx_gate_owner_ = 0xFFFFFFFFu;
  ctx_gate_buf_.clear();
  ctx_gate_recs_.clear();
  // Probe 32; never set by a creature (set_ctx_rival_for_test runs after configure).
  ctx_rival_on_ = false;
  ctx_rival_n_ = 0;
  ctx_rival_full_n_ = 0;
  ctx_rival_psum_ = 0.0;
  // Probe 33; never set by a creature (set_ctx_listen_for_test runs after configure).
  ctx_listen_mode_ = 0;
  ctx_listen_quiet_ = false;
  ctx_listen_self_ = false;  // probe 34
  ctx_listen_guard_ = 0;
  ctx_listen_left_ = 0;
  ctx_glottis_open_ = false;
  ctx_glottis_awake_ = false;
  ctx_self_heard_ = false;
  ctx_listen_.clear();
  ctx_read_used_ = 0;
  ctx_read_other_ = 0;
  ctx_bout_open_ = false;
  ctx_bout_changed_ = false;
  ctx_bout_read_ = 0;
  ctx_listen_n_ = CtxListenCounts{};
  ctx_repl_mass_ = 0.0;
  ctx_repl_first_mass_ = 0.0;
  ctx_repl_first_live_mass_ = 0.0;
  ctx_repl_first_nz_ = 0;
  for (uint32_t c = 0; c < aibaby::kMaxContextSlots; ++c) {
    ctx_repl_run_[c] = 0;
    ctx_repl_runmax_[c] = 0;
    ctx_repl_slot_n_[c] = 0;
    ctx_won_n_[c] = 0;  // PROBE 29, instrument only
  }
  ctx_first_x2_[0] = ctx_first_x2_[1] = 0.0;
  // DNA v86, the fixed row share; dna.cpp holds the share inside (0, 0.5) under pad 8.
  ctx_fs_ = h.consolidate.pad == 8u;
  ctx_fs_rho_ = ctx_fs_ ? Scalar(h.consolidate.row_share) : kZero;
  ctx_fs_n_ = 0;
  // PROBE 47's switch starts off on every hatch, and since DNA v89 the genome's
  // `consolidate.row_step` (§116; dna.cpp admits it only under pad 8, finite and above 1, with
  // no reader of the rows the switch refuses) turns its rows form on at birth: the field drives
  // the branch the probe ran, with no new arithmetic. The switch is then refused.
  ctx_rs_field_ = h.consolidate.row_step != 0.0f;
  ctx_rs_on_ = ctx_rs_field_;
  ctx_rs_gains_ = false;
  ctx_rs_k_ = ctx_rs_field_ ? Scalar(h.consolidate.row_step) : kOne;
  ctx_rs_gain_live_ = false;
  ctx_rs_n_ = ctx_rs_clamp_s_ = ctx_rs_clamp_r_ = ctx_rs_gain_n_ = ctx_rs_clamp_g_ = 0;
  ctx_eb_sum_ = nullptr;
  ctx_eb_cnt_ = nullptr;
  ctx_eb_seen_ = nullptr;
  ctx_eb_term_ = nullptr;
  ctx_eb_num_ = ctx_eb_den_ = 0.0;
  ctx_eb_n_ = 0;
  ctx_module_ = -1;
  active_ctx_ = 0;
  ctx_present_ = false;
  if (ctx_slots_ > 0) {
    bias_ctx_ = arena.alloc_zeroed<Scalar>(size_t(capacity_) * ctx_slots_);
    // see consolidate_context_bias. Zero, and therefore inert, until an
    // experiment banks into it.
    bias_bank_ = arena.alloc_zeroed<Scalar>(size_t(capacity_) * ctx_slots_);
    bank_used_ = false;
    // DNA v54. Allocated in both modes; written only in mode 1.
    gain_ctx_ = arena.alloc_zeroed<Scalar>(size_t(ctx_slots_) * kVocalGroups);
    ctx_gain_module_ = -1;
    for (uint32_t m = 0; m < module_count_; ++m) {
      if (dna.module(m).role == uint32_t(ModuleRole::kVocal)) {
        ctx_gain_module_ = int32_t(m);
        break;
      }
    }
    ctx_ramp_ = arena.alloc_zeroed<Scalar>(capacity_);
    ctx_group_ = arena.alloc_zeroed<uint32_t>(capacity_);
    for (uint32_t i = 0; i < capacity_; ++i) ctx_group_[i] = kVocalGroups;
    for (uint32_t g = 0; g < kVocalGroups; ++g) inv_ramp_ss_[g] = kZero;
    if (ctx_gain_module_ >= 0) {
      const ModuleState& gm = modules_[uint32_t(ctx_gain_module_)];
      for (uint32_t g = 0; g < kVocalGroups; ++g) {
        const uint32_t beg = slice_begin(gm.count, kVocalGroups, g);
        const uint32_t end = slice_begin(gm.count, kVocalGroups, g + 1);
        const uint32_t n = end > beg ? end - beg : 0;
        if (n < 2) continue;
        Scalar ss = kZero;
        for (uint32_t local = beg; local < end; ++local) {
          const uint32_t idx = gm.begin + local;
          if (idx >= capacity_) continue;
          ctx_group_[idx] = g;
          const Scalar r = (Scalar(local - beg) + Scalar(0.5)) / Scalar(n) - Scalar(0.5);
          ctx_ramp_[idx] = r;
          ss += r * r;
        }
        // Summed from the ramp actually stored rather than from the n/12 closed
        // form, so a group whose last neuron fell off the capacity edge gets the
        // normaliser its own ramp implies instead of the one it should have had.
        inv_ramp_ss_[g] = ss > kZero ? kOne / ss : kZero;
      }
    }
    // DNA v41's slow store, per context. Same guard as required_bytes above.
    if (h.exploration.meta_flow > 0.0f) {
      meta_slow_ctx_ = arena.alloc_zeroed<Scalar>(size_t(capacity_) * ctx_slots_);
    }
    // Probe 5 (ctx_param 4 | 5). Same guard as required_bytes; dna.cpp admits
    // 4 and 5 only with at least two slots, so this branch has them.
    if (ctx_param_ == 4u || ctx_param_ == 5u) {
      ctx_trace_ = arena.alloc_zeroed<Scalar>(size_t(capacity_) * (ctx_slots_ + 1));
    }
    // Probe 11's running mean step, one per neuron. Same guard as required_bytes.
    if (ctx_centred_) ctx_ubar_ = arena.alloc_zeroed<Scalar>(capacity_);
    // Probe 16's split-half evidence. Same guard as required_bytes; dna.cpp admits
    // pad 7 only with at least two slots, so this branch has them.
    if (ctx_eb_) {
      ctx_eb_sum_ = arena.alloc_zeroed<double>(size_t(capacity_) * 2 * ctx_slots_);
      ctx_eb_cnt_ = arena.alloc_zeroed<uint32_t>(size_t(capacity_) * 2 * ctx_slots_);
      ctx_eb_seen_ = arena.alloc_zeroed<uint32_t>(capacity_);
      ctx_eb_term_ = arena.alloc_zeroed<double>(size_t(capacity_) * 2);
    }
    // The index comes from a module read as an INDEX and never as drive -- the
    // source needs no projection anywhere, which is the whole reason this costs
    // the larynx nothing where DNA v47's tract cost it everything. DNA v52
    // chooses WHICH module: the kContext one the host may write (an oracle
    // whenever it does), or the larynx itself (the creature's own state).
    // DNA v84 adds source 5: the RETINA. It must be tested BEFORE the `>= 2`
    // branch, which would otherwise swallow it into kAuditory.
    //
    // Why the retina and not v46's form stage: `g3probe` measures object
    // identity per neuron at kVision at 0.927, and the shipped genome has six
    // modules -- association, auditory, vision, somato, vocal, expression -- so
    // kVisualForm is not there to read. A genome that adds one can point this
    // field at it by changing this line and nothing else.
    const ModuleRole want = ctx_source_ == 1  ? ModuleRole::kVocal
                            : ctx_source_ == 5 ? ModuleRole::kVision
                            : ctx_source_ >= 2 ? ModuleRole::kAuditory
                                               : ModuleRole::kContext;
    for (uint32_t m = 0; m < module_count_; ++m) {
      if (dna.module(m).role == uint32_t(want)) { ctx_module_ = int32_t(m); break; }
    }
    // A missing source module is not an error: the table is then never indexed
    // and the creature behaves exactly as it did without it. `areax` and
    // `ctxself` check for this rather than trusting it.
    if (ctx_module_ < 0) ctx_slots_ = 0;
    // DNA v53. The competitive partition's state. Only source 2 allocates, so
    // sources 0 and 1 hash exactly as they did.
    if (ctx_slots_ > 0 && ctx_source_ >= 2) {
      if (ctx_slots_ > kMaxContextSlots) {
        ctx_slots_ = 0;
      } else {
        const ModuleState& sms = modules_[uint32_t(ctx_module_)];
        ctx_proto_ = arena.alloc_zeroed<Scalar>(size_t(ctx_slots_) * sms.capacity);
        ctx_acc_ = arena.alloc_zeroed<Scalar>(sms.capacity);
        // Probe 2: the context-only feature EMA. Seeded as a COPY of rate_ema_, so any
        // neuron already born carries the same value; at ctx_feat_tau_ms 1000 the two
        // then run the same arithmetic and stay bit-identical (the build's identity
        // check). Inside the guard required_bytes budgets on (slots > 1, source 4/5).
        if (context_source_is_ema() && h.exploration.context_slots > 1 &&
            h.interneuron.pad > 0u) {
          ctx_feat_ = arena.alloc_zeroed<Scalar>(capacity_);
          for (uint32_t i = 0; i < capacity_; ++i) ctx_feat_[i] = rate_ema_[i];
          ctx_feat_alpha_ = dt_ms_ / Scalar(h.interneuron.pad);
        }
        for (uint32_t c = 0; c < ctx_slots_; ++c) ctx_wins_[c] = kZero;
        ctx_src_target_ = Scalar(dna.module(uint32_t(ctx_module_)).target_rate_hz);
        for (uint32_t m = 0; m < module_count_; ++m) {
          if (dna.module(m).role == uint32_t(ModuleRole::kVocal)) {
            ctx_gate_module_ = int32_t(m);
            ctx_gate_target_ = Scalar(dna.module(m).target_rate_hz);
            break;
          }
        }
        // The ENVELOPE-ONSET gate's source and its derived persistence. Experiment-only:
        // nothing uses either unless set_ctx_gate_mode is called, so the shipped path is
        // untouched. The persistence is the fast filter's own time constant in ticks.
        for (uint32_t m = 0; m < module_count_; ++m) {
          if (dna.module(m).role == uint32_t(ModuleRole::kAuditory)) {
            ctx_env_module_ = int32_t(m);
            break;
          }
        }
        {
          const Scalar tau = h.sim.rate_fast_tau_ms > 0.0f ? h.sim.rate_fast_tau_ms : 50.0f;
          const Scalar n = dt_ms_ > kZero ? tau / dt_ms_ : kZero;
          ctx_env_persist_ = n > kZero ? uint32_t(n) : 1u;
          if (ctx_env_persist_ < 1u) ctx_env_persist_ = 1u;
        }
        if (ctx_gate_module_ < 0 || ctx_gate_target_ <= kZero) ctx_slots_ = 0;
        // Without a setpoint there is no stimulus-independent reference to call
        // a word against, and the episode detector would be back to comparing
        // the module with a version of itself. Refuse rather than run wrong.
        if (ctx_src_target_ <= kZero) ctx_slots_ = 0;
      }
    }
  }
  if (any_burst_) {
    burst_rate_ = arena.alloc_zeroed<Scalar>(capacity_);
    burst_base_ = arena.alloc_zeroed<Scalar>(capacity_);
  }
  if (any_stp_) {
    prev_spike_ = arena.alloc_zeroed<uint32_t>(capacity_);
    syn_res_ = arena.alloc_zeroed<Scalar>(synapse_pool_);
    syn_use_ = arena.alloc_zeroed<Scalar>(synapse_pool_);
  }

  inbox_ = arena.alloc_zeroed<Scalar>(size_t(capacity_) * delay_slots_);
  inbox_apical_ = arena.alloc_zeroed<Scalar>(size_t(capacity_) * delay_slots_);
  spike_list_ = arena.alloc_zeroed<uint32_t>(capacity_);

  if (!arena.ok()) return false;

  // Per-neuron parameters and positions. Positions are drawn for the full
  // capacity, not just the live count, so that a neuron grown in M4 already
  // has a home and the wiring rules stay reproducible.
  uint32_t syn_cursor = 0;
  for (uint32_t m = 0; m < module_count_; ++m) {
    const DnaModule& dm = dna.module(m);
    for (uint32_t k = 0; k < dm.n_max; ++k) {
      const uint32_t i = modules_[m].begin + k;
      module_of_[i] = uint8_t(m);
      v_rest_[i] = Scalar(dm.v_rest);
      v_[i] = Scalar(dm.v_rest);
      // DNA v71. Per-neuron spread on the two intrinsic constants, drawn from a
      // stream of this neuron's OWN, never from `rng`.
      threshold_[i] = het_scaled(dna.header().seed, i, Scalar(dm.threshold),
                                 Scalar(dm.threshold_sigma),
                                 Scalar(dna.header().homeo.threshold_min),
                                 Scalar(dna.header().homeo.threshold_max), 0u);
      target_rate_[i] = Scalar(dm.target_rate_hz);
      noise_amp_[i] = Scalar(dm.noise_amp);
      const Scalar leak_tau = het_scaled(dna.header().seed, i, Scalar(dm.leak_tau_ms),
                                         Scalar(dm.leak_tau_sigma),
                                         Scalar(1e-3), Scalar(1e6), 1u);
      leak_alpha_[i] = clampf(dt_ms_ / leak_tau, kZero, kOne);
      leak_alpha0_[i] = leak_alpha_[i];  // DNA v72's reference point
      // DNA v73. Field index 2, distinct from the threshold's 0 and the leak's
      // 1: sharing an index would make a neuron's three spreads perfectly
      // correlated. Clamped at one tick of floor, matching the burst path's own
      // `if (refrac == 0) refrac = 1` — a zero-tick neuron has no refractory
      // period at all, which is a different mechanism, not a short one.
      refrac_ticks_[i] = uint16_t(het_scaled(dna.header().seed, i,
                                             Scalar(dm.refractory_ms),
                                             Scalar(dm.refractory_sigma), dt_ms_,
                                             Scalar(1e4), 2u) / dt_ms_ + Scalar(0.5));
      pos_x_[i] = rng.uniform() * Scalar(dm.extent[0]);
      pos_y_[i] = rng.uniform() * Scalar(dm.extent[1]);
      pos_z_[i] = rng.uniform() * Scalar(dm.extent[2]);
      is_inhib_[i] = rng.chance(Scalar(dm.inhib_fraction)) ? 1 : 0;
      syn_base_[i] = syn_cursor;
      syn_cap_[i] = uint16_t(dm.max_out_degree);
      syn_count_[i] = 0;
      in_count_[i] = 0;
      syn_cursor += dm.max_out_degree;
    }
  }

  for (uint32_t m = 0; m < kMaxModules; ++m) explore_mult_[m] = kOne;
  // DNA v56. Spike-triggered adaptation, vocal role only. `adapt_jump` 0 leaves
  // both arrays zero and the integrate loop takes the same branch it always did.
  for (uint32_t m = 0; m < kMaxModules; ++m) {
    adapt_jump_[m] = kZero;
    adapt_decay_[m] = kZero;
  }
  // DNA v57. Reciprocal inhibition between two vocal halves, vocal role only.
  for (uint32_t m = 0; m < kMaxModules; ++m) {
    hc_gain_[m] = kZero;
    hc_lo_[m] = kZero;
    hc_hi_[m] = kZero;
    hc_within_[m] = kZero;
  }
  if (dna_.header().vocal.halfcenter_gain > kZero) {
    const Scalar g = Scalar(dna_.header().vocal.halfcenter_gain);
    for (uint32_t m = 0; m < module_count_ && m < kMaxModules; ++m) {
      if (dna_.module(m).role == uint32_t(ModuleRole::kVocal)) {
        hc_gain_[m] = g;
        hc_group_[m] = dna_.header().vocal.halfcenter_group;
        hc_drive_[m] = Scalar(dna_.header().vocal.halfcenter_drive);
        // DNA v76: the weight on the differential term. Clamped non-negative because a
        // negative weight inverts the competition into mutual EXCITATION, which is the
        // v57a/v57b runaway with a sign flip, and nothing in the kernel would bound it.
        hc_within_[m] = clampf(Scalar(dna_.header().vocal.halfcenter_within), kZero,
                               Scalar(8));
      }
    }
  }
  if (dna_.header().vocal.adapt_jump > kZero && dna_.header().vocal.adapt_tau_ms > kZero) {
    const Scalar jump = Scalar(dna_.header().vocal.adapt_jump);
    // Same one-pole form as every other time constant here: alpha = dt / tau.
    const Scalar decay = clampf(Scalar(dna_.header().sim.dt_ms) /
                                    Scalar(dna_.header().vocal.adapt_tau_ms),
                                kZero, kOne);
    for (uint32_t m = 0; m < module_count_ && m < kMaxModules; ++m) {
      if (dna_.module(m).role == uint32_t(ModuleRole::kVocal)) {
        adapt_jump_[m] = jump;
        adapt_decay_[m] = decay;
      }
    }
  }
  drive_comp_ = Scalar(dna.header().exploration.drive_compensation);
  {
    const DnaExploration& ex = dna.header().exploration;
    perturb_decay_ = decay_per(dt_ms_, Scalar(ex.perturb_tau_ms));
    perturb_rate_ = ex.enabled ? Scalar(ex.perturb_rate) : kZero;
    perturb_max_ = Scalar(ex.perturb_max);
    // DNA v72. Gated on `enabled` like the rate above, so switching exploration off
    // switches off both channels rather than leaving one running.
    leak_perturb_ = ex.enabled ? Scalar(ex.leak_perturb) : kZero;
    leak_learn_rate_ = ex.enabled ? Scalar(ex.leak_learn_rate) : kZero;
    leak_learn_max_ = Scalar(ex.leak_learn_max);
    // DNA v41. tau of 0 leaves meta_alpha_ at zero, which takes the pre-v41
    // branch in apply_reward_impl and is bit-identical.
    // A plain 1/N EMA over reward events. See DnaExploration::meta_window for
    // why the window is counted in events and not in milliseconds.
    meta_alpha_ = ex.meta_window > 1.0f ? kOne / Scalar(ex.meta_window)
                  : ex.meta_window > 0.0f ? kOne
                                          : kZero;
    meta_floor_ = clampf(Scalar(ex.meta_floor), kZero, kOne);
    meta_ref_ = Scalar(ex.meta_ref) > kZero ? Scalar(ex.meta_ref) : kOne;
    meta_commit_ = clampf(Scalar(ex.meta_commit), kZero, kOne);
    meta_flow_ = clampf(Scalar(ex.meta_flow), kZero, kOne);
    meta_ratio_ = clampf(Scalar(ex.meta_ratio), kZero, kOne);
    for (uint32_t m = 0; m < kMaxModules; ++m) {
      perturb_scale_[m] = m < dna.module_count() ? Scalar(dna.module(m).explore_scale) : kZero;
    }
  }

  for (uint32_t m = 0; m < kMaxModules; ++m) {
    eta_scale_[m] = m < dna.module_count() ? Scalar(dna.module(m).eta_scale) : kOne;
  }

  {
    const DnaNormalisation& nm = dna.header().normalisation;
    norm_floor_ = Scalar(nm.floor);
    norm_ceiling_ = Scalar(nm.ceiling);
    for (uint32_t m = 0; m < kMaxModules; ++m) {
      const bool have = nm.enabled && m < dna.module_count();
      norm_gain_[m] = have ? Scalar(dna.module(m).norm_gain) : kZero;
      norm_target_[m] = have ? Scalar(dna.module(m).target_rate_hz) : kZero;
    }
  }

  for (uint32_t m = 0; m < module_count_; ++m) wire_intra_module(m, rng);
  for (uint32_t p = 0; p < dna.projection_count(); ++p) {
    wire_projection(dna.projection(p), rng);
  }
  build_reverse_index();
  return true;
}

// The largest magnitude a synapse leaving `src` is allowed to reach. Dale's
// law again: excitatory synapses live in [0, w_max], inhibitory ones in
// [-w_max*gain, 0], and nothing ever crosses zero.
// Whether a projection may recruit this presynaptic neuron (DNA v14).
//
// A source filter rather than a forced weight sign: apply_reward takes a
// synapse's clamp bounds from is_inhib_ of its presynaptic neuron, so a
// negative weight hanging off an excitatory cell would be clamped to [0, ceil]
// and driven back across zero by the first reward that arrived.
bool Network::source_allowed(const DnaProjection& p, uint32_t src_neuron) const {
  switch (ProjectionSource(p.source)) {
    case ProjectionSource::kExcitatory: return !is_inhib_[src_neuron];
    case ProjectionSource::kInhibitory: return is_inhib_[src_neuron];
    default: return true;
  }
}

// DNA v50. See the note in network.h: an inhibitory budget is as bounded as a
// threshold is, so the mechanism has to be able to report its own ceiling.
Scalar Network::isp_saturation(uint32_t module) const {
  const ModuleState& ms = modules_[module];
  uint32_t total = 0, at_ceiling = 0;
  for (uint32_t k = 0; k < ms.count; ++k) {
    const uint32_t i = ms.begin + k;
    if (dead_[i]) continue;
    for (uint32_t s = 0; s < in_count_[i]; ++s) {
      const uint32_t syn = syn_in_[syn_base_[i] + s];
      const uint32_t src = syn_source_[syn];
      if (!is_inhib_[src]) continue;
      ++total;
      if (-syn_weight_[syn] >= weight_ceiling(src) * Scalar(0.999)) ++at_ceiling;
    }
  }
  return total ? Scalar(at_ceiling) / Scalar(total) : kZero;
}

// See set_bias_oracle in network.h. A ramp from -amp at the low end of the range
// to +amp at the high end, sampled at neuron centres so the mean over the range
// is exactly zero.
void Network::consolidate_context_bias(Scalar frac) {
  if (!bias_ctx_ || !bias_bank_ || ctx_slots_ == 0) return;
  if (frac <= kZero) return;
  if (frac > kOne) frac = kOne;
  // Moves, rather than copies: what the bank gains the live table loses, so the
  // creature's total delivered bias is unchanged the instant this runs. That is
  // the property that makes the next bout's learning a fair test -- if dF1 moved
  // here, the measurement would be of the transfer and not of the regrowth.
  for (uint32_t n = 0; n < capacity_; ++n) {
    for (uint32_t c = 0; c < ctx_slots_; ++c) {
      const size_t x = size_t(n) * ctx_slots_ + c;
      const Scalar moved = frac * bias_ctx_[x];
      bias_bank_[x] = clampf(bias_bank_[x] + moved, -perturb_max_ * Scalar(64.0),
                             perturb_max_ * Scalar(64.0));
      bias_ctx_[x] -= moved;
    }
  }
  bank_used_ = true;
}

// DNA v54. The centred position of neuron `i` inside its articulator group, and
// which group that is. Zero-mean across the group BY CONSTRUCTION, because a
// uniform lift of a group is invisible to a centroid readout -- the same reason
// `ctxbias`'s oracle is a ramp and not a constant.
//
// Returns false when this neuron is not in the group-bearing module, which is the
// only honest answer: mode 1 steers what the larynx reads and nothing else.
bool Network::ctx_ramp(uint32_t i, uint32_t* group_out, Scalar* ramp_out) const {
  if (ctx_gain_module_ < 0) return false;
  const ModuleState& ms = modules_[uint32_t(ctx_gain_module_)];
  if (i < ms.begin || i >= ms.begin + ms.count) return false;
  const uint32_t local = i - ms.begin;
  // The decoder's own slicing rule, not a re-derivation of it: a disagreement
  // here would put the ramp across a boundary the readout does not have.
  for (uint32_t g = 0; g < kVocalGroups; ++g) {
    const uint32_t beg = slice_begin(ms.count, kVocalGroups, g);
    const uint32_t end = slice_begin(ms.count, kVocalGroups, g + 1);
    if (local >= beg && local < end) {
      const uint32_t n = end > beg ? end - beg : 0;
      if (n < 2) return false;
      *group_out = g;
      *ramp_out = (Scalar(local - beg) + Scalar(0.5)) / Scalar(n) - Scalar(0.5);
      return true;
    }
  }
  return false;
}

Scalar Network::context_bias(uint32_t i, uint32_t c) const {
  if (c >= ctx_slots_) return kZero;
  if (ctx_param_ == 1u || ctx_rs_gains_) {  // PROBE 47's gains arm reads as mode 1 does
    if (!gain_ctx_) return kZero;
    uint32_t g = 0;
    Scalar ramp = kZero;
    if (!ctx_ramp(i, &g, &ramp)) return kZero;
    return gain_ctx_[size_t(c) * kVocalGroups + g] * ramp;
  }
  return bias_ctx_ ? bias_ctx_[size_t(i) * ctx_slots_ + c] : kZero;
}

// Probe 11. Over the neurons that have a non-zero running mean, i.e. that have
// cashed in under the centred branch with alpha > 0.
double Network::ctx_ubar_rms() const {
  if (!ctx_ubar_) return 0.0;
  double s = 0.0;
  uint32_t n = 0;
  for (uint32_t i = 0; i < capacity_; ++i) {
    if (ctx_ubar_[i] == kZero) continue;
    s += double(ctx_ubar_[i]) * double(ctx_ubar_[i]);
    ++n;
  }
  return n ? std::sqrt(s / double(n)) : 0.0;
}

// Probe 13. RMS over neurons of row_0 − row_1 (every slot pair when there are more),
// skipping neurons whose rows are all zero (never cashed in under an index).
double Network::ctx_row_diff_rms() const {
  if (!bias_ctx_ || ctx_slots_ < 2) return 0.0;
  double s = 0.0;
  uint64_t n = 0;
  for (uint32_t i = 0; i < capacity_; ++i) {
    const Scalar* r = bias_ctx_ + size_t(i) * ctx_slots_;
    bool any = false;
    for (uint32_t c = 0; c < ctx_slots_; ++c) any = any || r[c] != kZero;
    if (!any) continue;
    for (uint32_t a = 0; a < ctx_slots_; ++a)
      for (uint32_t b = a + 1; b < ctx_slots_; ++b) {
        const double d = double(r[a]) - double(r[b]);
        s += d * d;
        ++n;
      }
  }
  return n ? std::sqrt(s / double(n)) : 0.0;
}

// PROBE 22. Largest |sum over slots| of a neuron's rows; the zero-sum branch keeps it 0
// up to rounding unless a row write clamped.
double Network::ctx_row_sum_max() const {
  if (!bias_ctx_ || ctx_slots_ == 0) return 0.0;
  double mx = 0.0;
  for (uint32_t i = 0; i < capacity_; ++i) {
    const Scalar* r = bias_ctx_ + size_t(i) * ctx_slots_;
    double s = 0.0;
    for (uint32_t c = 0; c < ctx_slots_; ++c) s += double(r[c]);
    mx = std::max(mx, std::fabs(s));
  }
  return mx;
}

// PROBE 47 (ROADMAP "PROBE 47 DRAFT"), the row step; see network.h. A refused call changes
// nothing, so the creature stays as hatched.
bool Network::set_ctx_row_step_for_test(uint32_t mode, Scalar k) {
  if (ctx_rs_field_) return false;  // DNA v89: the genome already set the row step
  const bool finite = (k - k) == kZero;  // false for NaN and for either infinity
  if (mode > 1u || !finite || !(k > kZero)) return false;
  // The fixed share on the per-neuron rows with at least two slots, the gains and ramps the
  // mode-1 projection needs, and no step yet: the switch never changes a running creature.
  if (!ctx_fs_ || ctx_param_ != 0u || ctx_slots_ < 2u || tick_ != 0u) return false;
  if (gain_ctx_ == nullptr || ctx_ramp_ == nullptr || ctx_group_ == nullptr) return false;
  // Every path that reads the rows by itself would not see the gains: the v58 set point, the
  // v41 brake and its slow context store, and the bank.
  if (meta_commit_ != kZero || meta_slow_ctx_ != nullptr || bank_used_) return false;
  for (uint32_t m = 0; m < module_count_; ++m)
    if (dna_.module(m).ip_bias_gain != 0.0f) return false;
  ctx_rs_on_ = true;
  ctx_rs_gains_ = mode == 1u;
  ctx_rs_k_ = k;
  return true;
}

// PROBE 33 (ROADMAP "PROBE 33 DRAFT"), the own-voice hold; see network.h. Every call resets
// the switch's state, so a mode set twice starts clean.
bool Network::set_ctx_listen_for_test(uint32_t mode) {
  ctx_listen_mode_ = 0;
  ctx_listen_.clear();
  ctx_listen_left_ = 0;
  ctx_self_heard_ = false;
  ctx_bout_open_ = false;
  ctx_bout_changed_ = false;
  ctx_listen_n_ = CtxListenCounts{};
  if (mode == 0u) return true;
  const DnaHeader& h = dna_.header();
  // Only the read the draft describes: source 4 on the ear with two slots, the plain
  // nearest-prototype read (gate 0: no per-tick learning, conscience or vigilance at the read;
  // ctx_param 0: the plain table), rate_ema_ as the feature (probe 2's copy off), and no
  // self-hearing delay, which the guard below does not include. Mode 3 is probe 34's.
  if (mode > 3u || ctx_source_ != 4u || ctx_slots_ != 2u || ctx_module_ < 0 ||
      ctx_proto_ == nullptr || ctx_proto_gate_ != 0u || ctx_param_ != 0u ||
      ctx_feat_ != nullptr || h.audio.self_delay_ms != 0.0f || h.audio.sample_rate == 0u)
    return false;
  // G. The last own sample leaves the cochlea's window and the encoder's frame hold after
  // (window + hop) samples; the read module's membrane then forgets it on its own leak_tau_ms.
  // One time constant of that; the after-response beyond it is disclosed, not excluded.
  const double sound_ms =
      1000.0 * double(h.audio.window + h.audio.hop) / double(h.audio.sample_rate);
  const double leak_ms = double(dna_.module(uint32_t(ctx_module_)).leak_tau_ms);
  ctx_listen_guard_ = uint32_t((sound_ms + leak_ms) / double(dt_ms_) + 0.5);
  // Allocated here, outside any tick, as a COPY: equal at this instant, and with every tick
  // quiet the two run the same arithmetic and stay equal (the vacuity self-check).
  ctx_listen_.assign(rate_ema_, rate_ema_ + capacity_);
  ctx_listen_mode_ = mode;
  return true;
}

void Network::set_ctx_glottis_for_test(bool open, bool awake) {
  ctx_glottis_open_ = open && !ctx_listen_quiet_;
  ctx_glottis_awake_ = awake;
  // Self-heard while the glottis is open and on the G ticks after it closes. Probe 34's
  // vacuity hook counts every tick as self-heard (the glottis and the bouts stay as passed).
  if (ctx_listen_self_) {
    ctx_self_heard_ = true;
  } else if (ctx_glottis_open_) {
    ctx_listen_left_ = ctx_listen_guard_;
    ctx_self_heard_ = true;
  } else if (ctx_listen_left_ > 0u) {
    --ctx_listen_left_;
    ctx_self_heard_ = true;
  } else {
    ctx_self_heard_ = false;
  }
}

// The two reads of this tick, and the dose counters (awake ticks only). A bout is counted when
// it closes, so `bouts` and `bouts_changed` cover the same bouts.
void Network::ctx_listen_note_read(uint32_t used, uint32_t other) {
  ctx_read_used_ = used;
  ctx_read_other_ = other;
  if (!ctx_glottis_awake_) return;
  CtxListenCounts& k = ctx_listen_n_;
  ++k.awake;
  const bool differ = used != other;
  if (ctx_self_heard_) {
    ++k.self_heard;
    if (differ) ++k.differ_self;
  } else if (differ) {
    ++k.differ_quiet;
  }
  if (ctx_glottis_open_) {
    if (!ctx_bout_open_) {
      ctx_bout_open_ = true;
      ctx_bout_changed_ = false;
      ctx_bout_read_ = used;
    } else if (used != ctx_bout_read_) {
      ctx_bout_changed_ = true;
    }
  } else if (ctx_bout_open_) {
    ctx_bout_open_ = false;
    ++k.bouts;
    if (ctx_bout_changed_) ++k.bouts_changed;
  }
}

void Network::ctx_listen_note_cash_in(bool feedback) {
  if (ctx_listen_mode_ == 0u || !feedback || !ctx_present_ || !ctx_glottis_awake_) return;
  ++ctx_listen_n_.feedback;
  if (ctx_read_used_ != ctx_read_other_) ++ctx_listen_n_.feedback_differ;
}

double Network::ctx_listen_gap() const {
  if (ctx_listen_.empty() || ctx_module_ < 0) return 0.0;
  const ModuleState& sms = modules_[uint32_t(ctx_module_)];
  double mx = 0.0;
  for (uint32_t n = 0; n < sms.count; ++n) {
    const uint32_t i = sms.begin + n;
    mx = std::max(mx, std::fabs(double(ctx_listen_[i]) - double(rate_ema_[i])));
  }
  return mx;
}

// PROBE 24, k-means++ seeding (Arthur & Vassilvitskii 2007): 1a, one centre uniformly
// from the pool; 1b, each next centre drawn with probability D(x)^2 / sum D^2, D the
// distance to the nearest centre already chosen; 1c, until every slot has one. The draws
// are a splitmix64 COUNTER seeded from the genome's seed and a fixed salt -- a pure
// function of the seed, deterministic, and never rng_, so the shared stream that feeds
// the membrane noise is not advanced (rng.h: "do not add a second stream" guards that
// stream's order, which this leaves alone). Each seeded slot gets 1 win; the distance
// scale starts empty, so the conscience reads its first scale from the first commit.
void Network::ctx_kpp_seed(uint32_t len, uint32_t cap) {
  const uint32_t n = ctx_kpp_n_;
  uint64_t st = dna_.header().seed ^ 0x6B6D65616E732B2BULL;  // "kmeans++"
  auto draw = [&st]() {
    st += 0x9E3779B97F4A7C15ULL;
    uint64_t z = st;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= z >> 31;
    return double(z >> 11) * (1.0 / 9007199254740992.0);  // [0, 1)
  };
  const auto dist2 = [&](uint32_t a, uint32_t b) {
    const Scalar* pa = ctx_kpp_pool_.data() + size_t(a) * len;
    const Scalar* pb = ctx_kpp_pool_.data() + size_t(b) * len;
    double d = 0.0;
    for (uint32_t k = 0; k < len; ++k) {
      const double e = double(pa[k]) - double(pb[k]);
      d += e * e;
    }
    return d;
  };
  uint32_t pick[aibaby::kMaxContextSlots] = {};
  uint32_t p0 = uint32_t(draw() * double(n));
  if (p0 >= n) p0 = n - 1u;
  pick[0] = p0;
  std::vector<double> d2(n);
  for (uint32_t j = 0; j < n; ++j) d2[j] = dist2(j, p0);
  for (uint32_t c = 1; c < ctx_slots_; ++c) {
    double total = 0.0;
    for (uint32_t j = 0; j < n; ++j) total += d2[j];
    uint32_t pc = pick[0];
    if (!(total > 0.0)) {
      ctx_kpp_nodraw_ = true;  // every pooled mean coincides: nothing to weigh
    } else {
      const double u = draw() * total;
      double cum = 0.0;
      uint32_t last_pos = pick[0];
      bool got = false;
      for (uint32_t j = 0; j < n && !got; ++j) {
        if (d2[j] <= 0.0) continue;
        last_pos = j;
        cum += d2[j];
        if (u < cum) {
          pc = j;
          got = true;
        }
      }
      if (!got) pc = last_pos;  // rounding at the top end: the last member with weight
    }
    pick[c] = pc;
    for (uint32_t j = 0; j < n; ++j) d2[j] = std::min(d2[j], dist2(j, pc));
  }
  for (uint32_t c = 0; c < ctx_slots_; ++c) {
    Scalar* proto = ctx_proto_ + size_t(c) * cap;
    const Scalar* src = ctx_kpp_pool_.data() + size_t(pick[c]) * len;
    for (uint32_t k = 0; k < len; ++k) proto[k] = src[k];
    ctx_wins_[c] = kOne;
    ctx_kpp_pick_[c] = int32_t(pick[c]);
    ctx_kpp_pick_x2_[c] = ctx_kpp_x2_[pick[c]];
  }
  ctx_dsum_ = kZero;
  ctx_dn_ = kZero;
  ctx_kpp_fired_ = 1u;
  ctx_kpp_event_ = ctx_events_;
}

// PROBE 16. Neuron i's terms in the pooled sums, recomputed from its own sums and
// swapped in: d_h,c = (mean step under word c in half h) - (the mean of those over
// words), and the terms are sum_c d_even,c·d_odd,c and sum_c (d_even,c² + d_odd,c²)/2.
// A neuron with any empty (half, word) cell contributes nothing yet.
void Network::ctx_eb_refresh(uint32_t i) {
  const uint32_t S = ctx_slots_;
  double d[2][kMaxContextSlots] = {};
  bool full = S >= 2u && S <= kMaxContextSlots;
  for (uint32_t h = 0; h < 2 && full; ++h) {
    double mean = 0.0;
    for (uint32_t c = 0; c < S; ++c) {
      const size_t k = (size_t(i) * 2 + h) * S + c;
      if (ctx_eb_cnt_[k] == 0) {
        full = false;
        break;
      }
      d[h][c] = ctx_eb_sum_[k] / double(ctx_eb_cnt_[k]);
      mean += d[h][c];
    }
    if (!full) break;
    mean /= double(S);
    for (uint32_t c = 0; c < S; ++c) d[h][c] -= mean;
  }
  double prod = 0.0, sq = 0.0;
  if (full) {
    for (uint32_t c = 0; c < S; ++c) {
      prod += d[0][c] * d[1][c];
      sq += 0.5 * (d[0][c] * d[0][c] + d[1][c] * d[1][c]);
    }
  }
  double* t = ctx_eb_term_ + size_t(i) * 2;
  ctx_eb_num_ += prod - t[0];
  ctx_eb_den_ += sq - t[1];
  t[0] = prod;
  t[1] = sq;
}

// R, the pooled split-half reliability, <= 1 by Cauchy-Schwarz; 0 before any neuron
// has filled all its cells.
double Network::ctx_eb_r() const {
  return ctx_eb_den_ > 0.0 ? ctx_eb_num_ / ctx_eb_den_ : 0.0;
}

// g = 2R+/(1+R+), Spearman-Brown's whole-length reliability, positive part
// (Efron & Morris 1975's max(0, .)). In [0, 1].
double Network::ctx_eb_g() const {
  const double r = std::min(1.0, std::max(0.0, ctx_eb_r()));
  return 2.0 * r / (1.0 + r);
}

uint32_t Network::ctx_ubar_live() const {
  if (!ctx_ubar_) return 0;
  uint32_t n = 0;
  for (uint32_t i = 0; i < capacity_; ++i) n += ctx_ubar_[i] != kZero ? 1u : 0u;
  return n;
}

Scalar Network::bias_oracle_at(uint32_t i) const {
  Scalar out = kZero;
  for (uint32_t k = 0; k < bias_oracle_n_; ++k) {
    const BiasOracle& b = bias_oracle_[k];
    if (i < b.lo || i >= b.hi) continue;
    const Scalar n = Scalar(b.hi - b.lo);
    const Scalar pos = (Scalar(i - b.lo) + Scalar(0.5)) / n;
    out += b.amp * (Scalar(2) * pos - kOne);
  }
  return out;
}

Scalar Network::weight_ceiling(uint32_t src) const {
  const Scalar w_max = Scalar(dna_.header().homeo.w_max);
  if (!is_inhib_[src]) return w_max;
  return w_max * Scalar(dna_.module(module_of_[src]).inhib_gain);
}

void Network::rebuild_reverse_index() {
  // Every forward synapse gets exactly one reverse entry, and the reverse
  // pool is the same size as the forward one, so the only way this overflows
  // is a neuron with more incoming than max_out_degree allows.
  //
  // Recomputed from scratch rather than patched, because pruning moves
  // surviving synapses into the slots the dead ones vacated and every reverse
  // entry is a slot index. The drop counters are recomputed with it: they
  // describe the structure that exists now, and after a prune that is a
  // different structure.
  for (uint32_t i = 0; i < capacity_; ++i) in_count_[i] = 0;
  dropped_reverse_ = 0;
  for (uint32_t m = 0; m < kMaxModules; ++m) dropped_reverse_by_module_[m] = 0;

  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      if (dead_[i]) continue;
      const uint32_t base = syn_base_[i];
      for (uint32_t s = 0; s < syn_count_[i]; ++s) {
        const uint32_t syn = base + s;
        const uint32_t j = syn_target_[syn];
        if (in_count_[j] >= syn_cap_[j]) {
          ++dropped_reverse_;
          ++dropped_reverse_by_module_[module_of_[j]];
          continue;
        }
        syn_in_[syn_base_[j] + in_count_[j]] = syn;
        ++in_count_[j];
      }
    }
  }
}

// DNA v24. Per-neuron weight for the pooling interneurons, proportional to how
// much of the source module that neuron actually receives, normalised so the
// mean is 1 and `ffi_gain` keeps the scale it had in v21/v22.
//
// v22 subtracted the same amount from every target and did not work. The
// algebra says why: projprobe's `centred` arm computes
// sum_{i in S_j}(x_i - m) = sum(x_i) - |S_j| * m, and a uniform term computes
// sum(x_i) - g * m. Those agree only if every target has the same fan-in, and
// at density 0.03 over ~1024 sources |S_j| is Poisson with mean 31 and spread
// +/-5.5 — an 18% variation whose residual scales with the very common mode the
// term is meant to remove. A real basket cell innervates in proportion to its
// target's excitatory input rather than equally across the population.
void Network::capture_ffi_weights() {
  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    const int32_t src = dna_.module(m).ffi_source;
    if (src < 0 || uint32_t(src) >= module_count_) {
      for (uint32_t k = 0; k < ms.count; ++k) ffi_w_[ms.begin + k] = kZero;
      continue;
    }
    Scalar total = kZero;
    uint32_t counted = 0;
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t j = ms.begin + k;
      Scalar n = kZero;
      for (uint32_t t = 0; t < in_count_[j]; ++t) {
        const uint32_t syn = syn_in_[syn_base_[j] + t];
        if (module_of_[syn_source_[syn]] == uint32_t(src)) n += kOne;
      }
      ffi_w_[j] = n;
      total += n;
      ++counted;
    }
    // DNA v40. A learning interneuron starts predicting NOTHING and grows into
    // its prediction, which is what Sacramento's microcircuit does and what the
    // first run of `errprobe` said in one number: starting from v24's
    // in-degree weight, a tuft-mounted interneuron over-subtracts so hard that
    // the compartment sits at |apical| 78.97 and never plateaus once. That
    // weight is calibrated for the soma's synaptic drive and there is no reason
    // it should also be the right scale for a top-down tract.
    //
    // The fixed arm keeps the v24 value on purpose: it is the control that
    // shows a fixed pooling weight cannot land on a tuft at all.
    if (ffi_apical_[m] && ffi_learn_[m] > kZero) {
      for (uint32_t k = 0; k < ms.count; ++k) ffi_w_[ms.begin + k] = kZero;
      continue;
    }
    // Normalise to mean 1. A module with no afferents from the source gets
    // zero everywhere, which disables the term rather than dividing by zero.
    const Scalar mean = counted > 0 ? total / Scalar(counted) : kZero;
    for (uint32_t k = 0; k < ms.count; ++k) {
      ffi_w_[ms.begin + k] = mean > kZero ? ffi_w_[ms.begin + k] / mean : kZero;
    }
  }
}

// Synaptic scaling holds each neuron near the total drive it was born with,
// rather than near a number someone typed into the genome. Self-calibrating,
// and the setpoint survives any rewiring the DNA describes.
//
// Called once, at birth. Growth and pruning adjust the setpoints by the weight
// they add or remove instead of recapturing them: recapturing would re-centre
// the band on whatever the creature had just learned, which is precisely the
// deviation from birth that scaling exists to bound.
void Network::capture_scaling_setpoints() {
  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t j = ms.begin + k;
      Scalar sum = kZero;
      for (uint32_t s = 0; s < in_count_[j]; ++s) {
        sum += absf(syn_weight_[syn_in_[syn_base_[j] + s]]);
      }
      w_in_target_[j] = sum;
      w_in_struct_[j] = sum;
    }
  }
}

void Network::build_reverse_index() {
  rebuild_reverse_index();
  capture_scaling_setpoints();
  capture_ffi_weights();
}

uint16_t Network::delay_ticks(Scalar ms) const {
  Scalar t = ms / dt_ms_;
  // Delay must be at least one tick: a zero-tick delay would deliver into the
  // slot the tick loop is currently draining, and the spike would vanish.
  uint32_t ticks = uint32_t(t + Scalar(0.5));
  if (ticks < 1) ticks = 1;
  if (ticks > delay_slots_ - 1) ticks = delay_slots_ - 1;
  return uint16_t(ticks);
}

bool Network::add_synapse(uint32_t src, uint32_t dst, Scalar weight, uint16_t delay) {
  if (syn_count_[src] >= syn_cap_[src]) {
    ++dropped_synapses_;
    ++dropped_by_module_[module_of_[src]];
    return false;
  }
  const uint32_t slot = syn_base_[src] + syn_count_[src];
  syn_target_[slot] = dst;
  syn_source_[slot] = src;
  syn_weight_[slot] = weight;
  syn_delay_[slot] = delay;
  syn_delay0_[slot] = delay;
  syn_elig_[slot] = kZero;
  syn_traffic_[slot] = kZero;
  // DNA v36. Born with a full vesicle pool and nothing released yet, which is
  // what makes the first spike after birth deliver exactly the genome's
  // weight. A synapse grown by M4 mid-life comes through here too, so it joins
  // the tract rested rather than inheriting whatever the slot last held.
  if (any_stp_) {
    syn_res_[slot] = kOne;
    syn_use_[slot] = kZero;
  }
  ++syn_count_[src];
  return true;
}

void Network::wire_intra_module(uint32_t m, Rng& rng) {
  const DnaModule& dm = dna_.module(m);
  const ModuleState& ms = modules_[m];
  const Scalar radius = Scalar(dm.conn_radius);
  const Scalar inv_radius = kOne / radius;
  const Scalar velocity = Scalar(dna_.header().sim.conduction_velocity);

  for (uint32_t a = 0; a < ms.count; ++a) {
    const uint32_t i = ms.begin + a;
    for (uint32_t b = 0; b < ms.count; ++b) {
      if (a == b) continue;
      const uint32_t j = ms.begin + b;
      const Scalar dx = pos_x_[i] - pos_x_[j];
      const Scalar dy = pos_y_[i] - pos_y_[j];
      const Scalar dz = pos_z_[i] - pos_z_[j];
      const Scalar d2 = dx * dx + dy * dy + dz * dz;
      if (d2 >= radius * radius) continue;  // hard cutoff, so wiring stays sparse

      const Scalar d = sqrtf(d2);
      // Linear falloff with finite support rather than an exponential: it
      // guarantees no long-range stragglers, and it is one multiply in a
      // fixed-point port.
      const Scalar p = Scalar(dm.conn_density) * (kOne - d * inv_radius);
      if (!rng.chance(p)) continue;

      Scalar w = Scalar(dm.weight_init) * (kOne + Scalar(0.3) * rng.normal());
      if (w < kZero) w = kZero;
      if (is_inhib_[i]) w = -w * Scalar(dm.inhib_gain);

      add_synapse(i, j, w, delay_ticks(d / velocity));
    }
  }

  // DNA v42. The asymmetric pass. Runs after the distance rule and adds to it
  // rather than replacing it, so a chain module keeps whatever local dynamics
  // it had — the chain is the thing that carries activity FORWARD, not the
  // whole of the module's wiring.
  if (dm.chain_weight > 0.0f && dm.chain_group > 0) {
    const uint16_t link = delay_ticks(Scalar(dm.chain_delay_ms));
    const uint32_t g = dm.chain_group;
    for (uint32_t a = 0; a < ms.count; ++a) {
      const uint32_t i = ms.begin + a;
      // An inhibitory neuron does not carry the chain. A link has to EXCITE the
      // next population or there is nothing to propagate, and letting the 20%
      // inhibitory cells lay down negative links would make the forward
      // direction a mixture that cancels.
      if (is_inhib_[i]) continue;
      const uint32_t next_lo = (a / g + 1) * g;
      const uint32_t next_hi = next_lo + g;
      if (next_lo >= ms.count) continue;  // nothing wraps: a syllable, not a loop
      for (uint32_t b = next_lo; b < next_hi && b < ms.count; ++b) {
        if (!rng.chance(Scalar(dm.chain_density))) continue;
        Scalar w = Scalar(dm.chain_weight) * (kOne + Scalar(0.3) * rng.normal());
        if (w < kZero) w = kZero;
        add_synapse(i, ms.begin + b, w, link);
      }
    }
  }
}

// A retinotopic, orientation-selective map from the retina onto a cortical
// module: the Hubel–Wiesel simple cell, built the way one is actually built.
//
// Every projection before DNA v7 connected a random `density` of pairs, and
// that is why the association module could never tell a cube from a ball. A
// random projection is a mixer — it can carry a pattern through, attenuated,
// but the categories it hands downstream are the categories its input already
// had. Measurement said so precisely: shape was legible in the retina's spike
// timing at 0.70 and in B1's at chance, and neither more density nor a faster
// membrane moved it. What was missing was not bandwidth but a stage that makes
// *orientation* an explicit thing a neuron can be about.
//
// The target's own position in its module volume is read as the whole of its
// receptive field, which is §3.2's spatial premise taken seriously:
//
//   x, y  -> where on the retina this cell looks
//   z     -> its preferred orientation, over [0, pi)
//
// Cortex does something very close to this — retinotopy across the surface,
// orientation turning through pinwheels — and it buys two things for free.
// Intra-module wiring is distance-based, so V1 neurons that are near in *all
// three* axes are wired together, which is exactly the iso-orientation
// horizontal connectivity of real V1. And a neuron grown at a coordinate would
// inherit a sensible field rather than a random one, if V1 were ever allowed to
// grow (it is not — see growable()).
//
// The sign structure of the field lives in ON/OFF channel identity rather than
// in the sign of any synapse: the positive lobe recruits ON cells, the negative
// lobe OFF cells, and both *excite* the simple cell. That is what a real simple
// cell does, and it is the only arrangement that survives Dale's law.
void Network::wire_projection_gabor(const DnaProjection& p, Rng& rng) {
  const ModuleState& src = modules_[p.src];
  const ModuleState& dst = modules_[p.dst];
  const DnaModule& dst_dna = dna_.module(p.dst);
  const DnaVision& vis = dna_.header().vision;

  const uint32_t features = vision_features(vis);
  const uint32_t cells = vision_cells(vis);
  if (features == 0 || cells == 0 || src.count == 0 || dst.count == 0) return;

  const Scalar aspect2 = Scalar(p.rf_aspect) * Scalar(p.rf_aspect);
  const Scalar floor_amp = Scalar(p.rf_floor);
  const Scalar mag = Scalar(p.rf_magnification);

  for (uint32_t b = 0; b < dst.count; ++b) {
    const uint32_t j = dst.begin + b;

    // Position and preferred orientation, read straight off the volume, with
    // the field's centre pulled toward the fovea by the magnification factor.
    const Scalar uj = magnify(pos_x_[j] / Scalar(dst_dna.extent[0]), mag);
    const Scalar vj = magnify(pos_y_[j] / Scalar(dst_dna.extent[1]), mag);
    const Scalar theta = Scalar(3.14159265) * pos_z_[j] / Scalar(dst_dna.extent[2]);
    const Scalar ct = Scalar(cosf(float(theta)));
    const Scalar st = Scalar(sinf(float(theta)));

    // The sampling pitch where this cell is looking, taken from the nearest
    // ganglion cell. This is what makes the field eccentricity-invariant: the
    // same simple cell in the fovea and in the outer ring covers the same
    // number of inputs, over eight times the visual angle.
    Scalar pitch = kZero;
    Scalar best = Scalar(1e9);
    for (uint32_t c = 0; c < cells; ++c) {
      const VisionCell g = vision_cell(vis, c);
      const Scalar dx = Scalar(g.u) - uj;
      const Scalar dy = Scalar(g.v) - vj;
      const Scalar d2 = dx * dx + dy * dy;
      if (d2 < best) { best = d2; pitch = Scalar(g.pitch); }
    }
    if (pitch <= kZero) continue;

    const Scalar sigma = Scalar(p.rf_sigma) * pitch;
    const Scalar inv_2sigma2 = kOne / (Scalar(2) * sigma * sigma);
    const Scalar k_lambda = Scalar(6.2831853) / (Scalar(p.rf_lambda) * pitch);
    // Past three sigma the envelope contributes less than a part in ten
    // thousand; testing the whole retina against every target would build the
    // same map at several times the cost.
    const Scalar reach2 = Scalar(9) * sigma * sigma;

    for (uint32_t a = 0; a < src.count; ++a) {
      const uint32_t i = src.begin + a;
      // Long-range projections are excitatory. The inhibitory fraction of a
      // sensory module is local circuitry, and letting it into the field would
      // sign-flip a fifth of the receptive field and scale it by inhib_gain —
      // which is not a noisier simple cell, it is a different one.
      if (is_inhib_[i]) continue;

      const uint32_t f = slice_of(src.count, features, a);
      const VisionCell cell = vision_cell(vis, f / 2);
      if (cell.pitch <= kZero) continue;

      const Scalar dx = Scalar(cell.u) - uj;
      const Scalar dy = Scalar(cell.v) - vj;
      if (dx * dx + dy * dy > reach2) continue;

      // Into the cell's frame: x' across the preferred orientation (the axis
      // the grating runs along), y' parallel to it.
      const Scalar xr = dx * ct + dy * st;
      const Scalar yr = -dx * st + dy * ct;
      const Scalar env = Scalar(expf(-float((xr * xr + aspect2 * yr * yr) * inv_2sigma2)));
      const Scalar lobe = env * Scalar(cosf(float(k_lambda * xr)));

      // Feature parity is the ON/OFF channel, exactly as the host packs it.
      const bool on_cell = (f % 2) == 0;
      const Scalar amp = on_cell ? lobe : -lobe;
      if (amp < floor_amp) continue;
      if (!rng.chance(birth_density(p))) continue;

      Scalar w = birth_weight(p) * amp * (kOne + Scalar(0.3) * rng.normal());
      if (w < kZero) w = kZero;

      const Scalar jitter = Scalar(p.delay_jitter_ms) * rng.signed_uniform();
      Scalar ms = Scalar(p.delay_ms) + jitter;
      if (ms < kZero) ms = kZero;
      add_synapse(i, j, w, delay_ticks(ms));
    }
  }
}

// The conjunction stage: cells selective for the *radius of a curve*, built
// over the oriented cells V1 supplies.
//
// DNA v7 made orientation explicit and measurement said plainly that this was
// not enough — V1 carried 0.567 of the cube-versus-ball distinction where the
// retina carried 0.993. The reason is not a defect in V1. Area-matched, a
// square and a disc present the same orientations in the same amounts; a
// histogram of local edge orientation cannot tell them apart even in principle.
// What differs is arrangement, and the cheapest arrangement that separates
// these two toys is curvature.
//
// So a form cell asks one question of its neighbourhood: are these edges
// tangent to a common circle of radius r? Every point on a disc's boundary
// answers yes at once, which is what makes the response enormous and
// unambiguous. A square's boundary is tangent to that circle at four points and
// runs away from it everywhere else. This is a radial-frequency cell, which is
// a V4 property rather than a V2 one — the hierarchy position is V2's and the
// computation is V4's, and the role is named for the computation.
//
// The target's coordinates carry the whole parameterisation again:
//
//   x, y  -> where on the retina the circle is centred
//   z     -> its radius, over [rf_radius_min, rf_radius_max]
//
// No reference orientation is needed and that is the point of choosing this
// template over an angle detector: tangency is rotation-invariant, so three
// coordinates are enough and a corner is detected however it is turned.
void Network::wire_projection_curvature(const DnaProjection& p, Rng& rng) {
  const ModuleState& src = modules_[p.src];
  const ModuleState& dst = modules_[p.dst];
  const DnaModule& src_dna = dna_.module(p.src);
  const DnaModule& dst_dna = dna_.module(p.dst);
  const DnaVision& vis = dna_.header().vision;
  if (src.count == 0 || dst.count == 0) return;

  // V1's map is defined by the gabor projection that built it, so this one has
  // to read the same parameters rather than assume them. A form cortex wired
  // over a differently-magnified V1 than the one that exists is a cortex
  // looking at the wrong part of the visual field, and nothing downstream would
  // report it.
  const DnaProjection* fromv1 = nullptr;
  for (uint32_t i = 0; i < dna_.projection_count(); ++i) {
    const DnaProjection& q = dna_.projection(i);
    if (q.kind == uint32_t(ProjectionKind::kGabor) && q.dst == p.src) fromv1 = &q;
  }
  if (!fromv1) return;  // the genome validator refuses this case

  const uint32_t cells = vision_cells(vis);
  const Scalar fovea_pitch = cells ? Scalar(vision_cell(vis, 0).pitch) : Scalar(0.03);
  const Scalar sigma_r = Scalar(p.rf_sigma) * fovea_pitch;
  const Scalar inv_2sr2 = kOne / (Scalar(2) * sigma_r * sigma_r);
  const Scalar sigma_t = Scalar(p.rf_tangent_sigma);
  const Scalar inv_2st2 = kOne / (Scalar(2) * sigma_t * sigma_t);
  const Scalar floor_amp = Scalar(p.rf_floor);
  const Scalar half_pi = Scalar(1.57079633);
  const Scalar pi = Scalar(3.14159265);

  for (uint32_t b = 0; b < dst.count; ++b) {
    const uint32_t j = dst.begin + b;
    const Scalar uj = magnify(pos_x_[j] / Scalar(dst_dna.extent[0]),
                              Scalar(p.rf_magnification));
    const Scalar vj = magnify(pos_y_[j] / Scalar(dst_dna.extent[1]),
                              Scalar(p.rf_magnification));
    const Scalar zt = pos_z_[j] / Scalar(dst_dna.extent[2]);
    const Scalar radius =
        Scalar(p.rf_radius_min) + zt * (Scalar(p.rf_radius_max) - Scalar(p.rf_radius_min));
    if (radius <= kZero) continue;

    for (uint32_t a = 0; a < src.count; ++a) {
      const uint32_t i = src.begin + a;
      if (is_inhib_[i]) continue;  // long-range projections are excitatory

      // Where this V1 cell looks and what it is tuned to — the same map its own
      // afferents were built from.
      const Scalar ui = magnify(pos_x_[i] / Scalar(src_dna.extent[0]),
                                Scalar(fromv1->rf_magnification));
      const Scalar vi = magnify(pos_y_[i] / Scalar(src_dna.extent[1]),
                                Scalar(fromv1->rf_magnification));
      const Scalar theta_i = pi * pos_z_[i] / Scalar(src_dna.extent[2]);

      const Scalar dx = ui - uj;
      const Scalar dy = vi - vj;
      const Scalar d = Scalar(sqrtf(float(dx * dx + dy * dy)));
      // Does it sit on the circle?
      const Scalar dr = d - radius;
      if (dr * dr * inv_2sr2 > Scalar(9)) continue;  // past three sigma
      const Scalar radial = Scalar(expf(-float(dr * dr * inv_2sr2)));

      // Is it pointing along it? The tangent to a circle at angular position
      // psi is psi + 90 degrees, and orientations wrap at 180.
      if (d <= kZero) continue;
      const Scalar psi = Scalar(atan2f(float(dy), float(dx)));
      Scalar diff = theta_i - (psi + half_pi);
      while (diff < -half_pi) diff += pi;
      while (diff > half_pi) diff -= pi;
      const Scalar tangential = Scalar(expf(-float(diff * diff * inv_2st2)));

      const Scalar amp = radial * tangential;
      if (amp < floor_amp) continue;
      if (!rng.chance(birth_density(p))) continue;

      Scalar w = birth_weight(p) * amp * (kOne + Scalar(0.3) * rng.normal());
      if (w < kZero) w = kZero;
      const Scalar jitter = Scalar(p.delay_jitter_ms) * rng.signed_uniform();
      Scalar ms = Scalar(p.delay_ms) + jitter;
      if (ms < kZero) ms = kZero;
      add_synapse(i, j, w, delay_ticks(ms));
    }
  }
}

// DNA v43. A place-to-place map: where a source neuron sits decides where it
// lands. Everything reaching the larynx has been kRandom, and a random
// projection touches every position of the target with equal probability, so
// the centroid the vocal decoder reads sits at 0.5 however loud the tract is.
// That is the measured HVC failure — more weight drones before it articulates.
//
// The footprint is Gaussian rather than a hard slice so that 400 sources can
// cover 14 targets without holes. `topo_sigma` is in units of the destination
// RANGE, not of the whole module, or a genome retargeting the map at a
// different group would silently change its own spread — the shared-constant
// bug class this project has audited before.
void Network::wire_projection_topographic(const DnaProjection& p, Rng& rng) {
  const ModuleState& src = modules_[p.src];
  const ModuleState& dst = modules_[p.dst];
  const DnaModule& src_dna = dna_.module(p.src);
  if (src.count == 0 || dst.count == 0) return;

  const float slo = p.topo_src_lo, shi = p.topo_src_hi;
  const float span = p.topo_dst_hi - p.topo_dst_lo;   // negative REVERSES the map
  const float sigma = p.topo_sigma * std::fabs(span);
  // A genome that asks for an empty source range or a zero footprint has asked
  // for nothing, and wiring nothing silently is how a sweep measures the same
  // creature N times. Leave the tract unwired and let the caller's dropped
  // synapse check speak.
  if (!(shi > slo) || !(sigma > 0.0f)) return;

  for (uint32_t a = 0; a < src.count; ++a) {
    const uint32_t i = src.begin + a;
    const float sp = (float(a) + 0.5f) / float(src.count);
    for (uint32_t b = 0; b < dst.count; ++b) {
      // Coin first, filter second — the same discipline as the random path, and
      // for the same reason: consuming a different number of draws would
      // re-roll every projection wired after this one.
      if (!rng.chance(birth_density(p))) continue;
      if (!source_allowed(p, i)) continue;
      if (sp < slo || sp >= shi) continue;

      const float u = (sp - slo) / (shi - slo);
      const float centre = p.topo_dst_lo + u * span;
      const float dp = (float(b) + 0.5f) / float(dst.count);
      const float off = dp - centre;
      const float g = std::exp(-(off * off) / (2.0f * sigma * sigma));
      // Two sigma. Past that the synapse carries almost nothing but still costs
      // an arena slot and still adds common-mode drive to the group, which is
      // the one thing this kind exists to avoid.
      if (g < 0.135f) continue;

      const uint32_t j = dst.begin + b;
      Scalar w = birth_weight(p) * Scalar(g) * (kOne + Scalar(0.3) * rng.normal());
      if (w < kZero) w = kZero;
      if (is_inhib_[i]) w = -w * Scalar(src_dna.inhib_gain);

      const Scalar jitter = Scalar(p.delay_jitter_ms) * rng.signed_uniform();
      Scalar ms = Scalar(p.delay_ms) + jitter;
      if (ms < kZero) ms = kZero;
      add_synapse(i, j, w, delay_ticks(ms));
    }
  }
}

void Network::wire_projection(const DnaProjection& p, Rng& rng) {
  if (p.kind == uint32_t(ProjectionKind::kGabor)) {
    wire_projection_gabor(p, rng);
    return;
  }
  if (p.kind == uint32_t(ProjectionKind::kCurvature)) {
    wire_projection_curvature(p, rng);
    return;
  }
  if (p.kind == uint32_t(ProjectionKind::kTopographic)) {
    wire_projection_topographic(p, rng);
    return;
  }

  const ModuleState& src = modules_[p.src];
  const ModuleState& dst = modules_[p.dst];
  const DnaModule& src_dna = dna_.module(p.src);

  for (uint32_t a = 0; a < src.count; ++a) {
    const uint32_t i = src.begin + a;
    for (uint32_t b = 0; b < dst.count; ++b) {
      // The coin is drawn first and the filter applied second, deliberately.
      // Skipping a source before its draws would consume fewer random numbers
      // and re-roll every projection wired after this one, so changing a
      // projection's `source` would silently change the whole rest of the
      // brain. This way the two arms of such a comparison differ only in which
      // synapses exist.
      if (!rng.chance(birth_density(p))) continue;
      if (!source_allowed(p, i)) continue;
      const uint32_t j = dst.begin + b;

      Scalar w = birth_weight(p) * (kOne + Scalar(0.3) * rng.normal());
      if (w < kZero) w = kZero;
      if (is_inhib_[i]) w = -w * Scalar(src_dna.inhib_gain);

      const Scalar jitter = Scalar(p.delay_jitter_ms) * rng.signed_uniform();
      Scalar ms = Scalar(p.delay_ms) + jitter;
      if (ms < kZero) ms = kZero;
      add_synapse(i, j, w, delay_ticks(ms));
    }
  }
}

void Network::inject(uint32_t neuron, Scalar current) {
  // Lands in the slot the next step() will drain.
  const uint32_t slot = uint32_t(tick_ % delay_slots_);
  inbox_[size_t(slot) * capacity_ + neuron] += current;
}

void Network::accumulate_policy_gradient(uint32_t module, const Scalar* pg,
                                         uint32_t units, Scalar rate) {
  if (module >= module_count_ || units == 0 || rate <= kZero || pg == nullptr) return;
  const ModuleState& ms = modules_[module];
  if (ms.count == 0) return;
  for (uint32_t u = 0; u < units; ++u) {
    const Scalar term = rate * pg[u];
    if (term == kZero) continue;
    const uint32_t lo = ms.begin + uint32_t(uint64_t(ms.count) * u / units);
    const uint32_t hi = ms.begin + uint32_t(uint64_t(ms.count) * (u + 1) / units);
    for (uint32_t j = lo; j < hi; ++j) {
      if (dead_[j]) continue;
      const uint32_t base = syn_base_[j];
      const uint32_t n = in_count_[j];
      for (uint32_t k = 0; k < n; ++k) {
        const uint32_t syn = syn_in_[base + k];
        syn_elig_[syn] += term * trace_pre_[syn_source_[syn]];
      }
    }
  }
}

void Network::step() {
  // DNA v51. Which context the creature is in, computed ONCE for the whole tick
  // from the kContext module's slice rates -- argmax by mean rate, and "none"
  // when every slice is silent.
  //
  // Read as an index and never as drive. The context module needs no projection
  // to anything, which is what makes this free where v47's tract was not:
  // `ctxbias` measured that a bias arriving off the lesson's own neurons costs
  // the exploratory pathway nothing, and an index costs it even less than that.
  //
  // `rate_fast` rather than the one-second EMA, because a context has to be
  // current when reward lands and a trial here is seconds long, not minutes.
  //
  // DNA v52 changes only WHICH population is argmaxed. The rate floor keeps its
  // meaning in both: on a kContext module a silent slice fires at exactly zero,
  // so it separates driven from mute; on the larynx it separates "the creature
  // is doing something" from silence, which is the same question asked of a
  // module that is never at rest. `ctx_present_frac` reports which it got.
  if (ctx_slots_ > 0 && ctx_module_ >= 0) {
    const ModuleState& cms = modules_[uint32_t(ctx_module_)];
    Scalar best = kZero;
    uint32_t best_slice = 0;
    bool any = false;
    if (ctx_source_ == 0) {
      for (uint32_t c = 0; c < ctx_slots_; ++c) {
        const uint32_t lo = cms.begin + slice_begin(cms.count, ctx_slots_, c);
        const uint32_t hi = cms.begin + slice_begin(cms.count, ctx_slots_, c + 1);
        if (hi <= lo) continue;
        Scalar sum = kZero;
        for (uint32_t n = lo; n < hi; ++n) sum += rate_fast_[n];
        const Scalar mean = sum / Scalar(hi - lo);
        if (mean > best) { best = mean; best_slice = c; any = true; }
      }
    } else if (ctx_source_ == 1) {
      // DNA v52. The SAME argmax over a different population: the larynx with
      // articulator groups 2 and 3 removed, treated as one ordered set. Taking
      // those two out leaves exactly two contiguous runs, and rank r maps into
      // the first while it lasts and the second afterwards.
      const uint32_t r0 = slice_begin(cms.count, kVocalGroups, 0);
      const uint32_t r0e = slice_begin(cms.count, kVocalGroups, kCtxSelfSkipA);
      const uint32_t r1 = slice_begin(cms.count, kVocalGroups, kCtxSelfSkipB + 1);
      const uint32_t r1e = slice_begin(cms.count, kVocalGroups, kVocalGroups);
      const uint32_t n0 = r0e > r0 ? r0e - r0 : 0u;
      const uint32_t n1 = r1e > r1 ? r1e - r1 : 0u;
      const uint32_t n = n0 + n1;
      for (uint32_t c = 0; c < ctx_slots_; ++c) {
        const uint32_t lo = slice_begin(n, ctx_slots_, c);
        const uint32_t hi = slice_begin(n, ctx_slots_, c + 1);
        if (hi <= lo) continue;
        Scalar sum = kZero;
        for (uint32_t r = lo; r < hi; ++r) {
          sum += rate_fast_[cms.begin + (r < n0 ? r0 + r : r1 + (r - n0))];
        }
        const Scalar mean = sum / Scalar(hi - lo);
        if (mean > best) { best = mean; best_slice = c; any = true; }
      }
    }
    // A silent context module means no context, not context zero. Defaulting to
    // slice 0 would quietly make every untagged moment a lesson in one
    // particular context, which is the bug this branch exists to avoid.
    if (ctx_source_ >= 2) {
      // DNA v53. A competitive partition of the source code, learned online
      // with no labels, and LATCHED so the context outlives the word.
      //
      // TWO SIGNALS FOR TWO JOBS, which took three attempts to get right and is
      // the whole difficulty of this mechanism.
      //
      // The FEATURE wants the fast mean: it has to follow the word's energy
      // while the word is playing. The BOUNDARY wants the slow one: it has to
      // fire once per word. Using the fast mean for both is what the first two
      // builds did, and it produced **20 to 38 competitions per trial where the
      // design is one** -- a tens-of-milliseconds average of a spiking response
      // crosses any threshold many times during a steady vowel, so every update
      // saw a fragment. Using the slow mean for both would put the boundary
      // hundreds of milliseconds after the word, inside the reward window.
      //
      // Both are compared against `target_rate_hz`, the module's homeostatic
      // setpoint: a reference that does NOT track the stimulus. The second build
      // compared the fast mean against the module's own one-second EMA, which
      // looked parameter-free and was structurally wrong -- a one-second
      // reference catches up to a 900-tick word mid-word. No new constant here
      // either way: the setpoint already exists and already means "resting".
      const ModuleState& sms = modules_[uint32_t(ctx_module_)];
      // WHICH MODULE SAYS A WORD IS PLAYING, and the answer is not the ear.
      // Auditory activity marks SOUND, not the caregiver: between words the
      // creature babbles and hears itself, so the ear is driven either way.
      // `partprobe` never met this, because the host handed it the word windows
      // -- an oracle the probe quietly kept, and the reason a mechanism that
      // priced at 1.000 could still have nowhere to start.
      //
      // The LARYNX marks it. M1d's listening reflex is shipped and measured:
      // the creature goes nearly silent while it hears something, voiced
      // fraction 0.276 -> 0.010. So "the larynx is below its setpoint" is "I am
      // listening", and the two modules each do what they are good at -- the
      // ear supplies the feature, the larynx supplies the boundary.
      const ModuleState& gms = modules_[uint32_t(ctx_gate_module_)];
      // BOTH the accumulation and the boundary run off the SLOW gate, and the
      // first build's split between them is what cost the mechanism its index.
      //
      // Accumulating on the fast larynx mean looked right -- responsive, catches
      // the word's onset -- and it chatters for exactly the reason the fast EAR
      // mean chattered: a tens-of-milliseconds average crosses any threshold
      // repeatedly. The kernel then resets and competes per fragment, so a
      // fragment holding only silence writes a prototype from silence and
      // OVERWRITES the latch. `partprobe` scored the slow-gated window at
      // **0.980** with everything else identical -- raw features, zero init, the
      // creature's own gate -- against 0.643 for this mechanism as first built,
      // and the accumulation gate is the only difference left between them.
      // EXPERIMENT ONLY. The oracle word window replaces the larynx gate and
      // nothing else -- same feature, same rule, same latch. Default false, so the
      // shipped path is the comparison below and the pinned hash does not move.
      bool gate_on;
      if (ctx_window_oracle_) {
        gate_on = ctx_window_on_;
      } else if (ctx_gate_mode_ >= 1u && ctx_gate_mode_ <= 3u && ctx_env_module_ >= 0) {
        // THE ENVELOPE-ONSET GATE. `rising` is the fast envelope mean above the slow one,
        // which is the sign of the derivative with no threshold to choose, and the latch
        // flips only after the disagreement has persisted for the fast filter's own time
        // constant -- hysteresis in TIME, which is what the smooth length and gap
        // distributions said the fix had to be.
        const ModuleState& ems = modules_[uint32_t(ctx_env_module_)];
        const bool rising = ems.mean_rate_fast > ems.mean_rate;
        // MODE 2 IS THE CONJUNCTION -- a sound is STARTING and the creature is not the one
        // making it. Each half is already built and each half alone is refused, for
        // opposite reasons. The envelope gate fires outside the word because the envelope
        // rises for ANY sound including the creature's own voice at self_gain 0.5
        // (measured: ON/word 1.21, ev/tri 2.31). The larynx gate's one virtue is being
        // SILENT WHILE LISTENING (voiced 0.276 -> 0.010), and its one failure is that an
        // instantaneous threshold on a noisy mean chatters and fragments a word into
        // episodes that commit prototypes from silence. The conjunction takes the onset
        // from the ear and the "it is not me" from the larynx, which is what each lacked.
        //
        // THE LARYNX GATES THE OPENING ONLY, AND THE FIRST VERSION GATED EVERY TICK.
        // A continuous `env_open && quiet` requires the larynx to stay below setpoint for
        // the WHOLE episode, which is a much stricter thing than "someone else started
        // talking" -- and it measured ev/tri 0.3-0.6 against a design of 1.0, i.e. most
        // trials got NO episode and the gate merged across trials. That outcome was
        // pre-registered as UNINTERPRETABLE, and it is the right call: an onset is an
        // EVENT, so the quiet condition belongs on the transition and not on the state.
        // Here the latch OPENS on rising-and-quiet and CLOSES on falling alone.
        //
        // NOT THE CONJUNCTION ALREADY REFUSED BELOW. That one required the ear ABOVE ITS
        // SETPOINT -- a LEVEL -- and was inert at +0.004 because the ear sits above
        // setpoint nearly always, so it admitted almost every episode. `rising` is a
        // DERIVATIVE: true about half the time by construction, so the conjunction is not
        // a no-op by the same argument that killed the level version.
        // THE LARYNX VETOES AT THE DECISION POINT, and two earlier shapes were too strict.
        // Requiring `rising && quiet` to hold for the persistence window -- whether as a
        // per-tick gate or as the latch's open condition -- needs fifty CONSECUTIVE ticks
        // of two noisy predicates agreeing, which measured ev/tri 0.3 against a design of
        // 1.0 and a mode-1 baseline of 2.3. The counter resets on any single
        // disagreement, so a conjunction is far rarer than either half rather than
        // somewhat rarer.
        //
        // So the persistence runs on `rising` ALONE, exactly as mode 1, and the larynx is
        // consulted only at the instant the latch would flip open: an onset the ear found,
        // rejected if the creature is the one making it. No new constant -- the veto reads
        // the same `ctx_gate_target_` the shipped gate already uses -- and mode 2 can now
        // only ever have FEWER events than mode 1, never more, which makes ev/tri bounded
        // above by 2.3 by construction.
        //
        // MEASURED AND REFUSED, 36 creatures at 3.4M (results/ctxself-env2.log). Mode 2 is
        // NOT mechanically broken -- it beats the shipped larynx gate by +12.1 +/- 5.1 Hz
        // (2.4 SE) and runs at ev/tri 1.76, not the 0.55 its short smoke claimed. It is
        // refused because it lands at 39.6 +/- 3.7 Hz against 63.5 +/- 4.4 for the arm
        // with NO gate at all (context_source 4 read straight off `rate_ema_`). Its index
        // sits 0.128 BELOW the ceiling its own occupancy allows, where that arm sits
        // 0.006 below. THE WHOLE GATE FAMILY IS BEATEN BY NOT GATING: do not build a
        // fourth shape of this conjunction.
        const bool quiet = gms.mean_rate < ctx_gate_target_;
        if (rising != ctx_env_open_) {
          if (++ctx_env_run_ >= ctx_env_persist_) {
            // Opening is vetoed while the creature is voicing; closing never is, because
            // "it went quiet" is not evidence about who was speaking.
            if (!rising || ctx_gate_mode_ != 2u || quiet) ctx_env_open_ = rising;
            ctx_env_run_ = 0u;
          }
        } else {
          ctx_env_run_ = 0u;
        }
        gate_on = ctx_env_open_;
      } else {
        gate_on = gms.mean_rate < ctx_gate_target_;
      }
      const bool slow_on = gate_on;
      // MODE 3: THE EAR SUPPLIES THE BOUNDARY, THE LARYNX SUPPLIES PER-TICK TRUST.
      //
      // This is where three failed shapes of the conjunction point, and it is a different
      // decomposition rather than a fourth attempt at the same one. `slow_on` decides WHEN
      // an episode runs; `fast_on` decides WHICH TICKS go into the prototype. They have
      // been the same value, so every mechanism that wanted "trust this tick less" had to
      // express it by ENDING the episode -- which is exactly the documented failure: "a
      // fragment holding only silence writes a prototype from silence and OVERWRITES the
      // latch."
      //
      // Splitting them dissolves the timing problem that refused the conjunction. The
      // ear's onset and the larynx's quiet are NOT simultaneous -- the listening reflex is
      // a RESPONSE to the sound, so it lags it -- which is why requiring both at one
      // instant rejected 77% of onsets and drove ev/tri to 0.55 against a design of 1.0.
      // Per-tick trust needs no coincidence at all: the episode spans the word because the
      // ear says so, and the ticks where the creature is talking over it simply do not
      // accumulate.
      //
      // Mode 3 therefore has mode 1's event rate by construction (same boundary) and mode
      // 0's selectivity about content, which is the pair of properties no single gate has
      // had. Ships OFF; modes 0, 1 and 2 are untouched and the pinned hash does not move.
      //
      // MEASURED, AND THE "BY CONSTRUCTION" CLAIM ABOVE IS WRONG. 36 creatures at 3.4M
      // (results/ctxself-env2.log): mode 3 runs at ev/tri 1.86 against mode 1's 2.61, so
      // it does NOT inherit mode 1's event rate. The reason is the commit site below --
      // `if (ctx_src_active_ && !slow_on && ctx_acc_n_ > kZero)` -- which commits on the
      // episode's CLOSE, so an episode containing no quiet ticks accumulates nothing and
      // commits nothing. Splitting the two gates does not decouple them as cleanly as the
      // comment assumed.
      //
      // The outcome is the same as mode 2's and for the same reason. Mode 3 beats the
      // shipped larynx gate by +12.4 +/- 5.1 Hz (2.4 SE) at 39.9 +/- 3.7, and loses to the
      // UNGATED source-4 arm's 63.5 +/- 4.4. Its index is 0.119 below its own occupancy
      // ceiling where the ungated arm is 0.006 below. Kept because it is built, gated and
      // free; the line is closed, so do not extend it.
      const bool fast_on =
          ctx_gate_mode_ == 3u ? (slow_on && gms.mean_rate < ctx_gate_target_) : slow_on;
      const Scalar inv = ctx_acc_n_ > kZero ? kOne / ctx_acc_n_ : kZero;

      // A CONJUNCTION WITH THE EAR WAS TRIED HERE AND IS INERT. Requiring the
      // ear above its own setpoint as well as the larynx below its own looked
      // like the right definition of "listening to something", and it changed
      // the index by +0.004 with three of six seeds bit-identical -- because the
      // ear sits above its setpoint nearly always, so the conjunction admits
      // almost every episode. Removed rather than left in: an inert condition
      // reads as if it does something. The real answer is source 4, which does
      // not need an episode at all.
      // DNA v53, SOURCE 4: NO EPISODE AT ALL, because the memory belongs in the
      // FEATURE and not in a latch. `rate_ema_` is already a per-neuron EMA over
      // roughly the last second, so at reward time it still carries a word that
      // ended 400 ticks earlier -- `partprobe` scores it at **1.000** under the
      // exact rule this kernel runs, with no gate, no accumulator and no latch.
      //
      // That also explains why fragmentation cost so much. An accumulator
      // RESETS, so a fragment holding 80% silence carries almost nothing; an EMA
      // never resets, so the same fragment still holds the preceding word. The
      // 4.27 episodes per trial stop mattering rather than having to be fixed.
      //
      // (This is not a contradiction of `ctxsrc`'s 0.541 for the ear in this
      // window. That counted spikes INSIDE the bin, which remembers nothing
      // before it. A different measurement of the same module, not a better
      // decoder of the same quantity.)
      if (context_source_is_ema()) {   // DNA v84: source 5 shares this path
        // THE CONSCIENCE, WHICH SOURCE 4 NEVER HAD. The episode path below carries
        // DeSieno's win-balance penalty, and its own comment says why: "a unit that
        // wins early becomes the running mean of what it won, and in high dimensions
        // a mean is nearer every point than any single point is, so it keeps winning
        // and the other starves ... which partprobe measured killing 78% of random
        // inits and which the conscience took to 0/16."
        //
        // Source 4 was built as "NO EPISODE AT ALL", and in skipping the episode it
        // skipped the conscience with it: its winner selection is plain nearest
        // prototype. At ctx_proto_gate 2 the same penalty is applied here; 0 and 1
        // are unchanged.
        //
        // MEASURED, and it corrects what this comment used to claim. `ctxfeat` reads
        // p(slot0) at 0.19-0.34 under gate 0, so the second cluster is NOT dead the
        // way a zero-initialised prototype suggests -- both slots are live and the
        // split simply has nothing to do with the word (separation 0.002 against a
        // feature ceiling of 0.978). Under gate 2 the a-i pair goes to 0.999 +/- 0.001
        // with the index flipping exactly when the word does, under a SHUFFLED
        // presentation order it cannot anticipate. The i-u pair goes the other way:
        // p(slot0) 1.000, a total monopoly, which is the failure a conscience exists
        // to prevent.
        //
        // THE ACCOUNT, and gate 3 is its test: the penalty is scaled by `cdscale`,
        // the mean ACHIEVED distance, which is the within-class spread and therefore
        // small. A prototype left at the ORIGIN sits at the full |x|, which is much
        // larger, because rate_ema_ is all-positive. So the conscience can KEEP two
        // live units balanced but cannot RESCUE one that died at initialisation --
        // a-i wins that race and i-u loses it. Gate 3 removes the origin instead of
        // strengthening the penalty: seed every prototype from the first sample, so
        // no unit starts stranded. Gate 4 is the seeding WITHOUT the conscience, so
        // the two can be told apart.
        const bool ctx_conscience =
            ctx_proto_gate_ == 2u || ctx_proto_gate_ == 3u || ctx_proto_gate_ == 6u ||
            ctx_proto_gate_ == 7u;
        // DNA v61, GATE 6: ART VIGILANCE. Slots start UNCOMMITTED and only committed
        // ones can win, so a word introduced late takes a FREE slot instead of having
        // to drag an old prototype -- which DNA v60 proved no learning rate can do.
        const bool ctx_vigilant =
            (ctx_proto_gate_ == 6u || ctx_proto_gate_ == 7u) && ctx_vigilance_ > kZero;
        if (ctx_vigilant && ctx_committed_ == 0u) {
          // Same degeneracy guard gate 3 needed: at tick 0 rate_ema_ is the ZERO
          // vector, and committing slot 0 to the origin is the failure being avoided.
          Scalar fnorm = kZero;
          for (uint32_t n = 0; n < sms.count; ++n) {
            const Scalar v = ctx_feat()[sms.begin + n];
            fnorm += v * v;
          }
          if (fnorm > kZero) {
            Scalar* proto = ctx_proto_;
            for (uint32_t n = 0; n < sms.count; ++n) proto[n] = ctx_feat()[sms.begin + n];
            ctx_committed_ = 1u;
          }
        }
        // Only committed slots compete. With none committed yet the index is 0 and
        // nothing is learned, which is the correct reading of "no category yet".
        const uint32_t ctx_live = ctx_vigilant
                                      ? (ctx_committed_ > 0u ? ctx_committed_ : 1u)
                                      : ctx_slots_;
        // NOT "the first sample": at tick 0 `rate_ema_` is the ZERO VECTOR, so seeding
        // there seeds from the origin -- the very thing being removed. The vacuity
        // check caught it, as gate 3 hashing identically to gate 2 and gate 4 to gate
        // 1. Wait for the first sample that is not degenerate; no constant, just not
        // the zero vector.
        if (ctx_proto_gate_ >= 3u && ctx_seeded_ == 0u) {
          Scalar fnorm = kZero;
          for (uint32_t n = 0; n < sms.count; ++n) {
            const Scalar v = ctx_feat()[sms.begin + n];
            fnorm += v * v;
          }
          if (fnorm > kZero) {
            for (uint32_t c = 0; c < ctx_slots_; ++c) {
              Scalar* proto = ctx_proto_ + size_t(c) * sms.capacity;
              for (uint32_t n = 0; n < sms.count; ++n) proto[n] = ctx_feat()[sms.begin + n];
            }
            ctx_seeded_ = 1u;
          }
        }
        Scalar total_wins = kZero;
        if (ctx_conscience)
          for (uint32_t c = 0; c < ctx_live; ++c) total_wins += ctx_wins_[c];
        const Scalar cdscale = ctx_dn_ > kZero ? ctx_dsum_ / ctx_dn_ : kZero;
        Scalar best_d = kZero, best_raw = kZero;
        uint32_t winner = 0;
        // §57 INSTRUMENT ONLY. Initialised, not left to the `c == 0` branch: that
        // branch reads `ctx57_raw_lo` before writing it, which is defined behaviour
        // only if the value exists. The pair is correct from `c == 1` onward and is
        // read only when `ctx_live >= 2`, so the initial values never reach a column.
        Scalar ctx57_raw_lo = kZero, ctx57_raw_lo2 = kZero;
        Scalar ctx57_pen_lo = kZero, ctx57_pen_hi = kZero;
        bool ctx57_pen_seen = false;
        // Probe 4: each live slot's RAW distance, kept for the responsibilities.
        Scalar soft_raw[kMaxContextSlots] = {};
        ctx_soft_live_ = false;
        // PROBE 33: mode 2 reads the listening copy (probe 34: mode 3 reads its own-voice copy);
        // every other arm reads ctx_feat() as always (the same values at the same addresses, so
        // the shipped arithmetic is unchanged).
        const bool read_copy = ctx_listen_mode_ == 2u || ctx_listen_mode_ == 3u;
        const Scalar* const read_feat = (read_copy ? ctx_listen_.data() : ctx_feat()) + sms.begin;
        for (uint32_t c = 0; c < ctx_live; ++c) {
          const Scalar* proto = ctx_proto_ + size_t(c) * sms.capacity;
          Scalar d = kZero;
          for (uint32_t n = 0; n < sms.count; ++n) {
            const Scalar e = read_feat[n] - proto[n];
            d += e * e;
          }
          const Scalar raw = d;
          soft_raw[c] = raw;
          if (ctx_conscience && total_wins > kZero) {
            // DNA v70 scales the penalty. Gain 1 is the shipped strength and multiplying
            // by exactly 1.0 is exact in IEEE 754, so the default stays bit-identical.
            const Scalar pen = (Scalar(ctx_live) * (ctx_wins_[c] / total_wins) - kOne) *
                               cdscale * ctx_conscience_gain_;
            d += pen;
            // §57 INSTRUMENT ONLY. The SPREAD of the penalty across slots, not its
            // value: a constant added to every slot cannot change an argmin, so the
            // quantity that competes with the object signal is max-min.
            if (c == 0 || pen < ctx57_pen_lo) ctx57_pen_lo = pen;
            if (c == 0 || pen > ctx57_pen_hi) ctx57_pen_hi = pen;
            ctx57_pen_seen = true;
          }
          // §57 INSTRUMENT ONLY. The two smallest RAW distances, so the host can read
          // the object signal |d_best - d_second| without the conscience folded in.
          if (c == 0 || raw < ctx57_raw_lo) {
            ctx57_raw_lo2 = ctx57_raw_lo;
            ctx57_raw_lo = raw;
          } else if (c == 1 || raw < ctx57_raw_lo2) {
            ctx57_raw_lo2 = raw;
          }
          if (c == 0 || d < best_d) { best_d = d; best_raw = raw; winner = c; }
        }
        // §57. Recorded only when there is a SECOND slot to compare against: with one
        // live slot there is no margin to measure and a zero would read as "the object
        // signal vanished" when it means "the question does not apply".
        if (ctx_live >= 2u) {
          ctx_margin_sum_ += double(ctx57_raw_lo2 - ctx57_raw_lo);
          ctx_pen_sum_ += ctx57_pen_seen ? double(ctx57_pen_hi - ctx57_pen_lo) : 0.0;
          // On the SAME ticks as the two sums above, so the printed cdscale is a
          // mean across the eighth rather than a sample at its edge.
          ctx_cd_sum_ += double(cdscale);
          ++ctx_margin_n_;
        }
        // THE VIGILANCE TEST. Carpenter & Grossberg: an input far enough from every
        // committed prototype gets a NEW unit rather than dragging an old one, so
        // learning something new never costs what is already stored. The distance is
        // the RAW one, not the conscience-adjusted one -- the penalty exists to
        // balance wins between live units and has no business deciding whether a
        // category is novel.
        //
        // AND IT MUST NOT FIRE DURING THE STARTUP TRANSIENT, which is what the first
        // build did: the SLOTS column read 2.00 at every threshold, three different
        // vigilance values gave ONE hash, and separation on the protocol that worked
        // fell 0.999 -> 0.000. Slot 0 commits at the first non-degenerate feature,
        // while rate_ema_ is still climbing from zero and the distance scale rests on
        // a handful of samples -- so every input on that ramp looks far from slot 0
        // and the second slot is spent on the ramp rather than on a word.
        //
        // The guard is the kernel's own quantity, not a new constant: the scale must
        // be estimated over at least the feature's OWN EMA window (rate_alpha_ =
        // dt_ms/1000, so 1/rate_alpha_ samples) before it can be trusted to judge
        // what is novel. Below that it is measuring the transient.
        // Probe 2: the window is the feature's own, so a separate EMA brings its rate.
        const Scalar feat_alpha = ctx_feat_ ? ctx_feat_alpha_ : rate_alpha_;
        const Scalar ctx_warm = feat_alpha > kZero ? kOne / feat_alpha : kZero;
        bool ctx_new_slot = false;
        if (ctx_vigilant && ctx_committed_ > 0u && ctx_committed_ < ctx_slots_ &&
            ctx_dn_ >= ctx_warm && best_raw > ctx_vigilance_ * cdscale) {
          Scalar* proto = ctx_proto_ + size_t(ctx_committed_) * sms.capacity;
          for (uint32_t n = 0; n < sms.count; ++n) proto[n] = ctx_feat()[sms.begin + n];
          winner = ctx_committed_;
          ++ctx_committed_;
          ctx_new_slot = true;
          // GATE 7: THE WIN COUNTS START FRESH WHEN A CATEGORY IS ADDED.
          //
          // Gate 6 measured 0.615 +/- 0.001 separation on the late protocol and it is
          // NOT the index following the word -- flip reads 0.004 against wflip 0.422,
          // so the index changes slot 0.4% as often as the word does. The arithmetic
          // is exact: 240 word-A samples before the regime change and ~150 after give
          // p(slot0|A) = 240/390 = 0.615 and p(slot0|B) = 0 if the index switches ONCE
          // and never returns. It commits a slot to "after the change", not to "word
          // B".
          //
          // The lock-in is an interaction between the two mechanisms here. At commit
          // time slot 0 already holds ~240000 wins, so DeSieno's penalty punishes it
          // hard enough that the new slot wins everything for the rest of the run --
          // balancing would take 240000 more wins than remain. The conscience
          // balances wins among the CURRENT category set, and committing a category
          // changes that set, so the counts belong to the old one.
          if (ctx_proto_gate_ == 7u)
            for (uint32_t c = 0; c < ctx_slots_; ++c) ctx_wins_[c] = kZero;
        }
        // PROBE 4 (exploration track; ROADMAP "PROBE 4 DRAFT"), `ctx_param` 2 or 3.
        // The argmax above is untouched; this computes the index's posterior over
        // the live slots from the same raw distances, p_c ∝ exp(−(raw_c − raw_min)/T)
        // with T = 2·cdscale/D_eff (an isotropic Gaussian cluster's log-likelihood
        // gap, with cdscale standing in for D·s²). D_eff is 1 at ctx_param 2 (the
        // softest end) and the module's neuron count at 3 (the sharpest). dna.cpp
        // admits it only at gate 0, so `raw` is the distance the winner was chosen
        // on and the argmax of p IS `winner`. Until a scale exists (cdscale 0) the
        // tick stays on the table. Off (ctx_param 0 or 1): never entered.
        if ((ctx_param_ == 2u || ctx_param_ == 3u) && ctx_live >= 2u && cdscale > kZero) {
          const Scalar deff = ctx_param_ == 2u ? kOne : Scalar(sms.count);
          const Scalar inv_t = deff / (Scalar(2) * cdscale);
          Scalar rmin = soft_raw[0];
          for (uint32_t c = 1; c < ctx_live; ++c)
            if (soft_raw[c] < rmin) rmin = soft_raw[c];
          Scalar z = kZero;
          for (uint32_t c = 0; c < ctx_live; ++c) {
            ctx_soft_p_[c] = Scalar(expf(float(-(soft_raw[c] - rmin) * inv_t)));
            z += ctx_soft_p_[c];
          }
          Scalar s2 = kZero;
          for (uint32_t c = 0; c < kMaxContextSlots; ++c) {
            ctx_soft_p_[c] = c < ctx_live ? ctx_soft_p_[c] / z : kZero;
            s2 += ctx_soft_p_[c] * ctx_soft_p_[c];
          }
          ctx_soft_inv_p2_ = kOne / s2;
          ctx_soft_arg_ = winner;
          ctx_soft_live_ = true;
        }
        active_ctx_ = winner;
        ctx_latched_ = true;
        // PROBE 33 (off unless set_ctx_listen_for_test): the OTHER feature's read, so the dose
        // is counted in either arm. The setter admits gate 0 only, where the read above is the
        // plain argmin of the raw distance over the live slots; this is that rule on the other
        // vector, ties to the lower slot as above. Nothing here writes what the creature reads.
        if (ctx_listen_mode_ != 0u) {
          const Scalar* const other = (read_copy ? ctx_feat() : ctx_listen_.data()) + sms.begin;
          Scalar od = kZero;
          uint32_t ow = 0;
          for (uint32_t c = 0; c < ctx_live; ++c) {
            const Scalar* proto = ctx_proto_ + size_t(c) * sms.capacity;
            Scalar d = kZero;
            for (uint32_t n = 0; n < sms.count; ++n) {
              const Scalar e = other[n] - proto[n];
              d += e * e;
            }
            if (c == 0 || d < od) { od = d; ow = c; }
          }
          ctx_listen_note_read(winner, ow);
        }
        // DNA v59. UPDATE THE PROTOTYPES WHERE THE INDEX IS READ.
        //
        // The shipped rule learns them only inside the `fast_on` block below, which
        // gates on the LARYNX being quiet -- so they are fitted at moments chosen by
        // the creature's own vocal state rather than by which word is playing. The
        // feature carries the word at 97.8% held-out (`ctxfeat`) and the index
        // extracts 1.2% of it (`credgate`); this is the suspect for that gap.
        //
        // Same online k-means as below, on the SAME vector the index was just
        // computed from, so the classifier is fitted to the distribution it is
        // actually scored on. At ctx_proto_gate 0 this branch never runs and the
        // shipped creature is bit-identical.
        if (ctx_proto_gate_ >= 1u) {
          // The conscience needs a distance SCALE, which the episode path keeps in
          // ctx_dsum_/ctx_dn_. Feed it from the winning distance here too, or the
          // penalty is in the wrong units and either does nothing or dominates.
          // The scale must stay a measure of how far a MATCHED input sits from its
          // own prototype. A commit step has distance 0 by construction and a
          // rejected input is by definition not matched, so neither belongs in it --
          // feeding either one in would drag the threshold toward the thing it is
          // supposed to detect.
          // best_raw ONLY under vigilance. Gates 0-4 must keep accumulating the
          // conscience-adjusted distance they always did, or the banked 0.999 on
          // gate 2 stops reproducing -- a silent change to a result already in the
          // record, which is worse than a wrong new one.
          if (!ctx_new_slot) {
            ctx_dsum_ += ctx_vigilant ? best_raw : best_d;
            ctx_dn_ += kOne;
          }
          ctx_wins_[winner] += kOne;
          // DNA v60. MacQueen's 1/wins is optimal for a STATIONARY distribution and
          // wrong for a creature being taught: after a long first lesson the rate is
          // about 1e-6 and a second word introduced later cannot move the prototypes
          // at all. `ctxfeat` measures that directly -- a-vs-i separates at 0.999
          // when the words alternate from the start and at EXACTLY 0.000 when the
          // second arrives halfway through, same creatures, same conscience. The
          // floor makes the prototype an EMA with time constant ctx_proto_tau_ms
          // once 1/wins falls below it. 0 is off and bit-identical.
          //
          // AND THERE IS A SECOND FLOOR UNDER THIS ONE, WHICH IS NUMERICAL. The
          // update is `proto += lr * (x - proto)`, so with |proto| of order 1 the
          // increment vanishes into float32 whenever `lr * |x - proto|` falls below
          // eps = 1.2e-7. Measured: tau 3000 (increment ~27x eps) moves the pinned
          // hash, tau 30000 (~2.8x eps) and tau 300000 (below eps) DO NOT -- they are
          // bit-identical to the floor being off, at 600k ticks, with the field
          // verified as loaded. So MacQueen's decay and float32 stagnation freeze the
          // prototypes for two INDEPENDENT reasons, and any floor must clear eps
          // relative to |proto|/|residual| before it can clear 1/wins.
          Scalar lr = kOne / ctx_wins_[winner];
          if (ctx_proto_lr_floor_ > kZero && lr < ctx_proto_lr_floor_)
            lr = ctx_proto_lr_floor_;
          Scalar* proto = ctx_proto_ + size_t(winner) * sms.capacity;
          // §57 INSTRUMENT ONLY. The step actually APPLIED and the share of
          // components that did not move at all.
          //
          // `before` is compared against the stored value AFTER the write, so this
          // measures float32 stagnation as it really happens rather than predicting
          // it from eps and an assumed residual -- which is what
          // aibaby-match-at-the-operating-point requires, since |x - proto| at this
          // operating point is exactly what is unknown. An increment that rounds to
          // zero leaves `proto[n]` bit-identical, and that is the test.
          double step2 = 0.0;
          for (uint32_t n = 0; n < sms.count; ++n) {
            const Scalar before = proto[n];
            proto[n] += lr * (ctx_feat()[sms.begin + n] - proto[n]);
            const double dstep = double(proto[n]) - double(before);
            step2 += dstep * dstep;
            if (proto[n] == before) ++ctx_uf_lost_;
            ++ctx_uf_n_;
          }
          // The SUM OF SQUARES, with the root left to the host: this file's own
          // header says the tick loop stays free of sqrtf, and an RMS step is the
          // better estimator anyway. The host reports sqrt(sum / n) and labels it
          // RMS, because sqrt(mean of squares) is not the mean of norms.
          if (winner < aibaby::kMaxContextSlots) {
            ctx_proto_step_sum_[winner] += step2;
            ++ctx_proto_step_n_[winner];
          }
        }
      }
      if (fast_on) {
        // INSTRUMENT ONLY. An OFF run that has just ended is a gap between episodes;
        // record it and start counting ON ticks. Nothing in the kernel reads either.
        if (ctx_off_run_ > 0u) {
          const double g = double(ctx_off_run_);
          ctx_gap_sum_ += g;
          ++ctx_gap_n_;
          uint32_t b = 0;
          for (double v = g; v >= 2.0 && b < 11u; v *= 0.5) ++b;
          ctx_gap_hist_[b] += 1u;
          ctx_off_run_ = 0u;
        }
        ++ctx_on_ticks_;
        for (uint32_t n = 0; n < sms.count; ++n) {
          ctx_acc_[n] += context_source_is_ema() ? ctx_feat()[sms.begin + n]
                                                 : rate_fast_[sms.begin + n];
        }
        ctx_acc_n_ += kOne;
        // The INDEX, refreshed from the running mean rather than from this
        // tick's vector: it sharpens as the word accumulates instead of
        // flickering with it, and it is available from early in the word rather
        // than only at the end.
        const Scalar in2 = kOne / ctx_acc_n_;
        Scalar best_d = kZero;
        uint32_t winner = 0;
        // The EMA sources (4, and 5 since DNA v84) already set the index from
        // the EMA above and must not have it overwritten here -- an `else`
        // binding to the loop rather than to the assignment would silently pin
        // it to slice 0. This is the third of the three sites that read the
        // distinction, which is why it is behind `context_source_is_ema()`.
        if (!context_source_is_ema()) {
          for (uint32_t c = 0; c < ctx_slots_; ++c) {
            const Scalar* proto = ctx_proto_ + size_t(c) * sms.capacity;
            Scalar d = kZero;
            for (uint32_t n = 0; n < sms.count; ++n) {
              const Scalar e = ctx_acc_[n] * in2 - proto[n];
              d += e * e;
            }
            if (c == 0 || d < best_d) { best_d = d; winner = c; }
          }
          active_ctx_ = winner;
          ctx_latched_ = true;
        }
      }

      // The episode ends on the SLOW signal, once, and that is when the
      // prototype learns. One update per word is what `partprobe` scored.
      // INSTRUMENT ONLY, every arm: |x|^2 of the first two episode means. Read-only on
      // the accumulator; nothing in the kernel reads the result.
      if (ctx_src_active_ && !slow_on && ctx_acc_n_ > kZero && ctx_ep_n_ < 2u) {
        double x2 = 0.0;
        for (uint32_t n = 0; n < sms.count; ++n) {
          const double v = double(ctx_acc_[n] * inv);
          x2 += v * v;
        }
        ctx_first_x2_[ctx_ep_n_] = x2;
      }
      // PROBE 24 (experiment-only, off unless set_ctx_kpp_for_test): the first N
      // episodes are POOLED, not committed. The prototypes stay where they are (the
      // origin) and no win is counted, which is the state before episode 1 today; the
      // episode is still counted in ctx_events_ and the length instrument, so taps that
      // follow episodes stay aligned. The N-th episode seeds every slot (ctx_kpp_seed).
      if (ctx_kpp_n_ > 0u && ctx_kpp_fired_ == 0u && ctx_src_active_ && !slow_on &&
          ctx_acc_n_ > kZero) {
        const size_t len = sms.count;
        if (ctx_kpp_pool_.size() != size_t(ctx_kpp_n_) * len) {
          ctx_kpp_pool_.assign(size_t(ctx_kpp_n_) * len, kZero);
          ctx_kpp_x2_.assign(ctx_kpp_n_, 0.0);
        }
        Scalar* row = ctx_kpp_pool_.data() + size_t(ctx_kpp_have_) * len;
        double x2 = 0.0;
        for (uint32_t n = 0; n < sms.count; ++n) {
          row[n] = ctx_acc_[n] * inv;
          x2 += double(row[n]) * double(row[n]);
        }
        ctx_kpp_x2_[ctx_kpp_have_] = x2;
        ++ctx_kpp_have_;
        {
          const double elen = double(ctx_acc_n_);
          ctx_ep_sum_ += elen;
          ++ctx_ep_n_;
          uint32_t b = 0;
          for (double v = elen; v >= 2.0 && b < 11u; v *= 0.5) ++b;
          ctx_ep_hist_[b] += 1u;
        }
        for (uint32_t n = 0; n < sms.count; ++n) ctx_acc_[n] = kZero;
        ctx_acc_n_ = kZero;
        ++ctx_events_;
        if (ctx_kpp_have_ == ctx_kpp_n_) ctx_kpp_seed(sms.count, sms.capacity);
      } else if (ctx_src_active_ && !slow_on && ctx_acc_n_ > kZero) {
        Scalar total_wins = kZero;
        for (uint32_t c = 0; c < ctx_slots_; ++c) total_wins += ctx_wins_[c];
        const Scalar dscale = ctx_dn_ > kZero ? ctx_dsum_ / ctx_dn_ : kZero;
        Scalar best_score = kZero, best_dist = kZero;
        uint32_t winner = 0;
        CtxCommitRec rec;  // PROBE 25's trace; filled only when ctx_ctrace_on_
        // The conscience. A unit that wins early becomes the running mean of
        // what it won, and in high dimensions a mean is nearer every point than
        // any single point is, so it keeps winning and the other starves --
        // DeSieno's dead unit, which `partprobe` measured killing 78% of random
        // inits and which the conscience took to 0/16. It also solves the
        // initialisation problem here for free: prototypes start at zero, so the
        // first episode is a tie that unit 0 takes, and the penalty is what
        // makes unit 1 claim the next word it is nearer to.
        for (uint32_t c = 0; c < ctx_slots_; ++c) {
          const Scalar* proto = ctx_proto_ + size_t(c) * sms.capacity;
          Scalar d = kZero;
          for (uint32_t n = 0; n < sms.count; ++n) {
            const Scalar e = ctx_acc_[n] * inv - proto[n];
            d += e * e;
          }
          Scalar score = d;
          if (total_wins > kZero && dscale > kZero) {
            // DNA v70, the same gain as the per-tick site above. BOTH sites scale, because
            // they are one mechanism with two call sites -- the per-tick index read and the
            // episode commit -- and scaling only one would let them disagree about how
            // hard a slot is penalised for over-winning.
            score += (Scalar(ctx_slots_) * (ctx_wins_[c] / total_wins) - kOne) * dscale *
                     ctx_conscience_gain_;
          }
          if (ctx_ctrace_on_ && c < 2u) {
            // INSTRUMENT ONLY (PROBE 25): the kernel's own d and the term it added.
            rec.d[c] = float(d);
            rec.pen[c] = float(score - d);
            rec.score[c] = float(score);
            double dd = 0.0, pp = 0.0, xp = 0.0;
            for (uint32_t n = 0; n < sms.count; ++n) {
              const double xv = double(ctx_acc_[n] * inv);
              const double pv = double(proto[n]);
              dd += (xv - pv) * (xv - pv);
              pp += pv * pv;
              xp += xv * pv;
            }
            rec.d_dbl[c] = dd;
            rec.p2[c] = pp;
            rec.xp[c] = xp;
          }
          if (c == 0 || score < best_score) { best_score = score; best_dist = d; winner = c; }
        }
        if (ctx_ctrace_on_) {
          double x2 = 0.0;
          for (uint32_t n = 0; n < sms.count; ++n) {
            const double xv = double(ctx_acc_[n] * inv);
            x2 += xv * xv;
          }
          rec.event = ctx_events_;
          rec.winner = winner;
          rec.dscale = double(dscale);
          rec.gain = double(ctx_conscience_gain_);
          rec.x2 = x2;
          ctx_ctrace_.push_back(rec);
        }
        ctx_wins_[winner] += kOne;
        ctx_dsum_ += best_dist;
        ctx_dn_ += kOne;
        // MacQueen: each prototype is the running mean of the words it has won,
        // so the learning rate is 1/wins and nothing is guessed.
        //
        // SOURCE 3 IS DELETED, and the reasoning is kept because it was sound.
        //
        // MacQueen's 1/wins reaches zero, and a prototype that has stopped moving
        // cannot follow a creature whose own voice is changing -- `ctxself` had
        // measured the index decaying across a session (0.697 -> 0.663) in the arm
        // that learns, which is what a frozen prototype under a drifting input
        // looks like. So source 3 capped the averaging window at the point where
        // the prototype is already accurate relative to the gap it must resolve,
        // deriving the cap rather than guessing it: error of a mean after n
        // samples is within/sqrt(n), the boundary sits at between/2, so
        // n_eff = 4 * dscale / gap.
        //
        // MEASURED AND REFUTED: it cost -0.146 of index on 8 of 9 seeds and made
        // BOTH arms decay. And the premise fell separately -- injected
        // feature-space drift to 2 SD costs the frozen rule 0.002, so drift was
        // never what the decay was. Removed 2026-09-09 rather than left inert,
        // and `context_source = 3` is now REFUSED by dna.cpp: a genome asking for
        // a deleted mechanism should not silently get a different one.
        const Scalar lr = kOne / ctx_wins_[winner];
        // PROBE 32 (off unless set_ctx_rival_for_test): Cheung's RPCCL push on the rival, at
        // the winner's own MacQueen rate, with both prototypes as they are before either
        // moves. A slot that has never won (its prototype still at birth) is not a rival.
        if (ctx_rival_on_ && ctx_slots_ == 2u && ctx_wins_[1u - winner] > kZero) {
          std::vector<Scalar> xs(sms.count);
          for (uint32_t n = 0; n < sms.count; ++n) xs[n] = ctx_acc_[n] * inv;
          const double p = ctx_rival_push(ctx_proto_ + size_t(winner) * sms.capacity,
                                          ctx_proto_ + size_t(1u - winner) * sms.capacity,
                                          xs.data(), sms.count, lr);
          ++ctx_rival_n_;
          ctx_rival_psum_ += p;
          if (p >= 1.0) ++ctx_rival_full_n_;
        }
        Scalar* proto = ctx_proto_ + size_t(winner) * sms.capacity;
        for (uint32_t n = 0; n < sms.count; ++n) {
          proto[n] += lr * (ctx_acc_[n] * inv - proto[n]);
        }
        // PROBE 26 (experiment-only; off unless set_ctx_replace_for_test). Every slot's
        // commits-since-its-last-win count runs always, as bookkeeping. Only with m > 0 does
        // a slot other than the winner that has reached m take this episode's mean as its
        // prototype, with 1 win (the mean of one episode, as at probe 24's seeding). Nothing
        // else moves: the winner, dscale, the gain, the per-tick read, the feature.
        for (uint32_t c = 0; c < ctx_slots_; ++c) {
          if (c == winner) {
            ctx_repl_run_[c] = 0;
            ++ctx_won_n_[c];  // PROBE 29, instrument only: nothing reads it
            continue;
          }
          ++ctx_repl_run_[c];
          if (ctx_repl_run_[c] > ctx_repl_runmax_[c]) ctx_repl_runmax_[c] = ctx_repl_run_[c];
          if (ctx_repl_m_ == 0u || ctx_repl_run_[c] < ctx_repl_m_) continue;
          Scalar* dead = ctx_proto_ + size_t(c) * sms.capacity;
          double placed2 = 0.0;
          for (uint32_t n = 0; n < sms.count; ++n) {
            dead[n] = ctx_acc_[n] * inv;
            placed2 += double(dead[n]) * double(dead[n]);
          }
          ctx_wins_[c] = kOne;
          ctx_repl_run_[c] = 0;
          ++ctx_repl_slot_n_[c];
          // PROBE 28. The revived slot's row and bank: what it gathered while last active,
          // frozen since (only the active row is written; sleep moves row to bank). Their
          // mass is recorded in both arms as bookkeeping, before anything moves. Only with
          // the switch on are they zeroed -- ReDo's outgoing weights to 0 (Sokar et al.
          // 2023), the part of Dohare et al. 2024's replacement that applies to a unit whose
          // mean contribution while dead is 0. No RNG is drawn.
          {
            auto ab = [](Scalar v) { return v < kZero ? -double(v) : double(v); };
            double mass = 0.0, live = 0.0;
            uint32_t nz = 0;
            for (uint32_t n = 0; n < capacity_; ++n) {
              const size_t x = size_t(n) * ctx_slots_ + c;
              const size_t y = size_t(n) * ctx_slots_ + winner;
              const double a = ab(bias_ctx_[x]) + (bias_bank_ ? ab(bias_bank_[x]) : 0.0);
              mass += a;
              if (a != 0.0) ++nz;
              live += ab(bias_ctx_[y]) + (bias_bank_ ? ab(bias_bank_[y]) : 0.0);
              if (ctx_repl_clear_) {
                bias_ctx_[x] = kZero;
                if (bias_bank_) bias_bank_[x] = kZero;
                if (meta_slow_ctx_) meta_slow_ctx_[x] = kZero;
              }
            }
            if (ctx_repl_n_ == 0u) {
              ctx_repl_first_mass_ = mass;
              ctx_repl_first_live_mass_ = live;
              ctx_repl_first_nz_ = nz;
            }
            ctx_repl_mass_ += mass;
          }
          if (ctx_repl_n_ == 0u) {
            double live2 = 0.0;
            for (uint32_t n = 0; n < sms.count; ++n) live2 += double(proto[n]) * double(proto[n]);
            ctx_repl_first_event_ = ctx_events_;
            ctx_repl_first_x2_ = placed2;
            ctx_repl_first_live_p2_ = live2;
          }
          ++ctx_repl_n_;
        }
        // PROBE 30 stage A, INSTRUMENT ONLY (off unless set_ctx_gate_record_for_test). The
        // window is the run of consecutive commits one slot won; it restarts when the winner
        // changes, so its length equals the other slot's no-win run until a gate moment
        // empties it. At length m the gate's arithmetic is recorded. Nothing reads it.
        if (ctx_gate_m_ > 0u && ctx_slots_ == 2u) {
          const uint32_t len = sms.count;
          if (winner != ctx_gate_owner_) {
            ctx_gate_owner_ = winner;
            ctx_gate_len_ = 0;
          }
          if (ctx_gate_buf_.size() != size_t(ctx_gate_m_) * len)
            ctx_gate_buf_.assign(size_t(ctx_gate_m_) * len, kZero);
          Scalar* row = ctx_gate_buf_.data() + size_t(ctx_gate_len_) * len;
          double gx2 = 0.0;
          for (uint32_t n = 0; n < len; ++n) {
            row[n] = ctx_acc_[n] * inv;
            gx2 += double(row[n]) * double(row[n]);
          }
          ++ctx_gate_len_;
          if (ctx_gate_len_ == ctx_gate_m_) {
            CtxGateRec g;
            g.event = ctx_events_;
            g.idle = 1u - winner;
            g.run = ctx_repl_run_[g.idle];
            g.x2 = gx2;
            std::vector<double> gz;  // PROBE 31: the test projections, in commit order
            g.a = ctx_gate_geary(ctx_gate_buf_.data(), ctx_gate_m_, len, &g.bound, &g.var_share,
                                 &g.iters, &g.n, &gz);
            g.open = g.a == g.a && g.a > g.bound;
            g.a_blk = ctx_gate_drift(gz, &g.a_lin, &g.r2, &g.eta2);
            ctx_gate_recs_.push_back(g);
            ctx_gate_len_ = 0;
          }
        }
        // INSTRUMENT ONLY, before the accumulator is cleared: how long this episode
        // was. Pure bookkeeping -- nothing in the kernel reads it.
        {
          const double len = double(ctx_acc_n_);
          ctx_ep_sum_ += len;
          ++ctx_ep_n_;
          uint32_t b = 0;
          for (double v = len; v >= 2.0 && b < 11u; v *= 0.5) ++b;
          ctx_ep_hist_[b] += 1u;
        }
        for (uint32_t n = 0; n < sms.count; ++n) ctx_acc_[n] = kZero;
        ctx_acc_n_ = kZero;
        active_ctx_ = winner;
        ++ctx_events_;
      }
      // INSTRUMENT ONLY: accumulate the OFF run while the gate is shut, but only once
      // an episode has happened, so the pre-first-word silence is not counted as a gap.
      if (!fast_on && ctx_ep_n_ > 0) ++ctx_off_run_;
      ctx_src_active_ = slow_on;
      // The latch is the point: once a word has been heard the creature is IN
      // that context until it hears another, so the cash-in reaches the latched
      // table rather than the shared bias. Before the first word there is no
      // context, which is not the same as context zero.
      ctx_present_ = ctx_latched_;
    } else {
      ctx_present_ = any && best > kContextRateFloor;
      if (ctx_present_) active_ctx_ = best_slice;
    }
  }
  // EXPERIMENT-ONLY PIN, applied after every source has had its say so it overrides
  // all of them. Off by default (-1) and the shipped creature never sets it, which
  // is why the pinned hash does not move.
  if (ctx_pin_ >= 0 && ctx_slots_ > 0) {
    active_ctx_ = uint32_t(ctx_pin_) < ctx_slots_ ? uint32_t(ctx_pin_) : 0u;
    // An ORACLE index is present by definition. Without this the pin names a slot that
    // neither the bias read nor the bias write will look at, because both are gated on
    // `ctx_present_` -- so the arm runs on the shared bias and silently equals its own
    // control. Set only through `pin_context_oracle`, so `pin_context`'s existing callers
    // are untouched and the shipped creature, which pins nothing, is bit-identical.
    if (ctx_pin_present_) ctx_present_ = true;
  }
  // EXPERIMENT-ONLY MATCHED EXCURSIONS, applied last so it overrides the pin too.
  // Deterministic from the tick counter (splitmix64), so no RNG stream moves and the
  // arm reproduces exactly. Off by default; the pinned hash does not move.
  if (ctx_noise_p_ > kZero && ctx_slots_ > 1) {
    if (ctx_noise_left_ > 0) {
      --ctx_noise_left_;
      active_ctx_ = 1u;
    } else {
      uint64_t h = tick_ * 0x9E3779B97F4A7C15ull;
      h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ull;
      h ^= h >> 27; h *= 0x94D049BB133111EBull; h ^= h >> 31;
      const Scalar u = Scalar(h >> 40) / Scalar(1u << 24);
      // The window gates only the START of an excursion; one already running finishes,
      // which at dwell 1 is moot and at longer dwells keeps the excursion LENGTH
      // matched rather than truncating it at the window edge.
      if (u < ctx_noise_p_ && ctx_noise_open_) {
        ctx_noise_left_ = ctx_noise_dwell_ > 0 ? ctx_noise_dwell_ - 1 : 0;
        active_ctx_ = 1u;
      }
    }
  }
  // PROBE 21, THE CRITICAL PERIOD, applied after every source, the pin and the
  // excursions, so nothing above can re-open presence before T. `ctx_present_`
  // persists to the cash-in and to sleep replay, which run between steps, so every
  // reader of it sees the gate. Prototype learning above is untouched. Off (0) by
  // default; the shipped creature never sets it, so the pinned hash does not move.
  if (ctx_onset_ > 0) {
    if (tick_ < ctx_onset_) {
      ctx_present_ = false;
      ++ctx_onset_gated_;
    } else if (ctx_present_) {
      ++ctx_onset_after_;
    }
  }
  // PROBE 44, THE SLEEPING SLOT (ROADMAP "PROBE 44 DRAFT"), applied after probe 21's gate
  // and for its reason: `ctx_present_` persists to the cash-in, so the step it pays lands on
  // the shared bias, and the bias read below takes no row. The host sets the switch before
  // each step from the brain's sleep state. Prototype learning above is untouched. Off by
  // default; the shipped creature never sets it, so the pinned hash does not move.
  if (ctx_blank_) {
    if (ctx_present_) ++ctx_blank_n_;
    ctx_present_ = false;
  }
  const uint32_t slot = uint32_t(tick_ % delay_slots_);
  Scalar* in = inbox_ + size_t(slot) * capacity_;
  Scalar* in_ap = inbox_apical_ + size_t(slot) * capacity_;
  spike_count_ = 0;

  for (uint32_t m = 0; m < module_count_; ++m) {
    ModuleState& ms = modules_[m];
    ms.spikes = 0;
    Scalar rate_sum = kZero;
    Scalar fast_sum = kZero;
    Scalar pre_sum = kZero;

    // Divisive normalisation (§3.1, DNA v12). One factor for the whole module,
    // from how active it was on the previous tick relative to its own target.
    // The one-tick lag is deliberate: reading this tick's own activity would
    // need a second pass over every neuron, and the quantity is a one-second
    // EMA, so a tick of delay is far inside its own smoothing.
    //
    // At norm_gain == 0 this is exactly 1.0 and the multiply below is the
    // identity on every finite value, which is what keeps a v11 genome
    // bit-identical under a v12 core.
    Scalar norm = kOne;
    if (norm_gain_[m] > kZero && norm_target_[m] > kZero) {
      const Scalar excess = ms.mean_rate_fast / norm_target_[m];
      const Scalar denom = kOne + norm_gain_[m] * (excess - kOne);
      norm = denom > kZero ? kOne / denom : norm_ceiling_;
      norm = clampf(norm, norm_floor_, norm_ceiling_);
    }
    ms.norm = norm;

    // DNA v21. Pooling interneurons: a subtractive common-mode term, taken
    // from another module's population mean rate. Divisive normalisation above
    // rescales the drive; this shifts it, which is the difference between
    // preserving the ratio of signal to common mode and changing it. At
    // ffi_source < 0 this is exactly zero and costs one branch.
    // DNA v26. One oscillator evaluation for the whole module: the rhythm is a
    // network property, and every neuron here rides the same one. What differs
    // between neurons is their own synaptic drive, which is exactly what makes
    // the crossing *time* on a shared ramp a readout of drive.
    Scalar osc = kZero;
    if (any_osc_) {
      const uint32_t th_ph = uint32_t(uint64_t(tick_) * osc_theta_inc_[m]);
      const Scalar th = sin_at(th_ph);
      // Nesting: gamma rides the theta cycle, at full amplitude on the theta
      // peak and none in the trough when coupling is 1.
      const Scalar env =
          kOne - osc_coupling_[m] + osc_coupling_[m] * Scalar(0.5) * (kOne + th);
      const uint32_t g_ph = uint32_t(uint64_t(tick_) * osc_gamma_inc_[m]);
      osc = osc_theta_amp_[m] * th + osc_gamma_amp_[m] * env * sin_at(g_ph);
    }

    // DNA v32. Lateral competition, one pass per competitive field.
    //
    // Local excitation against the field's own mean: a neuron sitting in a
    // locally-active stretch of the field gets a push and everything else gets
    // a pull, which is what turns a wandering population average into a bump
    // that has somewhere to sit. The local average is a one-pole run forward
    // and then backward over the field's neuron indices — O(width), symmetric,
    // and DC gain one, so subtracting the field mean leaves a term that sums
    // to about zero and cannot act as a hidden excitatory bias.
    //
    // Read off `rate_fast_`, which is the same signal the vocal decoder reads,
    // for the same reason `ffi` reads `pool_fast_`: an interneuron here is a
    // rate approximation, and this is the rate the readout cares about.
    if (any_lateral_ && lateral_gain_[m] > kZero) {
      const uint32_t fields = lateral_fields_[m];
      for (uint32_t f = 0; f < fields; ++f) {
        const uint32_t fb = ms.begin + slice_begin(ms.count, fields, f);
        const uint32_t fe = ms.begin + slice_begin(ms.count, fields, f + 1);
        if (fe <= fb) continue;
        const uint32_t width = fe - fb;

        // sigma 0: competition WITHOUT local excitation.
        //
        // The version below it amplifies whatever neighbourhood is already
        // busiest, which is positive feedback and is where the fragility comes
        // from: a bump forms from noise as readily as from input, holds against
        // being moved, and lands wherever incidental asymmetries put it. Its G2
        // effect duly reverses sign twice over 20% of one unrelated constant.
        //
        // Subtracting the field's own mean has the opposite sign of feedback —
        // busier field, more subtraction — so it cannot run away, and it still
        // produces a place code, because a uniform subtraction against a spike
        // threshold leaves only the best-driven neurons firing. That is the
        // same trick `ffi` already uses; what is new is doing it per readout
        // group rather than per module, so each group competes with itself.
        //
        // The point of the difference is where the winner comes from. Here it
        // is whichever neurons the AFFERENTS drive hardest, so reward — which
        // changes afferent weights — has something to push.
        if (!(lateral_sigma_[m] > kZero)) {
          Scalar sum = kZero;
          for (uint32_t i = fb; i < fe; ++i) sum += rate_fast_[i];
          const Scalar suppress = lateral_gain_[m] * (sum / Scalar(width));
          for (uint32_t i = fb; i < fe; ++i) lateral_[i] = -suppress;
          continue;
        }

        // Read off the smoothed synaptic DRIVE, not off firing rate. The first
        // formulation used `rate_fast_` and was fragile in a specific, measured
        // way: its G2 effect reversed sign twice across 20% of one unrelated
        // scaling constant, because a term computed from a neuron's own output
        // is positive feedback — the winner is whoever got busy first, a bump
        // forms from noise as readily as from input, and once formed it resists
        // being moved. Reward changes afferent WEIGHTS, so a competition that
        // reads afferent drive is one reward can steer, and one with no loop in
        // it to destabilise.
        const Scalar span = lateral_sigma_[m] * Scalar(width);
        const Scalar a = span > kOne ? clampf(kOne / span, Scalar(1e-3), kOne) : kOne;
        Scalar acc = rate_fast_[fb];
        for (uint32_t i = fb; i < fe; ++i) {
          acc += a * (rate_fast_[i] - acc);
          lateral_[i] = acc;
        }
        acc = rate_fast_[fe - 1];
        Scalar sum = kZero;
        for (uint32_t i = fe; i-- > fb;) {
          acc += a * (lateral_[i] - acc);
          lateral_[i] = acc;
          sum += acc;
        }
        // Relative to the field's own mean, not an absolute rate difference.
        // The first version subtracted hertz from hertz and was unstable at
        // every gain tried, including the smallest: the term scales with the
        // rate it is derived from, so a field that starts firing harder
        // produces a bigger push to fire harder still. Vocal free-ran at 66 Hz
        // against 4.4 and the duty cycle pinned at 1.00.
        //
        // As a fraction of the mean it is a contrast — bounded by construction,
        // scale-free, and it says the thing the mechanism is actually about:
        // "this neighbourhood is busier than its field", not "by this many
        // hertz". Divisive normalisation upstairs already works in exactly
        // these units for the same reason.
        // Contrast rather than a difference of absolutes, for the reason the
        // very first version failed: a term that scales with the quantity it is
        // derived from amplifies itself. The scale here is the field's own mean
        // drive, and the guard keeps a silent field from dividing by nothing.
        const Scalar field_mean = sum / Scalar(width);
        const Scalar scale = field_mean > Scalar(1e-4) ? field_mean : Scalar(1e-4);
        const Scalar inv = kOne / scale;
        for (uint32_t i = fb; i < fe; ++i) {
          const Scalar contrast = clampf((lateral_[i] - field_mean) * inv,
                                         Scalar(-1), kOne);
          lateral_[i] = lateral_gain_[m] * contrast;
        }
      }
    }

    // DNA v57. The half-center: two sub-populations, each inhibited in proportion
    // to how much BUSIER the other one is. Matsuoka's mutual inhibition, in the
    // bounded-contrast units v32 had to learn the hard way -- the difference of the
    // half-means over the module's own mean, clamped, so the term cannot amplify
    // itself the way a hertz-minus-hertz version did.
    //
    // Read off rate_fast_ rather than afferent drive, and deliberately: this is
    // the one place where a term computed from the neurons' own OUTPUT is what is
    // wanted. An oscillator needs the loop. v32 avoided output-derived terms
    // because a bump forming from its own noise is positive feedback; here the
    // sign is opposite across the two halves, so the loop is competitive rather
    // than self-amplifying, and that competition is the mechanism.
    if (hc_gain_[m] > kZero && ms.count >= 2) {
      // WITHIN ONE READOUT GROUP. See the DnaVocal comment: splitting the whole
      // module put voicing and F1 in one half and amplitude in the other, so the
      // competition throttled a gate instead of moving a formant.
      const uint32_t gsel = hc_group_[m] < kVocalGroups ? hc_group_[m] : 2u;
      const uint32_t gb = slice_begin(ms.count, kVocalGroups, gsel);
      const uint32_t ge = slice_begin(ms.count, kVocalGroups, gsel + 1);
      hc_begin_[m] = ms.begin + gb;
      hc_end_[m] = ms.begin + ge;
      const uint32_t gn = ge > gb ? ge - gb : 0;
      if (gn < 2) { hc_lo_[m] = kZero; hc_hi_[m] = kZero; continue; }
      const uint32_t mid = gn / 2;
      Scalar sum_lo = kZero, sum_hi = kZero;
      for (uint32_t k = 0; k < mid; ++k) sum_lo += rate_fast_[hc_begin_[m] + k];
      for (uint32_t k = mid; k < gn; ++k) sum_hi += rate_fast_[hc_begin_[m] + k];
      const Scalar m_lo = sum_lo / Scalar(mid);
      const Scalar m_hi = sum_hi / Scalar(gn - mid);
      // DNA v75. THE NORMALISER WAS THE WITHIN-POPULATION COUPLING, and that is the
      // condition the half-centre has been failing. Derived, not swept -- no run was spent
      // finding it, and `hcdrive` had already closed the whole (gain, drive) plane, which
      // is the wrong search space for a defect in a DERIVATIVE.
      //
      // Baruzzi, Lodi, Storace & Shilnikov (2020, Phys Rev E 102:032406): the classic
      // half-centre is recovered when WITHIN-population coupling is zero and
      // BETWEEN-population coupling is nonzero. v57 divided each half's inhibition by the
      // PAIR's own mean, (m_lo + m_hi)/2, so with D = m_hi - m_lo and S = m_lo + m_hi:
      //
      //     hc_lo = g*(1 + D/S)        hc_hi = g*(1 - D/S)
      //
      // d(hc_lo)/d(m_lo) = -2g*m_hi/S^2 and d(hc_lo)/d(m_hi) = +2g*m_lo/S^2. At balance
      // those are EQUAL IN MAGNITUDE: the within-population coupling is as strong as the
      // between-population coupling, and Baruzzi's condition is violated -- not by the v32
      // bump kernel, which ships at `lateral_gain = 0` and is innocent, but by this
      // division.
      //
      // AND IT UNDOES THE SELF-LIMITING ARGUMENT THIS FILE MAKES THREE TIMES. "Suppress a
      // half and its mean falls, so the inhibition it exerts falls too" is true of the
      // ABSOLUTE term and false once it is divided by the pair's own mean, because that
      // converts "inhibited by the other half's RATE" into "inhibited by the other half's
      // SHARE". The -g*D/S on the quiet half and +g*D/S on the busy one is winner
      // amplification: the differential structure v57a and v57b were each rewritten to
      // remove, surviving in the normaliser. The comment above about the sign being
      // opposite across halves describes the same term and draws the opposite conclusion.
      //
      // THE FIX INTRODUCES NO CONSTANT. Divide by the module's homeostatic setpoint, which
      // depends on neither half, so d(hc_lo)/d(m_lo) = 0 exactly and d(hc_lo)/d(m_hi) =
      // g/T. Still dimensionless and still scale-free, so the v32 hertz-minus-hertz
      // runaway cannot return, and `norm_gain_`'s divisive normalisation already takes this
      // very ratio at `ms.mean_rate_fast / norm_target_[m]`. At steady state the homeostat
      // holds mean ~ T, so the OPERATING POINT barely moves and what changes is the
      // derivative structure -- which is the whole content of Baruzzi's condition.
      const Scalar mean = (m_lo + m_hi) * Scalar(0.5);
      // DNA v76. THE NORMALISER IS THE PAIR'S OWN MEAN AGAIN, and v75's constant one is
      // retired rather than re-tuned, because what refused it is arithmetic. Dividing by
      // `target_rate_hz` does set within-population coupling to 0, but it also ties the
      // TONIC level and the CLAMP's headroom to the rate the module happens to run at:
      //
      //     v57   tonic = g        between = g/(2m)      within = -g/(2m)
      //     v75   tonic = g*m/T    between = g/T         within = 0
      //
      // Equal tonic needs g' = g*T/m, equal between-coupling needs g' = g*T/(2m), and
      // those differ by exactly 2x -- so the two kernels are not a one-parameter family
      // and the "matched-coupling" arms that halved the gain halved the tonic with it.
      // Here m is 3.7-4.6 Hz against T = 5.0, so nothing cancels, and above 10 Hz
      // m_hi/T passes the clamp at 2 and flattens the between-coupling in exactly the
      // fast arms the period is measured on. m_hi/mean cannot exceed 2 by construction.
      const Scalar scale = mean > Scalar(1e-4) ? mean : Scalar(1e-4);
      const Scalar inv = kOne / scale;
      // ZERO-MEAN BY CONSTRUCTION, and v1 of this was not, which voided a whole run.
      //
      // v1 clamped BOTH offsets to [0,1] and SUBTRACTED both, so at any instant one
      // was zero and the other positive: only the LOSING half was suppressed and the
      // winner was untouched. Two things followed, and the second is fatal. The term
      // was net inhibitory, so the module bled drive until `group_activity_[1]` fell
      // under `voicing_threshold` and the voice went silent -- duty 0.00 in every arm
      // with the gain on. And crushing the loser INCREASES (m_hi - m_lo), which
      // increases the suppression, which crushes it further: positive feedback on the
      // difference, running away to full separation. The clamp bounded the term's
      // MAGNITUDE and left its SIGN STRUCTURE self-amplifying, which is the v32
      // failure mode above wearing a different hat.
      //
      // The fix: one signed difference, subtracted from the low half and ADDED to the
      // high half, so the two offsets sum to exactly zero. Total drive is preserved
      // and the competition is pure REDISTRIBUTION -- which is what mutual inhibition
      // between two balanced populations actually does.
      // THE MATSUOKA FORM, arrived at after two wrong ones. Each half is inhibited
      // by the OTHER half's ACTIVITY -- both terms non-negative, both SUBTRACTED,
      // never added.
      //
      // v57a used the DIFFERENCE with a one-sided clamp, so only the loser was
      // suppressed: positive feedback on the gap, and the module bled drive until
      // the voice went silent. v57b made it zero-mean by handing +d to the winner,
      // which is positive feedback on the WINNER: vocal ran to 125 Hz against a
      // baseline of 4.9. Both are v32's documented runaway ("66 Hz against 4.4,
      // duty pinned at 1.00") in new clothes.
      //
      // Inhibiting each half by the other's activity is SELF-LIMITING: suppress a
      // half and its mean falls, so the inhibition it exerts falls too, and the pair
      // settles at a fixed point instead of diverging. The differential part still
      // gives winner-take-all -- which is what adaptation is then there to break.
      //
      // Normalised by the group's own mean so the term is scale-free, for the reason
      // the v32 comment above gives: a term in absolute hertz scales with the rate it
      // derives from and amplifies itself.
      // DNA v76: `k` weights the DIFFERENCE and leaves the tonic at g. Since
      // m_hi/mean = 1 + D/S, this is g*(1 + k*D/S) -- between +k*g/(2m), within
      // -k*g/(2m), equal and opposite at every k. Larger k suppresses the loser harder
      // and the winner less, so the winner holds longer: the period lever, which is the
      // amplitude lever through the 800 ms pole.
      //
      // BIT-IDENTICAL AT k == 1. (kOne - k) is exactly 0 and k * x is exactly x, so the
      // archived v57 arms must re-print to every decimal and the run carries its own
      // specificity check. The clamp still caps the asymmetry at "loser 2g, winner 0"
      // and never injects drive, so v57b's runaway cannot return at any k; the two
      // offsets sum to exactly 2g whether clipped or not, because they are symmetric
      // about 1 and the bounds are too.
      const Scalar kw = hc_within_[m];
      const Scalar kbase = kOne - kw;
      hc_lo_[m] = hc_gain_[m] * clampf(kbase + kw * (m_hi * inv), kZero, Scalar(2));
      hc_hi_[m] = hc_gain_[m] * clampf(kbase + kw * (m_lo * inv), kZero, Scalar(2));
      // INSTRUMENT ONLY: the raw half-means, so the phase is readable even when both
      // inhibition terms saturate at the clamp. Nothing in the kernel reads them.
      hc_mlo_[m] = m_lo;
      hc_mhi_[m] = m_hi;
    }

    Scalar ffi = kZero;
    if (dna_.module(m).ffi_source >= 0) {
      const uint32_t src = uint32_t(dna_.module(m).ffi_source);
      if (src < module_count_) {
        ffi = Scalar(dna_.module(m).ffi_gain) * pool_fast_[src];
      }
    }

    // DNA v44. The post-stimulus rebound: positive drive while the source is
    // FALLING. slow minus fast, rectified — see the note on DnaModule.
    Scalar rebound = kZero;
    if (dna_.module(m).rebound_source >= 0 && dna_.module(m).rebound_gain != kZero) {
      const uint32_t src = uint32_t(dna_.module(m).rebound_source);
      if (src < module_count_) {
        const Scalar drop = modules_[src].mean_rate - pool_fast_[src];
        const Scalar raw = drop > kZero ? drop : kZero;
        // DNA v45. Track and subtract the term's own slow mean, so a rectified
        // difference stops contributing a tonic lift and only the offset shows.
        // tau 0 leaves v44's behaviour byte for byte.
        const Scalar tau = Scalar(dna_.module(m).rebound_mean_tau_ms);
        Scalar use = raw;
        if (tau > kZero) {
          const Scalar a = Scalar(dna_.header().sim.dt_ms) / tau;
          rebound_mean_[m] += a * (raw - rebound_mean_[m]);
          use = raw - rebound_mean_[m];
        }
        rebound = Scalar(dna_.module(m).rebound_gain) * use;
      }
    }
    // DNA v82. Record it, read nothing. Placed after the branch so a module with the loop
    // switched off records the kZero it actually applied rather than a stale value.
    rebound_last_[m] = rebound;

    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      // A tombstoned slot has no synapses in either direction, so it could
      // only spike into nothing — but it would still burn noise, accumulate a
      // rate, and drag the module mean down. Skipped outright.
      if (dead_[i]) {
        in[i] = kZero;
        if (any_apical_) in_ap[i] = kZero;
        continue;
      }

      // DNA v25. The apical tuft, integrated before the soma is. Its own leak,
      // its own threshold, and — the point of the whole thing — no path from
      // here to a spike. Crossing the threshold starts a plateau and resets the
      // compartment, which is what makes the plateau an event rather than a
      // level: a tuft held above threshold produces one plateau, not a plateau
      // every tick for as long as the input lasts.
      //
      // Two things v25 deliberately does NOT change, both worth knowing before
      // reading any apical result. Synaptic scaling sums a neuron's incoming
      // weights without regard to compartment, so an apical tract counts
      // against the same setpoint as a basal one — real cortex homeostats the
      // two pools separately, and this creature does not. And STDP still
      // accumulates eligibility on an apical synapse exactly as on any other:
      // v25 changes where input is *integrated*, and nothing about how it is
      // learned. Both are conservative choices, and both mean a genome that
      // moves a tract to the tuft changes one thing rather than three.
      Scalar apical_mult = kOne;
      if (any_apical_) {
        const Scalar th = apical_thresh_[m];
        if (th > kZero) {
          // DNA v40. The interneuron's prediction is subtracted HERE rather
          // than from the somatic drive below, which is the whole difference
          // between gain control and a cancelled prediction: what the tuft then
          // integrates is top-down input minus what the lateral pool expected
          // of it.
          const Scalar predicted = ffi_apical_[m] ? ffi * ffi_w_[i] : kZero;
          v_apical_[i] += apical_leak_[m] * (kZero - v_apical_[i]) + in_ap[i] - predicted;
          // And the weight moves to make that residual zero. Clamped at zero
          // from below: a pooling weight that went negative would stop being
          // inhibitory and the loop would run away instead of settling.
          if (ffi_learn_[m] > kZero) {
            ffi_w_[i] += ffi_learn_[m] * v_apical_[i] * ffi;
            if (ffi_w_[i] < kZero) ffi_w_[i] = kZero;
          }
          if (tick_ >= plateau_until_[i] && v_apical_[i] >= th) {
            plateau_until_[i] = uint32_t(tick_) + apical_ticks_[m];
            v_apical_[i] = kZero;
          }
          if (tick_ < plateau_until_[i]) apical_mult = kOne + apical_gain_[m];
        }
        in_ap[i] = kZero;  // drained like the somatic slot, and for the same reason
      }

      // Decay the STDP traces before this tick's spikes are added to them, so
      // no spike is ever counted as having preceded itself.
      trace_pre_[i] *= pre_decay_;
      trace_post_[i] *= post_decay_;
      // DNA v17's centring term. Accumulated here rather than in a pass of its
      // own because `accumulate_eligibility` runs immediately after this loop
      // and reads the traces before bumping them, so this is exactly the value
      // the rule will see — not a lagged approximation of it.
      pre_sum += trace_pre_[i];

      // Exploration scales the *variance* and hands back what it removes as
      // steady drive (DnaExploration::drive_compensation), so closing it makes
      // the module predictable rather than mute. At explore_mult_ == 1 the
      // second term is exactly zero and this is the original expression.
      const Scalar xi = rng_->signed_uniform();
      // THE DRAW HAPPENS REGARDLESS, and only its effect is removed. Skipping
      // the draw would shift every subsequent random number and make a blocked
      // run a different creature for a reason that has nothing to do with
      // exploration -- see the note on appended modules re-rolling the noise.
      const Scalar xi_eff =
          (explore_block_ && i >= eb_lo_ && i < eb_hi_) ? kZero : xi;
      // Normalisation divides the synaptic drive only. Noise is this creature's
      // motor source as much as its jitter (see DnaExploration), and bias is
      // node perturbation's learned excitability — dividing either by how busy
      // the module is would make it quieter rather than more selective.
      // `ffi` is subtracted from the synaptic drive only, alongside `norm`, and
      // for the same reason: it models inhibition arriving on the same
      // dendrites as the excitation it is cancelling, not a change to the
      // neuron's noise source or its learned excitability.
      //
      // DNA v25's plateau multiplies the synaptic term and nothing else, for
      // the same reason `ffi` is subtracted from it and nothing else: it is a
      // dendritic event, and what a dendrite can change is how strongly the
      // synapses on it are heard. Amplifying the noise would make an apical
      // plateau a source of spikes in a silent module, which is the one thing a
      // segregated compartment must never be.
      //
      // v26's oscillation is added outside the apical multiply and outside the
      // normalisation, alongside noise and bias. It is not synaptic drive — it
      // is the module's own rhythm arriving at every neuron equally, so
      // dividing it by how busy the module is, or amplifying it with a plateau,
      // would both be describing it as something it is not.
      // v32's lateral term joins noise, bias and the oscillation rather than
      // the synaptic sum, and for the same reason each of those does. Dividing
      // it by `norm` would double-count: divisive normalisation scales drive by
      // how busy the module is, and this term is *derived* from how busy the
      // neighbourhood is. Multiplying it by `apical_mult` would be worse — a
      // plateau changes how loudly the synapses on that tuft are heard, and a
      // lateral interneuron is not on the tuft.
      const Scalar lateral = any_lateral_ ? lateral_[i] : kZero;
      // The bias oracle (experiment only). It joins noise, bias, the
      // oscillation and the lateral term rather than the synaptic sum, for the
      // reason all of those do: it is not synaptic drive. It is what an
      // upstream structure would deliver to this neuron's excitability, and
      // that is the whole point of handing it over directly.
      const Scalar bias_oracle = bias_oracle_n_ ? bias_oracle_at(i) : kZero;
      // DNA v51. The context's own excitability, ADDED to the shared bias
      // rather than replacing it: the shared term is what G2 learned and what
      // the creature does when it is in no particular context, and the table is
      // the part that depends on which context it is in.
      // The live table PLUS whatever has been banked out of it. The bank is zero
      // on the shipped creature, so this is the same arithmetic it always was.
      // DNA v54 mode 1 delivers `gain[context][group] * ramp(i)` -- 18 parameters
      // rather than 252 -- and mode 0 delivers the per-neuron table plus whatever
      // has been banked out of it. One lookup and one multiply either way.
      Scalar ctx_bias = kZero;
      if (ctx_slots_ > 0 && ctx_present_) {
        // PROBE 47's gains arm delivers as mode 1 does; its rows are never written.
        if (ctx_param_ == 1u || ctx_rs_gains_) {
          const uint32_t g = ctx_group_ ? ctx_group_[i] : kVocalGroups;
          if (g < kVocalGroups && gain_ctx_) {
            ctx_bias = gain_ctx_[size_t(active_ctx_) * kVocalGroups + g] * ctx_ramp_[i];
          }
        } else if (ctx_soft_live_ && active_ctx_ == ctx_soft_arg_) {
          // Probe 4: every row, weighted by its responsibility.
          const size_t row = size_t(i) * ctx_slots_;
          for (uint32_t c = 0; c < ctx_slots_; ++c)
            ctx_bias += ctx_soft_p_[c] *
                        (bias_ctx_[row + c] + (bias_bank_ ? bias_bank_[row + c] : kZero));
        } else {
          ctx_bias = bias_ctx_[size_t(i) * ctx_slots_ + active_ctx_] +
                     (bias_bank_ ? bias_bank_[size_t(i) * ctx_slots_ + active_ctx_] : kZero);
        }
      }
      // DNA v40: an interneuron that landed on the tuft is not also subtracted
      // here. It is one population of cells, and it inhibits one compartment.
      const Scalar ffi_soma = ffi_apical_[m] ? kZero : ffi;
      const Scalar drive = (in[i] * norm - ffi_soma * ffi_w_[i]) * apical_mult +
                           noise_amp_[i] * (explore_mult_[m] * xi_eff +
                                            drive_comp_ * (kOne - explore_mult_[m])) +
                           bias_[i] + ctx_bias + osc + lateral + rebound + bias_oracle;

      // DNA v56. The adaptation current: a spike-triggered hyperpolarising term
      // with its own time constant, which is the one kind of state this neuron
      // model has never had. Subtracted from drive and decaying toward zero, so
      // sustained firing fatigues the cell and lets a mutually-inhibiting partner
      // take over -- the missing half of a half-center oscillator.
      //
      // At adapt_jump_ == 0 this block does not execute and `adapt_` stays zero,
      // so the shipped creature is bit-identical.
      Scalar drive_a = drive;
      // DNA v57c. When a half-center is running, the fatigue belongs to the COMPETING
      // populations and nowhere else. Module-wide adaptation was the blocker: raising
      // `adapt_jump` enough to release a settled winner inside group 2 also hit the
      // voicing gate (group 1) and amplitude (group 8) and muted the voice, which is
      // why the winner never broke. Scoping it to the competition lets the jump go as
      // high as the release needs without touching the gate.
      //
      // `halfcenter_gain` ships at 0, so this branch never changes the shipped
      // creature and never touches an hc-off experiment such as `adaptclock`.
      const bool adapt_here =
          adapt_jump_[m] > kZero &&
          (hc_gain_[m] <= kZero || (i >= hc_begin_[m] && i < hc_end_[m]));
      if (adapt_here) {
        adapt_[i] -= adapt_decay_[m] * adapt_[i];
        drive_a = drive - adapt_[i];
      }
      // DNA v57: whichever half this neuron sits in, suppressed by how much
      // busier the other half is. At hc_gain_ == 0 both offsets are zero.
      if (hc_gain_[m] > kZero && i >= hc_begin_[m] && i < hc_end_[m]) {
        const uint32_t hn = hc_end_[m] - hc_begin_[m];
        drive_a -= (i - hc_begin_[m]) < hn / 2 ? hc_lo_[m] : hc_hi_[m];
        // DNA v57d: Matsuoka's tonic input S, which the fatigue is competing against.
        drive_a += hc_drive_[m];
      }

      // Node perturbation: remember what this neuron was actually given, so
      // that a reward arriving a second from now can credit it. Decays on the
      // reward's own timescale, not the membrane's.
      perturb_[i] = perturb_[i] * perturb_decay_ + xi_eff;
      // PROBE 5 (ctx_param 4 | 5; ROADMAP "PROBE 5 DRAFT"). The same recursion,
      // split by the row this tick's drive expressed: the table's row when an index
      // is present (the drive above reads exactly that row at 4 and 5), slot
      // ctx_slots_ when none is. The slots sum to perturb_[i] up to rounding.
      // Motor modules only -- no other neuron is ever cashed in.
      if (ctx_trace_ && perturb_scale_[m] > kZero) {
        const uint32_t ns = ctx_slots_ + 1;
        Scalar* t = ctx_trace_ + size_t(i) * ns;
        for (uint32_t c = 0; c < ns; ++c) t[c] *= perturb_decay_;
        t[ctx_present_ ? active_ctx_ : ctx_slots_] += xi_eff;
      }
      in[i] = kZero;  // drain as we go; this slot is reused delay_slots_ ticks from now

      bool spiked = false;
      if (tick_ < refrac_until_[i]) {
        v_[i] = v_rest_[i];
      } else {
        v_[i] += leak_alpha_[i] * (v_rest_[i] - v_[i]) + drive_a;
        if (v_[i] >= threshold_[i]) {
          v_[i] = v_rest_[i];
          // DNA v56: this spike's contribution to its own fatigue.
          if (adapt_here) adapt_[i] += adapt_jump_[m];
          // DNA v37. Is this spike part of a burst, and does the tuft get a
          // say in whether the next one is?
          //
          // The ISI test uses last_spike_ before it is advanced below. A
          // neuron that has never fired carries last_spike_ 0, so within
          // burst_ms of tick 0 its very first spike scores as a burst spike —
          // one spike per neuron, in the first few milliseconds of a life,
          // against a trace every experiment settles for over a second before
          // reading. Worth knowing about; not worth an array to fix.
          if (burst_ticks_[m]) {
            const bool bursty = uint32_t(tick_) - last_spike_[i] <= burst_ticks_[m];
            burst_rate_[i] += rate_fast_alpha_ * ((bursty ? spike_rate_unit_ : kZero) -
                                                  burst_rate_[i]);
            // Larkum's BAC firing: a dendritic plateau turns a single spike
            // into a doublet. Expressed as a shorter refractory period, which
            // is the same statement about the soma and costs no second spike
            // source — a compartment must never be able to *create* activity
            // in a silent module, which is the invariant DNA v25 states.
            uint32_t refrac = refrac_ticks_[i];
            if (any_apical_ && burst_refrac_[m] < kOne && tick_ < plateau_until_[i]) {
              refrac = uint32_t(Scalar(refrac) * burst_refrac_[m] + Scalar(0.5));
              if (refrac == 0) refrac = 1;
            }
            refrac_until_[i] = uint32_t(tick_) + refrac;
          } else {
            refrac_until_[i] = uint32_t(tick_) + refrac_ticks_[i];
          }
          // DNA v36. The delivery loop runs after this one and needs the
          // interval since the *previous* release, so the value being
          // overwritten here is saved before it is lost.
          if (any_stp_) prev_spike_[i] = last_spike_[i];
          last_spike_[i] = uint32_t(tick_);
          spike_list_[spike_count_++] = i;
          ++ms.spikes;
          spiked = true;
        }
      }

      // DNA v37. A neuron that did not spike this tick still lets its burst
      // rate decay, and every neuron's baseline follows its own burst rate on
      // the genome's slow constant. Decaying only on spikes would make the
      // trace a per-spike average rather than a rate, and a silent neuron
      // would keep the burst rate it had when it stopped.
      if (burst_ticks_[m]) {
        if (!spiked) burst_rate_[i] += rate_fast_alpha_ * (kZero - burst_rate_[i]);
        burst_base_[i] += burst_base_alpha_ * (burst_rate_[i] - burst_base_[i]);
      }

      const Scalar inst = spiked ? spike_rate_unit_ : kZero;
      // AGMP's slow astrocytic accumulator, a[t] = lambda*a[t-1] + phi[t], in DOUBLE.
      // The leaky-accumulator form is the paper's, and it is also the one that
      // survives these time constants: the normalised EMA form stalls in float32
      // under eps 1.2e-7, which is the wall that refused DNA v60. Experiment-only,
      // so act_slow_ is empty on the shipped path and this costs a null check.
      if (!act_slow_.empty())
        act_slow_[i] = act_gate_lambda_ * act_slow_[i] + double(inst);
      rate_ema_[i] += rate_alpha_ * (inst - rate_ema_[i]);
      if (ctx_feat_) ctx_feat_[i] += ctx_feat_alpha_ * (inst - ctx_feat_[i]);  // probe 2
      // PROBE 33: the listening copy runs rate_ema_'s own arithmetic, on quiet ticks only.
      // PROBE 34: mode 3's copy runs it on self-heard ticks only, the complement.
      if (ctx_listen_mode_ != 0u && (ctx_listen_mode_ == 3u ? ctx_self_heard_ : !ctx_self_heard_))
        ctx_listen_[i] += rate_alpha_ * (inst - ctx_listen_[i]);
      rate_fast_[i] += rate_fast_alpha_ * (inst - rate_fast_[i]);
      rate_sum += rate_ema_[i];
      fast_sum += rate_fast_[i];
    }

    ms.mean_rate = ms.live() ? rate_sum / Scalar(ms.live()) : kZero;
    // The normalisation pool, on the motor readout's timescale rather than
    // homeostasis's. Cortical normalisation acts within tens of milliseconds;
    // pooled over a second it would be a second rate regulator, and intrinsic
    // plasticity is already that — it holds the slow mean *at* the target, so a
    // slow pool would find nothing to divide by and the mechanism would be
    // inert exactly where it is supposed to bite.
    ms.mean_rate_fast = ms.live() ? fast_sum / Scalar(ms.live()) : kZero;
    pre_trace_mean_[m] = ms.live() ? pre_sum / Scalar(ms.live()) : kZero;
    // This tick's spiking, in Hz, smoothed on the interneuron's own short
    // constant. `ms.spikes` is final by here, so the pool sees the volley that
    // is about to be pooled rather than a second-old average of it.
    {
      const Scalar per_neuron = ms.live() ? Scalar(ms.spikes) / Scalar(ms.live()) : kZero;
      const Scalar hz = per_neuron * (Scalar(1000.0) / Scalar(dna_.header().sim.dt_ms));
      pool_fast_[m] += pool_alpha_ * (hz - pool_fast_[m]);
    }
  }

  accumulate_eligibility();

  // Deliver into future slots. Every delay is >= 1 tick, so nothing lands in
  // the slot we just drained.
  for (uint32_t s = 0; s < spike_count_; ++s) {
    const uint32_t i = spike_list_[s];
    const uint32_t base = syn_base_[i];
    const uint32_t n = syn_count_[i];
    // DNA v36. Everything a dynamic synapse needs that is a property of the
    // *source* rather than of the synapse: which parameter sets its targets
    // use, and how long it has been since this neuron last released. The gap
    // is shared by every synapse below, which is why it is computed once.
    const int8_t* stp_row = any_stp_ ? stp_id_[module_of_[i]] : nullptr;
    uint32_t gap_lo = 0, gap_hi = 0;
    bool gap_spanned = false;
    if (any_stp_) {
      const uint32_t gap = uint32_t(tick_) - prev_spike_[i];
      gap_spanned = gap < kStpCoarse * kStpCoarseSteps;
      gap_lo = gap % kStpCoarse;
      gap_hi = (gap / kStpCoarse) % kStpCoarseSteps;
    }
    for (uint32_t k = 0; k < n; ++k) {
      const uint32_t syn = base + k;
      const uint32_t target_slot = uint32_t((tick_ + syn_delay_[syn]) % delay_slots_);
      // DNA v25. Which compartment this synapse terminates on. The `any_apical_`
      // test short-circuits the pair lookup on a genome with no apical tract,
      // which is what keeps the hottest loop in the kernel at its old cost.
      Scalar* ring = inbox_;
      if (any_apical_ &&
          apical_pair_[module_of_[i]][module_of_[syn_target_[syn]]]) {
        ring = inbox_apical_;
      }
      Scalar amount = syn_weight_[syn];
      // DNA v36. Tsodyks-Markram: recover, facilitate, release, deplete. Both
      // state variables stay inside [0, 1] by construction — u is a convex
      // blend of U and 1, and R is a blend of R(1-u) and 1 — so there is no
      // clamp here, and a value outside that range would mean the arithmetic
      // itself had gone wrong rather than the genome.
      if (stp_row) {
        const int8_t id = stp_row[module_of_[syn_target_[syn]]];
        if (id >= 0) {
          const Scalar d_rec =
              gap_spanned ? stp_rec_lo_[id][gap_lo] * stp_rec_hi_[id][gap_hi] : kZero;
          const Scalar d_fac =
              gap_spanned ? stp_fac_lo_[id][gap_lo] * stp_fac_hi_[id][gap_hi] : kZero;
          const Scalar u_prev = syn_use_[syn];
          const Scalar r_prev = syn_res_[syn];
          const Scalar u = stp_u_[id] + u_prev * (kOne - stp_u_[id]) * d_fac;
          const Scalar r = kOne + (r_prev * (kOne - u_prev) - kOne) * d_rec;
          syn_use_[syn] = u;
          syn_res_[syn] = r;
          // Normalised by U, so a synapse that has been silent long enough to
          // recover delivers the genome's weight and nothing else. See the
          // note on DnaProjection::stp_use.
          amount *= u * r * stp_inv_u_[id];
        }
      }
      ring[size_t(target_slot) * capacity_ + syn_target_[syn]] += amount;
      syn_traffic_[syn] += kOne;  // read by myelination in M4
    }
  }

  ++tick_;
}

// Three-factor learning, first two factors (§3.1). STDP writes to the
// eligibility trace and never to the weight:
//
//   pre fires, post fired recently  ->  e -= A- * trace_post   (depression)
//   post fires, pre fired recently  ->  e += A+ * trace_pre    (potentiation)
//
// Both halves are driven by this tick's spikes, so the cost is proportional
// to spikes rather than to synapses. Timing is read at the somas rather than
// at the synapse: folding the axonal delay into the STDP window too would be
// more faithful, but it needs a second delay line for traces and it is not
// what stands between us and G2.
void Network::accumulate_eligibility() {
  const DnaStdp& s = dna_.header().stdp;
  const Scalar a_plus = Scalar(s.a_plus);
  const Scalar a_minus = Scalar(s.a_minus);

  // DNA v29. The gate, as a multiplier on both halves of the pair. Read on the
  // *postsynaptic* neuron in both cases: the depression half is driven by a
  // presynaptic spike but the synapse it touches belongs to the target, and the
  // claim this mechanism makes is about which target neurons are plastic right
  // now. Gating only potentiation would leave depression running whenever the
  // tuft is quiet, which is a downward drift wearing a gate's clothes.
  auto gate = [&](uint32_t post) -> Scalar {
    if (!any_plateau_gate_) return kOne;
    const Scalar g = plateau_gate_[module_of_[post]];
    if (g <= kZero) return kOne;
    return tick_ < plateau_until_[post] ? kOne : kOne - g;
  };

  for (uint32_t k = 0; k < spike_count_; ++k) {
    const uint32_t i = spike_list_[k];
    const uint32_t base = syn_base_[i];  // forward and reverse share the slicing

    // As presynaptic: whatever we fire into that fired just *before* us was
    // not caused by us. Depress.
    const uint32_t out_n = syn_count_[i];
    for (uint32_t s2 = 0; s2 < out_n; ++s2) {
      const uint32_t syn = base + s2;
      const uint32_t post = syn_target_[syn];
      syn_elig_[syn] -= gate(post) * a_minus * trace_post_[post];
    }

    // As postsynaptic: whatever fired into us just before we fired may have
    // caused us. Potentiate.
    const Scalar post_gate = gate(i);
    // Counted here and only here, once per spiking neuron on a gated module,
    // so the rate reads as "of the moments a neuron fired and could have been
    // taught, how many was its tuft endorsing" — one number with one meaning.
    // Counting inside the depression loop as well would weight it by
    // out-degree and it would no longer be a fraction of anything.
    if (any_plateau_gate_ && plateau_gate_[module_of_[i]] > kZero) {
      ++plateau_events_;
      if (tick_ < plateau_until_[i]) ++plateau_hits_;
    }
    const uint32_t in_n = in_count_[i];
    for (uint32_t s2 = 0; s2 < in_n; ++s2) {
      const uint32_t syn = syn_in_[base + s2];
      // DNA v17: read the presynaptic trace as a deviation from its own
      // module's population mean rather than as an absolute. At
      // elig_pre_centre_ == 0 this subtracts exactly zero and the expression is
      // the v16 one.
      const uint32_t src = syn_source_[syn];
      const Scalar mean = pre_trace_mean_[module_of_[src]];
      const Scalar pre = trace_pre_[src] - elig_pre_centre_ * mean;
      syn_elig_[syn] += post_gate * a_plus * pre;
    }
  }

  // Traces are bumped only after both halves have read them.
  for (uint32_t k = 0; k < spike_count_; ++k) {
    const uint32_t i = spike_list_[k];
    trace_pre_[i] += kOne;
    trace_post_[i] += kOne;
  }
}

// DNA v20. Same pass as apply_reward, but the scalar is computed per module
// from the four channels and that module's own gains, so the caregiver can
// reach the larynx without hunger, comfort and curiosity riding along.
void Network::apply_reward_channels(const Scalar* channels) {
  const Scalar clip = Scalar(dna_.header().stdp.reward_clip);
  Scalar per_module[kMaxModules];
  bool any = false;
  for (uint32_t m = 0; m < module_count_; ++m) {
    const DnaModule& md = dna_.module(m);
    const Scalar v = md.nm_external * channels[0] + md.nm_hunger * channels[1] +
                     md.nm_comfort * channels[2] + md.nm_curiosity * channels[3];
    per_module[m] = clampf(v, -clip, clip);
    if (per_module[m] != kZero) any = true;
  }
  apply_reward_impl(per_module, any);
}

void Network::apply_reward(Scalar reward) {
  const Scalar clip = Scalar(dna_.header().stdp.reward_clip);
  const Scalar r = clampf(reward, -clip, clip);
  Scalar per_module[kMaxModules];
  for (uint32_t m = 0; m < module_count_; ++m) per_module[m] = r;
  apply_reward_impl(per_module, r != kZero);
}

// `any` is "is any channel non-zero anywhere". It is NOT read (see `(void)any`
// below): this pass walks every synapse at every plasticity interval, praised or
// not, because the eligibility and traffic decays live here and the centred
// reward is rarely exactly zero. The old comment here said the no-reward tick
// short-circuits; it does not, and `cost` priced the sweep on that belief until
// 2026-12-26.
void Network::apply_reward_impl(const Scalar* per_module, bool any) {
  const DnaStdp& s = dna_.header().stdp;
  const Scalar r = per_module[0];
  const Scalar eta = Scalar(s.eta);
  // §3.5's second effect: a well-trafficked edge learns more slowly, because a
  // pathway that is carrying the creature's behaviour is one we do not want
  // the next two seconds of reward to overwrite. Applied here rather than in
  // myelinate() because it is a property of the weight update, and folding it
  // into a stored per-edge rate would be a fourth array holding a number that
  // is a pure function of one we already have.
  const Scalar eta_floor = Scalar(dna_.header().consolidate.eta_floor_frac);
  const Scalar eta_span = kOne - eta_floor;
  last_reward_ = r;
  (void)any;

  // DNA v28. The critical period, folded into the per-module learning rate for
  // this cash-in. Computed from tick_ rather than carried as decaying state,
  // for the reason v26's oscillator phase is: a value derived from the tick is
  // exact across a snapshot and a resume, and costs no saved field. This runs
  // at the plasticity interval (100 Hz), not in the tick loop, which is why an
  // expf here does not break that file's standing invariant.
  Scalar critical[kMaxModules];
  for (uint32_t m = 0; m < module_count_; ++m) critical[m] = kOne;
  if (any_critical_) {
    const Scalar age_ms = Scalar(double(tick_) * double(dt_ms_));
    for (uint32_t m = 0; m < module_count_; ++m) {
      const DnaModule& md = dna_.module(m);
      if (md.critical_tau_ms <= 0.0f) continue;
      const Scalar f = clampf(Scalar(md.critical_floor), kZero, kOne);
      critical[m] = f + (kOne - f) * Scalar(expf(-float(age_ms / Scalar(md.critical_tau_ms))));
    }
  }

  // Node perturbation, cashed in on the same clock and against the same
  // centred reward as the synaptic traces. Each neuron's excitability moves
  // along its own recent perturbation: a random push that preceded a
  // better-than-expected outcome is kept, one that preceded a worse outcome is
  // undone. This is a *second* learning rule beside STDP, and it is the one
  // that can shape a motor act, because it needs no path back through the
  // vocal tract to know which way to move.
  if (perturb_rate_ > kZero) {
    for (uint32_t m = 0; m < module_count_; ++m) {
      const Scalar gate = perturb_scale_[m];
      if (gate <= kZero) continue;  // not a motor module
      const Scalar step = perturb_rate_ * gate * per_module[m];
      const ModuleState& ms = modules_[m];
      // Probe 5's instrument, on the vocal module (the table's module) only.
      const bool mis_here = ctx_trace_ != nullptr && int32_t(m) == ctx_gain_module_;
      double mis_num = 0.0, mis_den = 0.0;
      for (uint32_t k = 0; k < ms.count; ++k) {
        const uint32_t i = ms.begin + k;
        if (dead_[i]) continue;
        if (reward_mask_ && (i < rm_lo_ || i >= rm_hi_)) continue;
        // The complement: block INSIDE the range, allow outside. See
        // set_reward_block -- confining a lesson to part of one articulator group
        // must not silently freeze the other eight.
        if (reward_block_ && i >= rb_lo_ && i < rb_hi_) continue;
        const Scalar u = step * perturb_[i];
        Scalar gate_meta = kOne;
        if (meta_alpha_ > kZero && meta_m1_ && per_module[m] != kZero) {
          // The moments track the RAW evidence, not the gated update, or the
          // gate would feed on its own output and a quieted neuron could never
          // report that its updates had started agreeing again.
          meta_m1_[i] += meta_alpha_ * (u - meta_m1_[i]);
          meta_m2_[i] += meta_alpha_ * (u * u - meta_m2_[i]);
          const Scalar snr = meta_m2_[i] > Scalar(1e-20)
                                 ? (meta_m1_[i] * meta_m1_[i]) / meta_m2_[i]
                                 : kZero;
          const Scalar consistent = snr >= meta_ref_ ? kOne : snr / meta_ref_;
          gate_meta = meta_floor_ + (kOne - meta_floor_) * consistent;
        } else if (meta_alpha_ > kZero) {
          // No reward this interval means u is zero anyway; the gate is
          // irrelevant and the moments must not move. Stated rather than left
          // implicit, because "u is zero so it does not matter" stops being
          // true the moment anyone adds a term here.
          gate_meta = kOne;
        }
        // AGMP'S ACTIVITY GATE, a third multiplicative term on the same per-neuron
        // multiplier the SNR gate and the commitment brake already share. Graded, as
        // the paper has it, not binary. Normalised against the MODULE's own mean so
        // there is no guessed threshold -- the constant this project keeps paying for
        // is the one nobody derived.
        if (!act_slow_.empty() && act_gate_strength_ > kZero) {
          // NORMALISE BY THE SPREAD, NOT BY THE MEAN. Dividing by the mean gives a
          // RELATIVE DEVIATION, and this creature's per-module homeostasis holds that
          // near 0.2 -- which lands every neuron in the sigmoid's linear midpoint and
          // turns the gate into a uniform ~0.5 multiplier. Measured: mean |g - 0.5|
          // of 0.048/0.050/0.051 across a 10x tau range, with GAINED roughly halved.
          // That was a blanket learning-rate tax wearing a gate's name, and it was my
          // normalisation rather than the mechanism. A z-score needs the spread.
          double msum = 0.0;
          for (uint32_t kk = 0; kk < ms.count; ++kk) msum += act_slow_[ms.begin + kk];
          const double mmean = ms.count ? msum / double(ms.count) : 0.0;
          double dsum = 0.0;
          for (uint32_t kk = 0; kk < ms.count; ++kk)
            dsum += std::fabs(act_slow_[ms.begin + kk] - mmean);
          const double mad = ms.count ? dsum / double(ms.count) : 0.0;
          const double scale = mad > 1e-12 ? mad : 1.0;
          const double z = (act_slow_[i] - mmean) / scale;
          const Scalar g_act = Scalar(1.0 / (1.0 + std::exp(-z)));
          // strength 1 is the full sigmoid; below that it lerps toward no gating, so
          // a sweep can find where it starts to bite instead of being all-or-nothing.
          // RECORD THE GATE THAT ACTS, NOT THE SIGMOID THAT FEEDS IT. Accumulating
          // the raw g_act made `strength` invisible by construction -- the vacuity
          // check then read 0.9% across a 2x strength change and called three
          // genuinely different arms one arm, while err_taught (1.0460 vs 1.0612)
          // said plainly that they differ. Third time on this mechanism that the
          // recorded number could not answer the question being asked of it.
          const Scalar g_eff = kOne - act_gate_strength_ * (kOne - g_act);
          gate_meta *= g_eff;
          act_gate_sum_ += g_eff;
          act_gate_sq_ += double(g_eff) * double(g_eff);
          ++act_gate_n_;
        }
        // The commitment brake. Reads `bias_` before this update, so a neuron
        // is judged on what it had already committed to and not on where this
        // one step is about to put it.
        if (meta_commit_ > kZero && perturb_max_ > kZero) {
          // READS THE PARAMETER THE CASH-IN IS ABOUT TO WRITE, which since v51
          // is the active context's table and not the shared bias.
          //
          // It read `bias_[i]` until 2026-09-08, and `bias_[i]` is never cashed
          // into while a context is present -- it sits at zero by construction,
          // as the divergence probe's own comment already noted. So the brake
          // was not weak under contexts, it was ARITHMETICALLY INERT: measured
          // at meta_commit = 1.0, five context arms are byte-identical to
          // meta_commit = 0.0 and only the context-free `off` arm moves.
          //
          // That made v41 unmeasurable in exactly the regime v51 created, and it
          // matters beyond tidiness: with no leak on `bias_ctx_` and no brake,
          // the context table is a pure clamped accumulator, and its growth is
          // the near-diffusive exponent 0.27 that `ctxscale` measured. The brake
          // is the one shipped mechanism that acts on that balance.
          const Scalar committed =
              (ctx_slots_ > 0 && ctx_present_)
                  ? bias_ctx_[size_t(i) * ctx_slots_ + active_ctx_]
                  : bias_[i];
          const Scalar mag = committed < kZero ? -committed : committed;
          const Scalar far = mag >= perturb_max_ ? kOne : mag / perturb_max_;
          gate_meta *= kOne - (kOne - meta_floor_) * meta_commit_ * far;
        }
        // DNA v51. The cash-in goes to the ACTIVE CONTEXT's table when there is
        // one, and to the shared bias when there is not. The two lessons
        // therefore never touch the same parameter, which is the entire point:
        // `retain` measured a conflicting lesson wiping a taught sound to 0.22
        // and `capacity` measured two orthogonal lessons coexisting at 0.84,
        // and those are one computation (Heald, Lengyel & Wolpert 2021) --
        // experiences assigned to one context overwrite, experiences assigned
        // to two do not.
        //
        // `perturb_[i]` is not itself indexed, and does not need to be: a trial
        // holds one context for its whole length and the trace decays on the
        // reward's own timescale, so the perturbation being credited happened
        // in the context that is active now. A protocol that switched context
        // mid-trial would break that, and would deserve to.
        // PROBE 5's instrument (ctx_param 4 | 5): how much of this neuron's trace
        // energy accrued under a row other than the one the shipped rule credits
        // (the active row when an index is present, the shared bias when not).
        if (mis_here) {
          const uint32_t ns = ctx_slots_ + 1;
          const Scalar* t = ctx_trace_ + size_t(i) * ns;
          const uint32_t a = ctx_present_ ? active_ctx_ : ctx_slots_;
          double sum = 0.0;
          for (uint32_t c = 0; c < ns; ++c) {
            const double e2 = double(t[c]) * double(t[c]);
            mis_den += e2;
            if (c != a) mis_num += e2;
            sum += double(t[c]);
          }
          const double dev = std::fabs(sum - double(perturb_[i]));
          if (dev > ctx_trace_dev_) ctx_trace_dev_ = dev;
        }
        if (ctx_param_ == 4u && ctx_trace_) {
          // PROBE 5, THE PER-ROW CASH-IN. With the drive `bias_ + row_{a(t)}`, the
          // reward's gradient for row c is the sum over the ticks that expressed c,
          // so each row takes the trace of the perturbations delivered while it was
          // expressed, and the shared bias takes the no-index slot (where the shipped
          // rule credits it). The slots sum to perturb_[i], so the total step is the
          // shipped u·gate_meta with no rescale; only where it lands changes. When the
          // index never moves, the active row's slot IS perturb_[i]. Each write keeps
          // its own clamp. dna.cpp refuses this with the factored cash-in.
          const Scalar sg = step * gate_meta;
          const Scalar* t = ctx_trace_ + size_t(i) * (ctx_slots_ + 1);
          const size_t row = size_t(i) * ctx_slots_;
          for (uint32_t c = 0; c < ctx_slots_; ++c) {
            Scalar& bc = bias_ctx_[row + c];
            bc = clampf(bc + sg * t[c], -perturb_max_, perturb_max_);
          }
          bias_[i] = clampf(bias_[i] + sg * t[ctx_slots_], -perturb_max_, perturb_max_);
          ++ctx_row_n_;
        } else if (ctx_slots_ > 0 && ctx_present_ && ctx_param_ == 1u) {
          // DNA v54. THE SAME ESTIMATOR, PROJECTED. The gradient with respect to a
          // group's gain is `sum_i ramp(i) * dR/d drive_i`, and node perturbation
          // already estimates `dR/d drive_i` as `u`. So the projection is the whole
          // change: same perturbations, same reward, same cash-in.
          //
          // DIVIDED BY THE GROUP SIZE, and that normaliser is the difference
          // between an experiment and a confound. The true gradient is the SUM,
          // which gives the gain drift `n*d` and noise `sigma*sqrt(n)` -- better
          // drift-to-diffusion by sqrt(n), but also an n-times bigger step, which
          // is a learning-rate change, and raising the rate is already known to
          // grow `outside` 3x and halve `gain`.
          //
          // THE RIGHT CONSTANT IS 1/sum(ramp^2), NOT 1/n, and getting that wrong
          // cost a run. Mode 0 gives neuron i a drift of `d * ramp_i`; mode 1
          // delivers `g * ramp_i`, so matching it needs `dg/dt = d`. With
          // `dg/dt = c * sum_j u_j ramp_j`, whose expectation is `c * d * S` for
          // `S = sum(ramp^2)`, that means `c = 1/S`. S is about n/12, so 1/n was
          // 12x too small and the first ctxgain arm ran under-driven by exactly
          // that -- a learning-rate CUT wearing the costume of a parameterisation
          // test, which is the confound this constant exists to prevent.
          //
          // With c = 1/S the drift matches mode 0 and the delivered noise RMS is
          // 1/sqrt(n) of it: sqrt(14) = 3.74x less diffusion at the same step.
          const uint32_t g = ctx_group_ ? ctx_group_[i] : kVocalGroups;
          if (g < kVocalGroups && gain_ctx_) {
            Scalar& gv = gain_ctx_[size_t(active_ctx_) * kVocalGroups + g];
            const Scalar step_g = u * gate_meta * ctx_ramp_[i] * inv_ramp_ss_[g];
            // |ramp| <= 0.5, so clamping the gain at 2x keeps the DELIVERED bias
            // inside the same +/-perturb_max envelope mode 0 is clamped to. The two
            // modes are therefore bounded identically in what reaches a neuron.
            gv = clampf(gv + step_g, -Scalar(2) * perturb_max_, Scalar(2) * perturb_max_);
          }
        } else if (ctx_slots_ > 0 && ctx_present_) {
          Scalar& b = bias_ctx_[size_t(i) * ctx_slots_ + active_ctx_];
          if (ctx_soft_live_ && active_ctx_ == ctx_soft_arg_) {
            // PROBE 4, THE SOFT CASH-IN. With the drive Σ p_c·row_c the reward's
            // gradient for row c is p_c·u; scaling by 1/Σp² makes the delivered
            // step Σ p_c·(p_c·u/Σp²) = u, the shipped one, as §111 rate-matched its
            // split. dna.cpp refuses this together with the factored cash-in.
            const Scalar step = u * gate_meta * ctx_soft_inv_p2_;
            const size_t row = size_t(i) * ctx_slots_;
            for (uint32_t c = 0; c < ctx_slots_; ++c) {
              Scalar& bc = bias_ctx_[row + c];
              bc = clampf(bc + ctx_soft_p_[c] * step, -perturb_max_, perturb_max_);
            }
            ++ctx_soft_n_;
          } else if (ctx_eb_) {
            // PROBE 16, THE EVIDENCE-GATED SPLIT (ROADMAP, PROBE 16 DRAFT). The row
            // takes rho·v and `bias_` the rest, so the active word's delivered step
            // is still v and the other word's is (1 - rho)·v. rho = g/2, where g is
            // the pooled split-half reliability of the word-dependence of this
            // creature's own steps (Spearman-Brown on the halves, positive part):
            // a step that does not depend on the word goes to the shared bias
            // (Berniker & Kording 2008's credit to the shared source), one that
            // reliably does moves toward the factored split. At g = 1 this is the
            // factored branch bit for bit (r = v/2 and v - v/2 are exact), at g = 0
            // the shared one (r = ±0); the probe's S0 checks both. Route first,
            // then add this step to the evidence. No RNG is drawn.
            const Scalar v = u * gate_meta;
            const Scalar f = ctx_eb_force_ >= kZero ? ctx_eb_force_ : Scalar(ctx_eb_g());
            const Scalar r = (Scalar(0.5) * f) * v;
            const Scalar want_s = bias_[i] + (v - r);
            const Scalar want_r = b + r;
            bias_[i] = clampf(want_s, -perturb_max_, perturb_max_);
            b = clampf(want_r, -perturb_max_, perturb_max_);
            ++ctx_eb_n_;
            // The halves alternate in blocks of kEbBlock cash-ins of this neuron (ten
            // trials at one cash-in per 10 ticks), so both span the session and only
            // time-local noise separates them.
            constexpr uint32_t kEbBlock = 2800;
            const uint32_t half = (ctx_eb_seen_[i] / kEbBlock) & 1u;
            const size_t k = (size_t(i) * 2 + half) * ctx_slots_ + active_ctx_;
            ctx_eb_sum_[k] += double(v);
            ++ctx_eb_cnt_[k];
            ++ctx_eb_seen_[i];
            ctx_eb_refresh(i);
          } else if (ctx_fs_ && ctx_rs_on_) {
            // PROBE 47, THE ROW STEP (ROADMAP, "PROBE 47 DRAFT"; see network.h). The branch
            // below with the row's part multiplied by k: the shared write is its expression
            // verbatim, and in mode 0 the row takes b + k*r, which at k = 1 is b + r bit for bit
            // (1*r is r exactly, and the build never contracts to an fma). In mode 1 the same
            // k*r goes to the active word's gain for this neuron's group through mode 1's
            // projection and clamp (the branch above), and the row is never written.
            const Scalar v = u * gate_meta;
            const Scalar r = ctx_fs_rho_ * v;
            const Scalar want_s = bias_[i] + (v - r);
            bias_[i] = clampf(want_s, -perturb_max_, perturb_max_);
            if (bias_[i] != want_s) ++ctx_rs_clamp_s_;
            const Scalar rk = ctx_rs_k_ * r;
            if (ctx_rs_gains_) {
              const uint32_t g = ctx_group_ ? ctx_group_[i] : kVocalGroups;
              if (g < kVocalGroups && gain_ctx_) {
                Scalar& gv = gain_ctx_[size_t(active_ctx_) * kVocalGroups + g];
                const Scalar was = gv;
                const Scalar want_g = gv + rk * ctx_ramp_[i] * inv_ramp_ss_[g];
                gv = clampf(want_g, -Scalar(2) * perturb_max_, Scalar(2) * perturb_max_);
                if (gv != want_g) ++ctx_rs_clamp_g_;
                if (gv != was) ctx_rs_gain_live_ = true;  // a zero step leaves the hash alone
                ++ctx_rs_gain_n_;
              }
            } else {
              const Scalar want_r = b + rk;
              b = clampf(want_r, -perturb_max_, perturb_max_);
              if (b != want_r) ++ctx_rs_clamp_r_;
            }
            ++ctx_rs_n_;
            ++ctx_fs_n_;
          } else if (ctx_fs_) {
            // DNA v86, THE FIXED ROW SHARE (ROADMAP, "FIXED-SHARE GENOME FIELD DRAFT").
            // Probe 16's split with the share fixed in the genome and no estimator: the
            // row takes rho·v and `bias_` the rest, so the active word's delivered step
            // is still v and the other word's is (1 - rho)·v. Written as the pad-7 lines
            // above with (0.5·f) replaced by rho: under f = 2·rho in float, 0.5·f is rho
            // to the bit (doubling and halving are exact), so this is probes 17-19's
            // forced branch bit for bit. No RNG is drawn.
            const Scalar v = u * gate_meta;
            const Scalar r = ctx_fs_rho_ * v;
            const Scalar want_s = bias_[i] + (v - r);
            const Scalar want_r = b + r;
            bias_[i] = clampf(want_s, -perturb_max_, perturb_max_);
            b = clampf(want_r, -perturb_max_, perturb_max_);
            ++ctx_fs_n_;
          } else if (ctx_factored_) {
            // §111, THE FACTORED CASH-IN. The drive is `bias_ + row`, so the
            // reward's gradient is the same for both; moving both by HALF the step
            // keeps the active word's delivered step exactly the shipped one
            // (½u + ½u = u) and changes only where it lands: the half in `bias_`
            // reaches every word, the half in the row only this one (Evgeniou &
            // Pontil 2004's w_t = w_0 + v_t). Each write keeps its own clamp, as
            // `bias_` already has whenever the index is absent.
            const Scalar half = Scalar(0.5) * u * gate_meta;
            const Scalar want_s = bias_[i] + half;
            const Scalar want_r = b + half;
            bias_[i] = clampf(want_s, -perturb_max_, perturb_max_);
            b = clampf(want_r, -perturb_max_, perturb_max_);
            ++ctx_fac_n_;
            if (bias_[i] != want_s) ++ctx_fac_clamp_shared_;
            if (b != want_r) ++ctx_fac_clamp_row_;
            if (ctx_leak_) {
              // PROBE 13, THE DIFFERENCE LEAK. After the factored write, every row is
              // pulled toward the rows' mean by lambda: the mean (and so the drive
              // averaged over words) is unchanged, and only the difference between
              // the words' drives decays (Teh et al. 2017's pull toward the shared
              // centroid; Smith, Ghazizadeh & Shadmehr 2006's retention factor, put
              // on the word-specific part only). The rows stay inside their own
              // range, so no clamp is needed. At lambda 0 it is the factored branch
              // bit for bit: 0·x is ±0 and r − (±0) is r. dna.cpp refuses it in
              // every combination the factored cash-in is refused in.
              const size_t row = size_t(i) * ctx_slots_;
              Scalar m = kZero;
              for (uint32_t c = 0; c < ctx_slots_; ++c) m += bias_ctx_[row + c];
              m /= Scalar(ctx_slots_);
              for (uint32_t c = 0; c < ctx_slots_; ++c)
                bias_ctx_[row + c] -= ctx_leak_lambda_ * (bias_ctx_[row + c] - m);
              ++ctx_leak_n_;
            }
          } else if (ctx_shared_) {
            // PROBE 10, THE SHARED CONTROL. The index runs, but the step lands where
            // it lands with no index: the same expression as the branch below, so an
            // index whose rows are never written should deliver the shipped drive.
            // Whether it does bit for bit is the probe's S0, not an assumption.
            bias_[i] = clampf(bias_[i] + u * gate_meta, -perturb_max_, perturb_max_);
            ++ctx_shared_n_;
          } else if (ctx_centred_) {
            // PROBE 11, THE CENTRED CASH-IN. The row takes half of what this step
            // differs from the neuron's running mean step; `bias_` takes the rest,
            // so the active word's delivered step is still v, the shipped one. A
            // lesson the same under every word has E[v] = ubar, and so reaches the
            // other word whole in expectation, which no fixed split can do. With
            // ubar = 0 this is the factored branch bit for bit: r = v/2 and
            // v - v/2 are exact in binary floating point (the probe's S0 checks it
            // at alpha 0). The mean is updated after the write, over every cash-in.
            const Scalar v = u * gate_meta;
            Scalar& m = ctx_ubar_[i];
            const Scalar r = Scalar(0.5) * (v - m);
            const Scalar want_s = bias_[i] + (v - r);
            const Scalar want_r = b + r;
            bias_[i] = clampf(want_s, -perturb_max_, perturb_max_);
            b = clampf(want_r, -perturb_max_, perturb_max_);
            m += ctx_cen_alpha_ * (v - m);
            ++ctx_cen_n_;
            if (bias_[i] != want_s) ++ctx_cen_clamp_shared_;
            if (b != want_r) ++ctx_cen_clamp_row_;
          } else if (ctx_zs_) {
            // PROBE 22, THE ZERO-SUM ROW (ROADMAP, "PROBE 22 DRAFT"). The shared bias
            // takes the whole step, as with no index; the rows take only a contrast,
            // +rho·v on the active word and −rho·v/(slots − 1) on each other, so they
            // sum to zero and `bias_` carries the word-average drive. Word a's drive
            // moves (1 + rho)v and the other's (1 − rho)v: an unconditional lesson
            // reaches the average word at the rate it has with no index, where every
            // fixed share gives (1 − rho/2). The shared write is pad 2's expression
            // verbatim, and at rho 0 the rows take ±0, so the probe's S0 compares it to
            // pad 2 bit for bit. Only reached on pad 0 (the switch) or pad 9 (DNA v87):
            // every other pad's branch comes first.
            const Scalar want_s = bias_[i] + u * gate_meta;
            bias_[i] = clampf(bias_[i] + u * gate_meta, -perturb_max_, perturb_max_);
            if (bias_[i] != want_s) ++ctx_zs_clamp_s_;
            const Scalar r = ctx_zs_rho_ * (u * gate_meta);
            const Scalar o = r / Scalar(ctx_slots_ > 1 ? ctx_slots_ - 1 : 1);
            const size_t row = size_t(i) * ctx_slots_;
            for (uint32_t c = 0; c < ctx_slots_; ++c) {
              Scalar& bc = bias_ctx_[row + c];
              const Scalar want = c == active_ctx_ ? bc + r : bc - o;
              bc = clampf(want, -perturb_max_, perturb_max_);
              if (bc != want) ++ctx_zs_clamp_r_;
            }
            ++ctx_zs_n_;
          } else {
            b = clampf(b + u * gate_meta, -perturb_max_, perturb_max_);
          }
        } else {
          bias_[i] = clampf(bias_[i] + u * gate_meta, -perturb_max_, perturb_max_);
        }
        // DNA v72. The same rule on the LEAK: credit the jitter this interval ran
        // at, then draw the next one. Episodic rather than per-tick because the leak
        // is a slow structural constant — a 1 kHz jitter would be averaged away by
        // the very membrane it modifies, leaving nothing for reward to credit — so
        // one interval runs at one perturbed leak and the centred reward says
        // whether it was better.
        //
        // The update deliberately does NOT read `gate_meta`. The commitment brake
        // and the metaplastic SNR gate are both calibrated against `perturb_max_`
        // and `bias_`, and reusing them here would price a different parameter on
        // another's scale — the `mean of ratios` error one level up. If the leak
        // channel needs a brake, that is its own measurement.
        if (leak_perturb_ > kZero && rng_) {
          if (leak_learn_rate_ > kZero) {
            leak_log_[i] = clampf(leak_log_[i] + leak_learn_rate_ * per_module[m] * leak_jit_[i],
                                  -leak_learn_max_, leak_learn_max_);
          }
          leak_jit_[i] = leak_perturb_ * rng_->normal();
          // Recomputed from the BIRTH value every interval rather than nudged, so
          // the leak is a pure function of what has been learned plus this
          // interval's jitter, and a long life accumulates no float drift.
          leak_alpha_[i] = clampf(leak_alpha0_[i] * Scalar(expf(float(leak_log_[i] + leak_jit_[i]))),
                                  kZero, kOne);
          ++leak_counted_;
          if (absf(leak_log_[i]) >= leak_learn_max_ * Scalar(0.999)) ++leak_pinned_;
        }
        // DNA v41's third gate. Runs on every cash-in, rewarded or not, because
        // it is a relaxation and not a response to evidence.
        // Runs on the parameter the cash-in actually wrote. Until 2026-09-09 this
        // relaxed `bias_[i]` unconditionally, which under a context is never
        // written and sits at zero -- so the store, like the brake before it,
        // could not act on the commitment it was supposed to consolidate.
        if (meta_slow_ctx_ && ctx_slots_ > 0 && ctx_present_) {
          const size_t x = size_t(i) * ctx_slots_ + active_ctx_;
          Scalar& fast = bias_ctx_[x];
          Scalar& slow = meta_slow_ctx_[x];
          const Scalar to_store = meta_flow_ * (slow - fast);
          const Scalar from_fast = meta_flow_ * meta_ratio_ * (fast - slow);
          fast = clampf(fast + to_store, -perturb_max_, perturb_max_);
          slow = clampf(slow + from_fast, -perturb_max_, perturb_max_);
        } else if (meta_slow_) {
          const Scalar to_store = meta_flow_ * (meta_slow_[i] - bias_[i]);
          const Scalar from_fast = meta_flow_ * meta_ratio_ * (bias_[i] - meta_slow_[i]);
          bias_[i] = clampf(bias_[i] + to_store, -perturb_max_, perturb_max_);
          meta_slow_[i] = clampf(meta_slow_[i] + from_fast, -perturb_max_, perturb_max_);
        }
      }
      if (mis_here && mis_den > 0.0) {
        const double share = mis_num / mis_den;
        const double w = std::fabs(double(per_module[m]));
        ctx_mis_sum_ += share;
        ctx_mis_n_ += 1.0;
        ctx_mis_wsum_ += w * share;
        ctx_mis_w_ += w;
      }
    }
  }

  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      if (dead_[i]) continue;
      const uint32_t base = syn_base_[i];
      const uint32_t n = syn_count_[i];
      // Eligibility is sign-free spike timing, so potentiating an inhibitory
      // synapse has to make it more negative, not walk it toward excitation.
      if (is_inhib_[i] && !inhib_plastic_) {
        // Inhibition still decays its traces; it just does not learn.
        for (uint32_t k2 = 0; k2 < n; ++k2) {
          const Scalar e =
              syn_elig_[base + k2] * elig_decay_mod_[module_of_[syn_target_[base + k2]]];
          syn_elig_[base + k2] = e;
          syn_traffic_[base + k2] *= traffic_decay_;
          if (elig_mean_alpha_ > kZero) {
            syn_elig_mean_[base + k2] += elig_mean_alpha_ * (e - syn_elig_mean_[base + k2]);
          }
        }
        continue;
      }
      const Scalar ceiling = weight_ceiling(i);
      const Scalar sign = is_inhib_[i] ? -kOne : kOne;
      const Scalar lo = is_inhib_[i] ? -ceiling : kZero;
      const Scalar hi = is_inhib_[i] ? kZero : ceiling;

      for (uint32_t k2 = 0; k2 < n; ++k2) {
        const uint32_t syn = base + k2;
        // DNA v39: the trace decays at its TARGET module's rate.
        const Scalar e = syn_elig_[syn] * elig_decay_mod_[module_of_[syn_target_[syn]]];
        syn_elig_[syn] = e;
        syn_traffic_[syn] *= traffic_decay_;
        // DNA v16: reward multiplies the *deviation* from this synapse's own
        // running mean, not the raw trace. The mean is updated whether or not
        // reward arrived, so it tracks what this synapse ordinarily does rather
        // than only what it does on rewarded intervals.
        Scalar credit = e;
        if (elig_mean_alpha_ > kZero) {
          credit = e - syn_elig_mean_[syn];
          syn_elig_mean_[syn] += elig_mean_alpha_ * (e - syn_elig_mean_[syn]);
        }
        // DNA v23: the reward-independent half, per pathway. Written every
        // interval, so coincidence alone can consolidate and a CS paired with a
        // US can bind without reward ever naming the object. Per pathway rather
        // than global because v19's global version potentiated every tract at
        // once, including the dense arcuate, and the creature droned at every
        // rate that did anything at all.
        const Scalar hebb_here =
            any_hebb_pair_ ? hebb_pair_[module_of_[syn_source_[syn]]]
                                       [module_of_[syn_target_[syn]]]
                           : kZero;
        if (hebb_here != kZero) {
          const Scalar eta_h = hebb_here * eta_scale_[module_of_[syn_target_[syn]]] *
                               critical[module_of_[syn_target_[syn]]] *
                               (eta_floor + eta_span * (kOne - myelination(syn)));
          syn_weight_[syn] = clampf(syn_weight_[syn] + eta_h * credit * sign, lo, hi);
        }
        // DNA v37. Burst-dependent plasticity: the third factor is this
        // synapse's OWN postsynaptic neuron rather than a scalar broadcast to
        // the whole brain. Signed by the baseline subtraction — a target
        // bursting above what it ordinarily does potentiates its afferents,
        // one bursting below depresses them — and reward-independent, which is
        // what makes it a different class from everything in the conditioning
        // fence rather than a rescaling of it.
        if (any_burst_pair_) {
          const uint32_t post = syn_target_[syn];
          const Scalar burst_here =
              burst_pair_[module_of_[syn_source_[syn]]][module_of_[post]];
          if (burst_here != kZero) {
            const Scalar signal = burst_rate_[post] - burst_base_[post];
            const Scalar eta_b = burst_here * eta_scale_[module_of_[post]] *
                                 critical[module_of_[post]] *
                                 (eta_floor + eta_span * (kOne - myelination(syn)));
            syn_weight_[syn] =
                clampf(syn_weight_[syn] + eta_b * credit * signal * sign, lo, hi);
          }
        }
        const uint32_t tgt_n = syn_target_[syn];
        // Both oracles apply at the synapse too, or a mask that stops the bias from
        // moving would leave the weights free and the confinement would leak.
        const bool rm_out = reward_mask_ && (tgt_n < rm_lo_ || tgt_n >= rm_hi_);
        const bool rb_in = reward_block_ && tgt_n >= rb_lo_ && tgt_n < rb_hi_;
        Scalar r_syn = (rm_out || rb_in) ? kZero : per_module[module_of_[tgt_n]];
        // §102's tract oracle (watch_reward_pair). `m` is this pass's presynaptic
        // module. Unwatched, this is one compare and r_syn is unchanged.
        if (pair_watch_ && r_syn != kZero && m == pw_src_ && module_of_[tgt_n] == pw_dst_) {
          if (pair_freeze_) {
            ++pw_skipped_;
            r_syn = kZero;
          } else {
            ++pw_applied_;
          }
        }
        if (r_syn != kZero) {
          // eta_scale is the *postsynaptic* module's, which is why it is read
          // through syn_target_ rather than taken from the loop's module: this
          // pass walks presynaptic neurons, but plasticity is gated on the
          // receiving side. See DnaModule::eta_scale.
          const Scalar eta_syn = eta * eta_scale_[module_of_[syn_target_[syn]]] *
                                 critical[module_of_[syn_target_[syn]]] *
                                 (eta_floor + eta_span * (kOne - myelination(syn)));
          syn_weight_[syn] =
              clampf(syn_weight_[syn] + eta_syn * credit * r_syn * sign, lo, hi);
        }
      }
    }
  }
}

// The caller knows whether the creature is asleep; each module knows how
// strongly it wants each of the two regulators to act in that state
// (DnaModule::ip_*_scale for intrinsic plasticity, syn_*_scale for synaptic
// scaling). With every module at 1.0 the arithmetic is unchanged and the brain
// is bit-identical to one built before the parameters existed, which is the
// property that makes any sweep over them readable.
//
// The two are looked up separately rather than from one number because they
// are asked for in opposite directions on the larynx: see DnaModule.
void Network::homeostasis(bool asleep) {
  const DnaHomeo& hm = dna_.header().homeo;
  const Scalar t_min = Scalar(hm.threshold_min);
  const Scalar t_max = Scalar(hm.threshold_max);
  const Scalar band = Scalar(hm.scaling_band) > kOne ? Scalar(hm.scaling_band) : kOne;

  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    const DnaModule& dm = dna_.module(m);
    const Scalar ip_scale = asleep ? Scalar(dm.ip_sleep_scale) : Scalar(dm.ip_wake_scale);
    const Scalar syn_scale = asleep ? Scalar(dm.syn_sleep_scale) : Scalar(dm.syn_wake_scale);
    // DNA v50. Inhibitory plasticity is not gated by the wake/sleep pair above.
    // Those two scale a *neuromodulatory* schedule onto regulation that erases
    // learning; this one grows inhibition to match excitation and erases
    // nothing, so there is no reason to hold it off in either state and no
    // second pair of fields for it.
    const Scalar isp = any_isp_ ? isp_gain_[m] : kZero;
    // Unregulated by all three in this state: nothing below would change anything.
    if (ip_scale <= kZero && syn_scale <= kZero && isp <= kZero) continue;
    const Scalar ip_rate = Scalar(hm.ip_rate) * ip_scale;
    const Scalar scaling = Scalar(hm.scaling_rate) * syn_scale;
    // ISP is quoted in units of the *unscaled* ip_rate, because that constant is
    // already calibrated as "the drive one pass of regulation should move" and
    // the point of the mechanism is to move that drive somewhere other than the
    // threshold. Multiplying by ip_scale too would make a module that has
    // relaxed its threshold regulation also relax its inhibition, which is the
    // opposite of what the split is for.
    const Scalar isp_step = isp * Scalar(hm.ip_rate);
    // DNA v57. A POOLED homeostat: one step for the whole module, driven by its
    // MEAN rate error rather than each neuron's own. The common mode is still
    // regulated -- which is what v9 built IP for, and v50 measured that simply
    // removing it makes learning worse -- while the tilt inside the module is left
    // alone, because every neuron gets the identical step.
    //
    // Computed BEFORE the loop, so no neuron's update can influence another's
    // within one pass. A running mean updated inside the loop would make the
    // result depend on neuron order, which is the kind of thing that reads as a
    // mechanism doing something when it is only iterating.
    ip_bias_gain_ = Scalar(dna_.module(m).ip_bias_gain);
    // The v58 set-point exemption, in one place now that THREE paths need it:
    // the pooled error below, v74's ramp projection after it, and the per-neuron
    // path in the loop. All three have to agree about what an error IS, or a
    // comparison between two of the modes measures the disagreement instead of
    // the mechanism — which is what v57's own comment says about keeping two
    // copies in step, at the point where there were only two.
    const auto ip_target = [&](uint32_t idx) {
      Scalar t = target_rate_[idx];
      if (ip_bias_gain_ != kZero) {
        const Scalar delivered =
            (ctx_slots_ > 0 && ctx_present_ && bias_ctx_)
                ? bias_ctx_[size_t(idx) * ctx_slots_ + active_ctx_] +
                      (bias_bank_ ? bias_bank_[size_t(idx) * ctx_slots_ + active_ctx_]
                                  : kZero)
                : bias_[idx];
        t += ip_bias_gain_ * delivered;
      }
      return t;
    };
    const uint32_t ip_slices = dna_.module(m).ip_pool;
    const bool ip_pooled = ip_slices > 0u;
    // One mean error per slice. `kMaxIpSlices` is a fixed cap so this needs no
    // allocation; a genome asking for more is refused by dna.cpp.
    constexpr uint32_t kMaxIpSlices = 32;
    Scalar slice_err[kMaxIpSlices] = {};
    if (ip_pooled && ip_scale > kZero) {
      uint32_t live[kMaxIpSlices] = {};
      for (uint32_t k2 = 0; k2 < ms.count; ++k2) {
        const uint32_t i2 = ms.begin + k2;
        if (dead_[i2]) continue;
        const uint32_t sl = ip_slices > 1u ? (k2 * ip_slices) / ms.count : 0u;
        slice_err[sl] += rate_ema_[i2] - ip_target(i2);
        ++live[sl];
      }
      for (uint32_t sl = 0; sl < ip_slices && sl < kMaxIpSlices; ++sl) {
        if (live[sl]) slice_err[sl] /= Scalar(live[sl]);
      }
    }
    // DNA v74. The error's component along each articulator group's zero-mean
    // ramp -- the readout's own coordinate -- so the loop below can subtract it
    // and leave that ONE direction of fourteen unregulated while the group's
    // mean and its other twelve stay regulated exactly as they ship. Computed
    // before the loop for v57's reason above: a projection accumulated inside
    // the loop would depend on neuron order.
    //
    // `ctx_group_` is populated only for the vocal module and only when the
    // header asked for context slots, so the pointer check is the whole of the
    // module test; dna.cpp refuses a genome that sets the field anywhere it
    // cannot act, rather than letting it run inert here.
    const Scalar ramp_exempt = Scalar(dna_.module(m).ip_ramp_exempt);
    const bool ramp_on =
        ramp_exempt > kZero && ip_scale > kZero && ctx_ramp_ && ctx_group_;
    Scalar ramp_proj[kVocalGroups] = {};
    if (ramp_on) {
      // The normaliser is summed over the neurons actually contributing rather
      // than read from `inv_ramp_ss_`, which mode 1's estimator uses. The
      // estimator only needs the projection up to a constant -- its learning
      // rate absorbs one -- but removing a component EXACTLY requires the same
      // set in numerator and denominator, and a dead neuron would otherwise
      // leave a residual tilt behind the exemption.
      Scalar ramp_ss[kVocalGroups] = {};
      for (uint32_t k2 = 0; k2 < ms.count; ++k2) {
        const uint32_t i2 = ms.begin + k2;
        if (dead_[i2]) continue;
        const uint32_t g = ctx_group_[i2];
        if (g >= kVocalGroups) continue;
        const Scalar r = ctx_ramp_[i2];
        ramp_proj[g] += r * (rate_ema_[i2] - ip_target(i2));
        ramp_ss[g] += r * r;
      }
      for (uint32_t g = 0; g < kVocalGroups; ++g) {
        ramp_proj[g] = ramp_ss[g] > kZero ? ramp_proj[g] / ramp_ss[g] : kZero;
      }
    }
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      if (dead_[i]) continue;

      // Intrinsic plasticity: firing above target raises the bar, below it
      // lowers the bar. This is what keeps a module alive when reward learning
      // quietly weakens all of its inputs.
      if (ip_scale > kZero) {
        const uint32_t sl = ip_slices > 1u ? (k * ip_slices) / ms.count : 0u;
        // DNA v58. The set point moves with the LEARNED bias, so a neuron reward
        // has deliberately pushed up is not read as a fault. `delivered` is what
        // the neuron actually carries -- the context table plus anything banked out
        // of it, or the shared bias when there is no context -- which is the same
        // quantity the drive computation adds, so the exemption matches the cause.
        //
        // Only the learned offset is exempt. Input-driven rate is still regulated,
        // and `ipoff` measured what happens without that: dF1 103.9 -> 17.7 and a
        // structureless table.
        Scalar err = ip_pooled ? slice_err[sl] : (rate_ema_[i] - ip_target(i));
        // DNA v74. Remove the ramp component, so the direction the centroid
        // reads is not regulated and every other direction still is. v58 exempts
        // a MAGNITUDE and this exempts a DIRECTION, so the two compose: the
        // target above already carries the learned offset, and what is taken out
        // here is whatever tilt the remaining error still has.
        if (ramp_on) {
          const uint32_t g = ctx_group_[i];
          if (g < kVocalGroups) err -= ramp_exempt * ctx_ramp_[i] * ramp_proj[g];
        }
        threshold_[i] = clampf(threshold_[i] + ip_rate * err, t_min, t_max);
      }
      // Inhibitory synaptic plasticity (DNA v50, Vogels et al. 2011). Rate
      // regulation that spends inhibitory weight instead of threshold range.
      //
      // Vogels' spike-timing rule has mean drift eta * nu_pre * (nu_post - rho0)
      // — gradient descent on the postsynaptic rate error with the presynaptic
      // rate as the input vector. Written here in that mean-field form on the
      // rate EMAs this creature already keeps, and normalised by |x|^2 so the
      // step size is not a new free constant.
      //
      // What it is normalised TO is the one place this could have gone quietly
      // wrong. A threshold step of dθ is NOT worth a drive step of −dθ: the
      // membrane integrates, v += leak_alpha * (v_rest − v) + drive, so a
      // steady drive d holds v at v_rest + d / leak_alpha and a drive change is
      // worth leak_alpha times as much as a threshold change. At a 20 ms leak
      // and a 1 ms tick that is a factor of twenty, so matching the two step
      // sizes naively would have made ISP twenty times weaker than the
      // mechanism it is quoted against — a mechanism that reads as too slow to
      // matter and is really just mis-scaled. leak_alpha_[i] is the conversion,
      // and it is per neuron because the leak is.
      //
      // Inhibitory afferents only. That is what separates this from synaptic
      // scaling below, which multiplies the *whole* afferent set and so
      // attenuates the input that caused the error together with every input
      // that did not — and, being multiplicative on excitation, erases what
      // reward wrote. Nothing here touches an excitatory weight.
      if (isp_step > kZero && in_count_[i] > 0) {
        const Scalar err = rate_ema_[i] - target_rate_[i];
        if (err != kZero) {
          // The equivalent-drive step: one pass moves this neuron's steady-state
          // membrane by what one pass of IP moves its threshold.
          const Scalar equiv = isp_step * leak_alpha_[i];
          const uint32_t ibase = syn_base_[i];
          Scalar denom = kZero;
          for (uint32_t s = 0; s < in_count_[i]; ++s) {
            const uint32_t syn = syn_in_[ibase + s];
            const uint32_t src = syn_source_[syn];
            if (!is_inhib_[src] || dead_[src]) continue;
            const Scalar x = rate_ema_[src] / spike_rate_unit_;
            denom += x * x;
          }
          // No inhibitory afferent is firing: there is nothing for the rule to
          // act on, and the neuron is left to IP. A silent inhibitory pool is
          // not an error — it is what a fresh module looks like before its own
          // interneurons have anything to say.
          if (denom > kZero) {
            const Scalar step = -equiv * err / denom;
            for (uint32_t s = 0; s < in_count_[i]; ++s) {
              const uint32_t syn = syn_in_[ibase + s];
              const uint32_t src = syn_source_[syn];
              if (!is_inhib_[src] || dead_[src]) continue;
              const Scalar x = rate_ema_[src] / spike_rate_unit_;
              // An inhibitory weight lives in [-ceiling, 0]: the sign law is
              // the same one R-STDP obeys, so this cannot turn an interneuron
              // excitatory however hard the rule pushes.
              syn_weight_[syn] =
                  clampf(syn_weight_[syn] + step * x, -weight_ceiling(src), kZero);
            }
          }
        }
      }

      if (syn_scale <= kZero) continue;  // scaling off: skip the afferent sweep

      // Synaptic scaling: keep total incoming |w| inside a band around the
      // birth setpoint, multiplicatively, so relative strengths — which is
      // where the learning lives — survive the correction.
      //
      // The band is the whole point. Pulling toward an exact setpoint
      // regulates precisely the quantity that reward-modulated learning moves,
      // and it regulates it faster than reward can change it, so the creature
      // ends up unable to learn anything that shows up as a change in drive.
      // Bounding it instead stops runaway without having an opinion about
      // anything inside the bounds.
      const Scalar target = w_in_target_[i];
      if (target <= kZero || in_count_[i] == 0) continue;
      const uint32_t base = syn_base_[i];
      Scalar sum = kZero;
      for (uint32_t s = 0; s < in_count_[i]; ++s) {
        sum += absf(syn_weight_[syn_in_[base + s]]);
      }
      if (sum <= kZero) continue;

      const Scalar hi_bound = target * band;
      const Scalar lo_bound = target / band;
      Scalar bound;
      if (sum > hi_bound) bound = hi_bound;
      else if (sum < lo_bound) bound = lo_bound;
      else continue;  // inside the band: leave learning alone

      const Scalar factor = clampf(kOne + scaling * (bound / sum - kOne),
                                   Scalar(0.5), Scalar(2));
      for (uint32_t s = 0; s < in_count_[i]; ++s) {
        const uint32_t syn = syn_in_[base + s];
        // Scaling multiplies by a positive factor, so the sign is safe; only
        // the magnitude bound has to be re-imposed.
        const Scalar ceiling = weight_ceiling(syn_source_[syn]);
        syn_weight_[syn] = clampf(syn_weight_[syn] * factor, -ceiling, ceiling);
      }
    }
  }
}

// --- M4: myelination (§3.5) ------------------------------------------------
//
// How consolidated an edge is, in [0, 1). A saturating hyperbola of traffic
// rather than an exponential: monotone, cheap, no transcendental in a pass over
// the whole synapse pool, and — the property §3.5 actually asks for — it runs
// backwards on its own as traffic decays. Nothing has to remember that an edge
// was once busy.
//
// Traffic settles near (presynaptic rate in Hz) x (traffic_tau in seconds), so
// traffic_half is quoted in those units and says which axons count as busy.
Scalar Network::myelination(uint32_t syn) const {
  const Scalar t = syn_traffic_[syn];
  const Scalar half = Scalar(dna_.header().consolidate.traffic_half);
  return t / (t + half);
}

void Network::myelinate() {
  const DnaConsolidate& c = dna_.header().consolidate;
  const Scalar floor_frac = Scalar(c.delay_floor_frac);
  const Scalar span = kOne - floor_frac;
  const bool move_delays = floor_frac < kOne;  // at 1.0 the genome disables it
  const Scalar eta_floor = Scalar(c.eta_floor_frac);
  const Scalar eta_span = kOne - eta_floor;

  // The mean per-edge learning rate is accumulated here rather than computed
  // on demand. It is a whole-pool statistic and the panel asks for it thirty
  // times a second, which would cost more than the plasticity pass that
  // actually uses the number; this pass is already walking every synapse.
  Scalar plastic_sum = kZero;
  uint32_t counted = 0;

  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      if (dead_[i]) continue;
      const uint32_t base = syn_base_[i];
      for (uint32_t s = 0; s < syn_count_[i]; ++s) {
        const uint32_t syn = base + s;
        const Scalar m_frac = myelination(syn);
        plastic_sum += eta_floor + eta_span * (kOne - m_frac);
        ++counted;
        if (!move_delays) continue;
        // Recomputed from the birth delay every pass rather than nudged, so
        // the delay is a pure function of current traffic and reverting costs
        // nothing extra.
        Scalar ticks = Scalar(syn_delay0_[syn]) * (kOne - span * m_frac) + Scalar(0.5);
        uint32_t d = uint32_t(ticks);
        // The one-tick floor is not a tuning choice: a zero-tick delay delivers
        // into the slot step() is draining and the spike disappears.
        if (d < 1) d = 1;
        if (d > delay_slots_ - 1) d = delay_slots_ - 1;
        syn_delay_[syn] = uint16_t(d);
      }
    }
  }
  mean_plasticity_ = counted ? plastic_sum / Scalar(counted) : kOne;
}

Scalar Network::mean_plasticity() const { return mean_plasticity_; }

// --- M4: growth (§3.4) -----------------------------------------------------

// Growth is confined to association modules, and this is a structural fact
// rather than a policy: every transducer reads its module by slicing the live
// range [begin, begin+count) into equal contiguous pieces, one per mel channel,
// retinal feature, caregiver action or motor group. Changing `count` moves
// every slice boundary at once, so growing the cochlea by one neuron
// renumbers all twenty-four channels and every weight downstream of them is
// suddenly about the wrong frequency. That is a catastrophic-forgetting event
// caused by the mechanism meant to add capacity.
//
// The body plan agrees: a cochlea has as many channels as it has, and the
// number of vocal-tract parameters is the shape of the synthesiser. What a
// creature can grow is association.
//
// Visual cortex is excluded for a second, different reason, and it is worth
// keeping separate from the first. Its afferents are a *map* — every neuron's
// receptive field is derived from where it sits (see wire_projection_gabor) —
// and growth wires a new neuron to its local neighbours only. A neuron
// inserted into V1 would therefore have a position in the map, iso-orientation
// neighbours, and no retina: it would sit in the visual field seeing nothing.
// Growing a structured map means growing the structure, which is a different
// mechanism from the one §3.4 describes.
bool Network::growable(uint32_t m) const {
  if (m >= module_count_) return false;
  return dna_.module(m).role == uint32_t(ModuleRole::kAssociation);
}

bool Network::below_cap(uint32_t m) const {
  if (m >= module_count_) return false;
  const ModuleState& ms = modules_[m];
  // A tombstoned slot is room: growth reuses it before extending the module.
  return ms.live() < ms.capacity;
}

// §3.4's second condition. Firing rate alone would call a merely loud module
// saturated; a module with weight headroom can still learn what it needs
// without more neurons, and growing it would hide that fact rather than fix it.
bool Network::saturated(uint32_t m) const {
  if (m >= module_count_) return false;
  const ModuleState& ms = modules_[m];
  if (ms.live() == 0) return false;
  const DnaGrowth& g = dna_.header().growth;
  if (ms.mean_rate < Scalar(g.saturation_rate_hz)) return false;

  const Scalar w_max = Scalar(dna_.header().homeo.w_max);
  const Scalar mean_w = mean_in_weight(m);
  if (mean_w <= kZero) return false;
  return mean_w >= Scalar(g.saturation_weight) * w_max;
}

Scalar Network::mean_in_weight(uint32_t m) const {
  if (m >= module_count_) return kZero;
  const ModuleState& ms = modules_[m];
  Scalar sum = kZero;
  uint32_t counted = 0;
  for (uint32_t k = 0; k < ms.count; ++k) {
    const uint32_t j = ms.begin + k;
    if (dead_[j]) continue;
    const uint32_t base = syn_base_[j];
    for (uint32_t s = 0; s < in_count_[j]; ++s) {
      sum += absf(syn_weight_[syn_in_[base + s]]);
      ++counted;
    }
  }
  return counted ? sum / Scalar(counted) : kZero;
}

Scalar Network::in_weight_fill(uint32_t m, Scalar frac) const {
  if (m >= module_count_) return kZero;
  const ModuleState& ms = modules_[m];
  uint32_t at_ceiling = 0, counted = 0;
  for (uint32_t k = 0; k < ms.count; ++k) {
    const uint32_t j = ms.begin + k;
    if (dead_[j]) continue;
    const uint32_t base = syn_base_[j];
    for (uint32_t s = 0; s < in_count_[j]; ++s) {
      const uint32_t syn = syn_in_[base + s];
      // Each edge against its own ceiling, exactly as synaptic scaling clamps
      // it. An inhibitory synapse's bound is w_max * inhib_gain — measuring it
      // against the excitatory ceiling would call every inhibitory edge in the
      // module far from a bound it has already reached.
      if (absf(syn_weight_[syn]) >= frac * weight_ceiling(syn_source_[syn])) ++at_ceiling;
      ++counted;
    }
  }
  return counted ? Scalar(at_ceiling) / Scalar(counted) : kZero;
}

// How badly this neuron is failing to keep up: how far its rate sits above its
// homeostatic setpoint, plus how full its incoming weights are. This is the
// "error" whose highest region §3.4 places new neurons in, and it is the only
// error the network can see locally — the critic's prediction error is one
// number for the whole brain and has no address.
Scalar Network::pressure(uint32_t i) const {
  if (dead_[i]) return kZero;
  const Scalar target = target_rate_[i] > kZero ? target_rate_[i] : kOne;
  Scalar excess = (rate_ema_[i] - target_rate_[i]) / target;
  if (excess < kZero) excess = kZero;

  const Scalar w_max = Scalar(dna_.header().homeo.w_max);
  Scalar fill = kZero;
  if (in_count_[i] > 0 && w_max > kZero) {
    Scalar sum = kZero;
    const uint32_t base = syn_base_[i];
    for (uint32_t s = 0; s < in_count_[i]; ++s) {
      sum += absf(syn_weight_[syn_in_[base + s]]);
    }
    fill = sum / (Scalar(in_count_[i]) * w_max);
  }
  return excess + fill;
}

// A free slot in the module: a tombstone first, then the unused tail. Returns
// capacity_ when the module is full, which below_cap() has normally ruled out
// already.
uint32_t Network::claim_slot(uint32_t m) {
  ModuleState& ms = modules_[m];
  for (uint32_t k = 0; k < ms.count; ++k) {
    const uint32_t i = ms.begin + k;
    if (dead_[i]) {
      dead_[i] = 0;
      --ms.dead;
      return i;
    }
  }
  if (ms.count < ms.capacity) {
    const uint32_t i = ms.begin + ms.count;
    ++ms.count;
    return i;
  }
  return capacity_;
}

void Network::init_neuron(uint32_t i, uint32_t m, Scalar x, Scalar y, Scalar z) {
  const DnaModule& dm = dna_.module(m);
  module_of_[i] = uint8_t(m);
  v_rest_[i] = Scalar(dm.v_rest);
  v_[i] = Scalar(dm.v_rest);
  // Born at the module's genome threshold rather than at its neighbours'
  // current one. Intrinsic plasticity will move it within seconds, and
  // inheriting an adapted threshold would import the saturation this neuron
  // was grown to relieve. v71 keeps that: the spread below is around the GENOME
  // value, not around what the neighbours have drifted to.
  //
  // DNA v71. A grown neuron draws its own spread, or growth would leave the one
  // population in the creature that is still homogeneous — and association is
  // exactly where `stageprobe` put the bottleneck. Same private, per-neuron stream
  // as at birth, so this consumes nothing from `rng_` and a grown neuron gets the
  // same constants whenever in the creature's life it happens to be grown.
  threshold_[i] = het_scaled(dna_.header().seed, i, Scalar(dm.threshold),
                             Scalar(dm.threshold_sigma),
                             Scalar(dna_.header().homeo.threshold_min),
                             Scalar(dna_.header().homeo.threshold_max), 0u);
  target_rate_[i] = Scalar(dm.target_rate_hz);
  noise_amp_[i] = Scalar(dm.noise_amp);
  const Scalar grown_leak_tau = het_scaled(dna_.header().seed, i, Scalar(dm.leak_tau_ms),
                                           Scalar(dm.leak_tau_sigma),
                                           Scalar(1e-3), Scalar(1e6), 1u);
  leak_alpha_[i] = clampf(dt_ms_ / grown_leak_tau, kZero, kOne);
  // DNA v72. A grown neuron starts at its genome leak with nothing learned, for the
  // same reason it starts at the genome threshold: inheriting a neighbour's adapted
  // value would import the saturation it was grown to relieve.
  leak_alpha0_[i] = leak_alpha_[i];
  leak_log_[i] = kZero;
  leak_jit_[i] = kZero;
  // DNA v73. A grown neuron draws its own refractory period from its own index,
  // for the same reason it draws its own threshold: the spread is a property of
  // the neuron, so capacity added in M4 has to be heterogeneous too or growth
  // would quietly dilute the manipulation.
  refrac_ticks_[i] = uint16_t(het_scaled(dna_.header().seed, i,
                                         Scalar(dm.refractory_ms),
                                         Scalar(dm.refractory_sigma), dt_ms_,
                                         Scalar(1e4), 2u) / dt_ms_ + Scalar(0.5));
  pos_x_[i] = clampf(x, kZero, Scalar(dm.extent[0]));
  pos_y_[i] = clampf(y, kZero, Scalar(dm.extent[1]));
  pos_z_[i] = clampf(z, kZero, Scalar(dm.extent[2]));
  // Drawn from the module's own inhibitory fraction, so growth preserves the
  // E/I balance the body plan specifies instead of quietly making the module
  // more excitatory every time it grows.
  is_inhib_[i] = rng_->chance(Scalar(dm.inhib_fraction)) ? 1 : 0;
  // Born believing it is already at its setpoint. Starting the rate estimate at
  // zero would have the first homeostasis pass read a silent neuron and drive
  // its threshold to the floor, and the new neuron would spend its first
  // minute as a noise generator rather than as capacity.
  rate_ema_[i] = Scalar(dm.target_rate_hz);
  if (ctx_feat_) ctx_feat_[i] = Scalar(dm.target_rate_hz);  // probe 2 mirrors every write
  if (!ctx_listen_.empty()) ctx_listen_[i] = Scalar(dm.target_rate_hz);  // and probe 33
  rate_fast_[i] = kZero;
  trace_pre_[i] = kZero;
  trace_post_[i] = kZero;
  w_in_target_[i] = kZero;
  w_in_struct_[i] = kZero;
  refrac_until_[i] = 0;
  adapt_[i] = kZero;  // DNA v56: a recycled neuron inherits no fatigue
  last_spike_[i] = 0;
  if (any_stp_) prev_spike_[i] = 0;
  if (any_burst_) {
    if (meta_m1_) { meta_m1_[i] = kZero; meta_m2_[i] = kZero; }
    if (meta_slow_) meta_slow_[i] = kZero;
    if (bias_bank_) {
      for (uint32_t c = 0; c < ctx_slots_; ++c) bias_bank_[size_t(i) * ctx_slots_ + c] = kZero;
    }
    if (gain_ctx_ && i == 0) {
      for (uint32_t x = 0; x < ctx_slots_ * kVocalGroups; ++x) gain_ctx_[x] = kZero;
    }
    if (meta_slow_ctx_) {
      for (uint32_t c = 0; c < ctx_slots_; ++c) meta_slow_ctx_[size_t(i) * ctx_slots_ + c] = kZero;
    }
    if (ctx_ubar_) ctx_ubar_[i] = kZero;  // probe 11: a recycled neuron starts at no mean
    if (ctx_eb_term_) {  // probe 16: a recycled neuron leaves the pooled sums, no evidence
      ctx_eb_num_ -= ctx_eb_term_[size_t(i) * 2];
      ctx_eb_den_ -= ctx_eb_term_[size_t(i) * 2 + 1];
      ctx_eb_term_[size_t(i) * 2] = ctx_eb_term_[size_t(i) * 2 + 1] = 0.0;
      for (uint32_t k = 0; k < 2 * ctx_slots_; ++k) {
        ctx_eb_sum_[size_t(i) * 2 * ctx_slots_ + k] = 0.0;
        ctx_eb_cnt_[size_t(i) * 2 * ctx_slots_ + k] = 0;
      }
      ctx_eb_seen_[i] = 0;
    }
    burst_rate_[i] = kZero;
    burst_base_[i] = kZero;
  }
  // DNA v25: born with a quiet tuft and no plateau in progress. Unlike the
  // rate estimate above there is nothing to flatter here — a plateau is an
  // event, and inheriting one would amplify the new neuron's first inputs for
  // no reason at all.
  v_apical_[i] = kZero;
  plateau_until_[i] = 0;
  syn_count_[i] = 0;
  in_count_[i] = 0;
  dead_[i] = 0;
}

// One edge of a grown neuron. Checks *both* caps: the source's outgoing slice
// and the target's reverse slice. A synapse whose reverse entry does not fit
// is worse than no synapse at all — it would depress under STDP and could
// never potentiate, so growth would be adding a one-way ratchet toward
// silence.
bool Network::connect_grown(uint32_t src, uint32_t dst, Scalar weight, Scalar distance) {
  if (syn_count_[src] >= syn_cap_[src]) return false;
  if (in_count_[dst] >= syn_cap_[dst]) return false;

  const Scalar velocity = Scalar(dna_.header().sim.conduction_velocity);
  const uint16_t delay = delay_ticks(distance / velocity);
  if (!add_synapse(src, dst, weight, delay)) return false;

  const uint32_t syn = syn_base_[src] + syn_count_[src] - 1;
  syn_in_[syn_base_[dst] + in_count_[dst]] = syn;
  ++in_count_[dst];
  // Scaling's setpoint is the total incoming weight this neuron is entitled
  // to. Without this the new synapse reads as excess drive and the very next
  // homeostasis pass shrinks the whole afferent set to make room for it —
  // growth would arrive already being undone.
  w_in_target_[dst] += absf(weight);
  w_in_struct_[dst] += absf(weight);
  return true;
}

uint32_t Network::grow(uint32_t m, uint32_t k) {
  if (!growable(m) || k == 0) return 0;
  ModuleState& ms = modules_[m];
  const DnaModule& dm = dna_.module(m);
  const DnaGrowth& g = dna_.header().growth;
  const Scalar radius = Scalar(dm.conn_radius);
  const Scalar inv_radius = kOne / radius;

  // Where the error is worst: the peak-pressure neuron, then the
  // pressure-weighted centroid of its neighbourhood. The peak alone would be
  // one neuron's noise; a centroid over the whole module would always be the
  // middle of the module and would carry no information at all.
  uint32_t peak = capacity_;
  Scalar peak_pressure = kZero;
  for (uint32_t a = 0; a < ms.count; ++a) {
    const uint32_t i = ms.begin + a;
    if (dead_[i]) continue;
    const Scalar p = pressure(i);
    if (peak == capacity_ || p > peak_pressure) {
      peak = i;
      peak_pressure = p;
    }
  }
  if (peak == capacity_) return 0;

  Scalar cx = pos_x_[peak], cy = pos_y_[peak], cz = pos_z_[peak];
  {
    Scalar wsum = kZero, sx = kZero, sy = kZero, sz = kZero;
    for (uint32_t a = 0; a < ms.count; ++a) {
      const uint32_t i = ms.begin + a;
      if (dead_[i]) continue;
      const Scalar dx = pos_x_[i] - pos_x_[peak];
      const Scalar dy = pos_y_[i] - pos_y_[peak];
      const Scalar dz = pos_z_[i] - pos_z_[peak];
      if (dx * dx + dy * dy + dz * dz >= radius * radius) continue;
      const Scalar p = pressure(i);
      if (p <= kZero) continue;
      wsum += p;
      sx += p * pos_x_[i];
      sy += p * pos_y_[i];
      sz += p * pos_z_[i];
    }
    if (wsum > kZero) {
      cx = sx / wsum;
      cy = sy / wsum;
      cz = sz / wsum;
    }
  }

  uint32_t grown = 0;
  for (uint32_t n = 0; n < k; ++n) {
    if (!below_cap(m)) break;
    const uint32_t i = claim_slot(m);
    if (i >= capacity_) break;

    // Scattered within a quarter-radius of the centroid rather than stacked on
    // it: k neurons at one point would all see the same neighbours at the same
    // distance and be exact duplicates, which is k times one neuron's capacity.
    const Scalar spread = radius * Scalar(0.25);
    init_neuron(i, m, cx + spread * rng_->signed_uniform(),
                cy + spread * rng_->signed_uniform(),
                cz + spread * rng_->signed_uniform());

    // Wired to local neighbours with small random weights, both directions:
    // a neuron with only outputs has nothing to say and one with only inputs
    // says nothing.
    for (uint32_t a = 0; a < ms.count; ++a) {
      const uint32_t j = ms.begin + a;
      if (j == i || dead_[j]) continue;
      const Scalar dx = pos_x_[i] - pos_x_[j];
      const Scalar dy = pos_y_[i] - pos_y_[j];
      const Scalar dz = pos_z_[i] - pos_z_[j];
      const Scalar d2 = dx * dx + dy * dy + dz * dz;
      if (d2 >= radius * radius) continue;
      const Scalar d = sqrtf(d2);
      const Scalar p = Scalar(dm.conn_density) * (kOne - d * inv_radius);

      if (rng_->chance(p)) {
        Scalar w = Scalar(g.new_weight) * (kOne + Scalar(0.3) * rng_->normal());
        if (w < kZero) w = kZero;
        if (is_inhib_[i]) w = -w * Scalar(dm.inhib_gain);
        connect_grown(i, j, w, d);
      }
      if (rng_->chance(p)) {
        Scalar w = Scalar(g.new_weight) * (kOne + Scalar(0.3) * rng_->normal());
        if (w < kZero) w = kZero;
        if (is_inhib_[j]) w = -w * Scalar(dm.inhib_gain);
        connect_grown(j, i, w, d);
      }
    }
    ++grown;
  }

  if (grown > 0) {
    ++structural_.growth_events;
    structural_.neurons_grown += grown;
    structural_.last_growth_tick = tick_;
  }
  return grown;
}

// --- M4: sleep consolidation (§3.6) ----------------------------------------

// Weak *and* idle. Both halves matter: a strong synapse that has been quiet is
// a memory waiting for its cue, and a busy synapse that happens to be weak is
// carrying traffic. Only an edge that is both is genuinely unused.
uint32_t Network::prune_synapses() {
  const DnaConsolidate& c = dna_.header().consolidate;
  const Scalar w_floor = Scalar(c.prune_weight);
  const Scalar t_floor = Scalar(c.prune_traffic);
  uint32_t pruned = 0;
  competed_out_ = 0;

  // DNA v38. What each target neuron's afferents look like as a population,
  // computed before anything is removed so that every synapse is judged
  // against the same distribution — pruning as we go would let a synapse late
  // in a neuron's list compete against a mean its own removed neighbours had
  // already lowered.
  if (prune_compete_ > kZero) {
    for (uint32_t i = 0; i < capacity_; ++i) {
      in_mean_[i] = kZero;
      if (dead_[i]) continue;
      const uint32_t n_in = in_count_[i];
      if (n_in == 0) continue;
      const uint32_t base_in = syn_base_[i];
      Scalar sum = kZero;
      for (uint32_t s = 0; s < n_in; ++s) sum += absf(syn_weight_[syn_in_[base_in + s]]);
      in_mean_[i] = sum / Scalar(n_in);
    }
  }

  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      const uint32_t base = syn_base_[i];
      uint32_t keep = 0;
      for (uint32_t s = 0; s < syn_count_[i]; ++s) {
        const uint32_t syn = base + s;
        const uint32_t dst = syn_target_[syn];
        const bool doomed = !dead_[i] && absf(syn_weight_[syn]) < w_floor &&
                            syn_traffic_[syn] < t_floor;
        // DNA v38. The competitive test, and the missing traffic condition is
        // the whole mechanism: development removes the synapse that lost to
        // its neighbours on the same cell, not the one that fell silent. It is
        // judged against the pre-pass mean, and only where there are enough
        // afferents for a mean to mean anything.
        bool outcompeted = false;
        if (prune_compete_ > kZero && !dead_[i] && !dead_[dst] &&
            in_count_[dst] >= prune_compete_min_in_) {
          outcompeted = absf(syn_weight_[syn]) < prune_compete_ * in_mean_[dst];
          if (outcompeted && !doomed) ++competed_out_;
        }
        if (doomed || outcompeted || dead_[dst]) {
          // The setpoint follows the structure. Leaving it alone would make
          // scaling treat the removed weight as a deficit and boost the
          // survivors to replace it, which is redistribution, not pruning.
          w_in_target_[dst] -= absf(syn_weight_[syn]);
          if (w_in_target_[dst] < kZero) w_in_target_[dst] = kZero;
          w_in_struct_[dst] -= absf(syn_weight_[syn]);
          if (w_in_struct_[dst] < kZero) w_in_struct_[dst] = kZero;
          ++pruned;
          continue;
        }
        // Compact in place: survivors slide down into the vacated slots, which
        // is why every reverse entry has to be rebuilt afterwards.
        const uint32_t into = base + keep;
        if (into != syn) {
          syn_target_[into] = syn_target_[syn];
          syn_source_[into] = syn_source_[syn];
          syn_weight_[into] = syn_weight_[syn];
          syn_elig_[into] = syn_elig_[syn];
          // DNA v16's baseline moves with the synapse it belongs to. It did not
          // until 2026-08-23: a survivor sliding down a slot kept whatever
          // baseline the *pruned* synapse had accumulated, and reward then
          // cashed its trace against another edge's history.
          //
          // Two things kept it alive. It needs a sleep prune, so nothing under
          // ~1.04M ticks can reach it — and `elig_baseline_tau_ms` is 0 in the
          // shipped genome, which leaves this array all zeroes, so on the
          // creature everyone runs the bug copies 0 over 0. The pinned hash
          // does not move. On a genome with v16 switched on it does, at 1.8M
          // ticks: 41d3a15bdb42cb47 -> b163ef30730320f1. That pair is the whole
          // evidence the fix is a fix and not a no-op.
          syn_elig_mean_[into] = syn_elig_mean_[syn];
          syn_traffic_[into] = syn_traffic_[syn];
          syn_delay_[into] = syn_delay_[syn];
          syn_delay0_[into] = syn_delay0_[syn];
          if (any_stp_) {
            syn_res_[into] = syn_res_[syn];
            syn_use_[into] = syn_use_[syn];
          }
        }
        ++keep;
      }
      syn_count_[i] = uint16_t(keep);
    }
  }
  return pruned;
}

// §3.4: "Neurons left with no surviving connections are removed." Read
// strictly — a neuron with an input but no output, or an output but no input,
// still has a connection and is left alone. Only one that is completely
// disconnected is a neuron the brain is paying for and not using.
uint32_t Network::prune_neurons() {
  uint32_t pruned = 0;
  for (uint32_t m = 0; m < module_count_; ++m) {
    // The same reason growth is confined to association modules: a transducer's
    // neuron indices are its channel map, and tombstoning one deletes part of a
    // mel channel or a motor group rather than an unused neuron.
    if (!growable(m)) continue;
    ModuleState& ms = modules_[m];
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      if (dead_[i]) continue;
      if (syn_count_[i] != 0 || in_count_[i] != 0) continue;
      dead_[i] = 1;
      ++ms.dead;
      w_in_target_[i] = kZero;
      w_in_struct_[i] = kZero;
      rate_ema_[i] = kZero;
      if (ctx_feat_) ctx_feat_[i] = kZero;  // probe 2 mirrors every write
      if (!ctx_listen_.empty()) ctx_listen_[i] = kZero;  // and probe 33
      rate_fast_[i] = kZero;
      v_[i] = v_rest_[i];
      ++pruned;
    }
  }
  return pruned;
}

void Network::consolidate() {
  const DnaConsolidate& c = dna_.header().consolidate;
  if (!c.enabled) return;

  // Synaptic downscaling first, and this order is the mechanism, not a
  // preference. Downscaling is what makes the prune threshold selective:
  // multiply everything by 0.98 and the edges that survive are the ones
  // reward and traffic have been holding up, while everything coasting on its
  // birth weight drifts under the floor. Pruning without it deletes whatever
  // happened to start small.
  if (c.downscale < kOne) {
    // The setpoint comes down with the weights, or synaptic scaling simply
    // undoes the whole pass over the following few seconds — but only as far
    // as the structural floor, or the multiplier compounds over every sleep of
    // a long life and nothing awake ever puts the weight back.
    for (uint32_t m = 0; m < module_count_; ++m) {
      const ModuleState& ms = modules_[m];
      for (uint32_t k = 0; k < ms.count; ++k) {
        const uint32_t j = ms.begin + k;
        if (dead_[j]) continue;
        const Scalar floor = Scalar(c.downscale_floor) * w_in_struct_[j];
        const Scalar want = w_in_target_[j] * Scalar(c.downscale);
        w_in_target_[j] = want < floor ? floor : want;
      }
    }
    // Weights are scaled by the factor their *target* actually received, so a
    // neuron sitting on the floor stops being downscaled instead of drifting
    // away from a setpoint scaling would then have to drag it back to.
    for (uint32_t m = 0; m < module_count_; ++m) {
      const ModuleState& ms = modules_[m];
      for (uint32_t k = 0; k < ms.count; ++k) {
        const uint32_t j = ms.begin + k;
        if (dead_[j]) continue;
        const Scalar floor = Scalar(c.downscale_floor) * w_in_struct_[j];
        if (w_in_target_[j] <= floor) continue;  // already at the floor
        const uint32_t base = syn_base_[j];
        for (uint32_t s = 0; s < in_count_[j]; ++s) {
          syn_weight_[syn_in_[base + s]] *= Scalar(c.downscale);
        }
      }
    }
  }

  const uint32_t syn_pruned = prune_synapses();
  rebuild_reverse_index();
  // Only after the reverse index is current: "no surviving connections" is a
  // statement about in_count_, and in_count_ is meaningless until it has been
  // rebuilt from the compacted pool. A neuron is only ever tombstoned once it
  // is completely disconnected, so it has no outgoing synapses left to clean up
  // and no second pass is needed.
  const uint32_t cells_pruned = prune_neurons();

  structural_.synapses_pruned += syn_pruned;
  structural_.neurons_pruned += cells_pruned;
  ++structural_.consolidations;
  if (syn_pruned > 0 || cells_pruned > 0) structural_.last_prune_tick = tick_;
}

uint32_t Network::live_neurons() const {
  uint32_t total = 0;
  for (uint32_t m = 0; m < module_count_; ++m) total += modules_[m].live();
  return total;
}

uint32_t Network::live_synapses() const {
  uint32_t total = 0;
  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    for (uint32_t k = 0; k < ms.count; ++k) {
      if (dead_[ms.begin + k]) continue;
      total += syn_count_[ms.begin + k];
    }
  }
  return total;
}

// Walks presynaptic neurons in the source module in index order and their
// synapse slots in slot order, so the n-th index returned is the same synapse
// on every call. Dead neurons are skipped, which is safe for the comparison
// this exists for: a neuron pruned between two calls would shift every index
// after it, but pruning only happens during consolidation and nothing samples
// a tract across a sleep.
uint32_t Network::tract_synapses(uint32_t src_module, uint32_t dst_module, uint32_t* out,
                                 uint32_t max) const {
  if (src_module >= module_count_ || dst_module >= module_count_) return 0;
  const ModuleState& src = modules_[src_module];
  uint32_t found = 0;
  for (uint32_t k = 0; k < src.count; ++k) {
    const uint32_t i = src.begin + k;
    if (dead_[i]) continue;
    const uint32_t base = syn_base_[i];
    const uint32_t n = syn_count_[i];
    for (uint32_t s = 0; s < n; ++s) {
      const uint32_t syn = base + s;
      if (module_of_[syn_target_[syn]] != dst_module) continue;
      if (out != nullptr && found < max) out[found] = syn;
      ++found;
    }
  }
  return found;
}

Telemetry Network::telemetry() const {
  Telemetry t;
  t.tick = tick_;
  t.total_spikes = spike_count_;
  t.live_neurons = live_neurons();
  t.live_synapses = live_synapses();
  t.last_reward = last_reward_;

  Scalar rate_sum = kZero;
  uint32_t counted = 0;
  Scalar w_sum = kZero;
  Scalar e_sum = kZero;
  uint32_t syn_counted = 0;
  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    rate_sum += ms.mean_rate * Scalar(ms.live());
    counted += ms.live();
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      if (dead_[i]) continue;
      const uint32_t base = syn_base_[i];
      for (uint32_t s = 0; s < syn_count_[i]; ++s) {
        w_sum += absf(syn_weight_[base + s]);
        e_sum += absf(syn_elig_[base + s]);
        ++syn_counted;
      }
    }
  }
  t.mean_rate_hz = counted ? rate_sum / Scalar(counted) : kZero;
  t.mean_weight = syn_counted ? w_sum / Scalar(syn_counted) : kZero;
  t.mean_eligibility = syn_counted ? e_sum / Scalar(syn_counted) : kZero;
  return t;
}

Scalar Network::stp_gain(uint32_t src, uint32_t dst) const {
  if (!any_stp_ || src >= kMaxModules || dst >= kMaxModules) return kOne;
  const int8_t id = stp_id_[src][dst];
  if (id < 0) return kOne;
  const ModuleState& ms = modules_[src];
  Scalar sum = kZero;
  uint32_t counted = 0;
  for (uint32_t k = 0; k < ms.count; ++k) {
    const uint32_t i = ms.begin + k;
    if (dead_[i]) continue;
    const uint32_t base = syn_base_[i];
    for (uint32_t j = 0; j < syn_count_[i]; ++j) {
      const uint32_t syn = base + j;
      if (module_of_[syn_target_[syn]] != dst) continue;
      // u is 0 only on a synapse that has never transmitted — every release
      // leaves it at U or above — and such a synapse is rested, not silent.
      // Reporting its stored 0 as a gain would make a quiet tract read as a
      // fully depleted one, which is the opposite reading.
      const Scalar u = syn_use_[syn];
      sum += u > kZero ? u * syn_res_[syn] * stp_inv_u_[id] : kOne;
      ++counted;
    }
  }
  return counted ? sum / Scalar(counted) : kOne;
}

Scalar Network::mean_in_weight_of(uint32_t neuron) const {
  const uint32_t n_in = in_count_[neuron];
  if (n_in == 0 || dead_[neuron]) return kZero;
  const uint32_t base = syn_base_[neuron];
  Scalar sum = kZero;
  for (uint32_t s = 0; s < n_in; ++s) sum += absf(syn_weight_[syn_in_[base + s]]);
  return sum / Scalar(n_in);
}

Scalar Network::mean_apical(uint32_t module) const {
  if (!any_apical_) return kZero;
  const ModuleState& ms = modules_[module];
  Scalar sum = kZero;
  uint32_t counted = 0;
  for (uint32_t k = 0; k < ms.count; ++k) {
    const uint32_t i = ms.begin + k;
    if (dead_[i]) continue;
    sum += absf(v_apical_[i]);
    ++counted;
  }
  return counted ? sum / Scalar(counted) : kZero;
}

Scalar Network::mean_ffi_weight(uint32_t module) const {
  const ModuleState& ms = modules_[module];
  Scalar sum = kZero;
  uint32_t counted = 0;
  for (uint32_t k = 0; k < ms.count; ++k) {
    const uint32_t i = ms.begin + k;
    if (dead_[i]) continue;
    sum += ffi_w_[i];
    ++counted;
  }
  return counted ? sum / Scalar(counted) : kZero;
}

Scalar Network::mean_eligibility(uint32_t module) const {
  Scalar sum = kZero;
  uint32_t counted = 0;
  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      if (dead_[i]) continue;
      const uint32_t base = syn_base_[i];
      for (uint32_t j = 0; j < syn_count_[i]; ++j) {
        const uint32_t syn = base + j;
        if (module_of_[syn_target_[syn]] != module) continue;
        sum += absf(syn_elig_[syn]);
        ++counted;
      }
    }
  }
  return counted ? sum / Scalar(counted) : kZero;
}

uint64_t Network::state_hash() const {
  uint64_t h = 0xCBF29CE484222325ULL;
  hash_bytes(h, &tick_, sizeof(tick_));
  for (uint32_t m = 0; m < module_count_; ++m) {
    const ModuleState& ms = modules_[m];
    // Structure is part of the state G1 checks. Two brains that agree on every
    // weight but disagree about how many neurons they have are not the same
    // brain, and with M4 that is now a difference the same genome and the same
    // journal are supposed to make impossible.
    hash_bytes(h, &ms.count, sizeof(ms.count));
    hash_bytes(h, &ms.dead, sizeof(ms.dead));
    for (uint32_t k = 0; k < ms.count; ++k) {
      const uint32_t i = ms.begin + k;
      hash_bytes(h, &dead_[i], sizeof(dead_[i]));
      if (dead_[i]) continue;
      hash_scalar(h, v_[i]);
      hash_scalar(h, threshold_[i]);
      hash_scalar(h, rate_ema_[i]);
      // DNA v37. The burst trace is what plasticity reads, so a resumed
      // creature has to agree about it. Hashed only when a genome has a burst
      // code, so a creature without one keeps its pre-v37 hash.
      if (any_burst_) hash_scalar(h, burst_rate_[i]);
      // DNA v41. The moments gate plasticity, so a resumed creature has to
      // agree about them; hashed only when a genome actually keeps them.
      if (meta_slow_) hash_scalar(h, meta_slow_[i]);
      // Gated on `bank_used_`, not on the pointer: hashing a zero array would
      // move every pinned context hash on file while changing nothing the
      // creature does. Once something has been banked the state is live and it
      // is covered.
      // Gated on the mode, not the pointer: hashing a zero array in mode 0 would
      // move every pinned hash on file while changing nothing the creature does.
      // PROBE 47's gains arm: covered once the switch has moved a gain, as the bank is once
      // something is banked, so the arms hash alike until then.
      if (gain_ctx_ && (ctx_param_ == 1u || ctx_rs_gain_live_) && i == 0) {
        for (uint32_t x = 0; x < ctx_slots_ * kVocalGroups; ++x) hash_scalar(h, gain_ctx_[x]);
      }
      if (bias_bank_ && bank_used_) {
        for (uint32_t c = 0; c < ctx_slots_; ++c) {
          hash_scalar(h, bias_bank_[size_t(i) * ctx_slots_ + c]);
        }
      }
      if (meta_slow_ctx_) {
        for (uint32_t c = 0; c < ctx_slots_; ++c) {
          hash_scalar(h, meta_slow_ctx_[size_t(i) * ctx_slots_ + c]);
        }
      }
      // Probe 11. Allocated only under pad 3, so no pinned hash moves.
      if (ctx_ubar_) hash_scalar(h, ctx_ubar_[i]);
      // Probe 16. Allocated only under pad 7, so no pinned hash moves.
      if (ctx_eb_sum_) {
        hash_bytes(h, ctx_eb_sum_ + size_t(i) * 2 * ctx_slots_, 2 * ctx_slots_ * sizeof(double));
        hash_bytes(h, ctx_eb_cnt_ + size_t(i) * 2 * ctx_slots_,
                   2 * ctx_slots_ * sizeof(uint32_t));
        hash_bytes(h, ctx_eb_seen_ + i, sizeof(uint32_t));
      }
      // Probe 5. Hashed only at ctx_param 4, where the traces steer the cash-in; at
      // 5 they are an instrument and must leave the table's hash where it is.
      if (ctx_trace_ && ctx_param_ == 4u) {
        for (uint32_t c = 0; c <= ctx_slots_; ++c) {
          hash_scalar(h, ctx_trace_[size_t(i) * (ctx_slots_ + 1) + c]);
        }
      }
      if (meta_alpha_ > kZero && meta_m1_) {
        hash_scalar(h, meta_m1_[i]);
        hash_scalar(h, meta_m2_[i]);
      }
      // DNA v40. A learned pooling weight is state a resumed creature must
      // agree about; hashed only when a genome lets it move.
      if (any_ffi_learn_) hash_scalar(h, ffi_w_[i]);
      const uint32_t base = syn_base_[i];
      for (uint32_t s = 0; s < syn_count_[i]; ++s) {
        hash_scalar(h, syn_weight_[base + s]);
        hash_scalar(h, syn_elig_[base + s]);
        // Delay is state now: myelination moves it, so a brain whose pathways
        // have consolidated differently must hash differently.
        hash_bytes(h, &syn_delay_[base + s], sizeof(uint16_t));
        // DNA v36. How depleted a synapse is is state a resumed creature has
        // to agree about, and it is hashed only when the mechanism is on so
        // that a genome without it keeps the hash it had before v36 existed.
        if (any_stp_) hash_scalar(h, syn_res_[base + s]);
      }
    }
  }
  return h;
}

// --- Snapshot (§8) ---------------------------------------------------------
//
// Written and read in the same order by the same list. What is here and what
// is not is the whole content of the pair: modules_ carries the structure M4
// grew, structural_ the counters the panel shows, and the rest is the tick
// loop's own bookkeeping. The pointers are absent on purpose — they are arena
// addresses, and the arena is restored by copying its bytes into a brain that
// has just been rebuilt at the same layout.

void Network::save_state(SnapshotWriter& w) const {
  w.put(tick_);
  w.put(module_count_);
  w.put(spike_count_);
  for (uint32_t m = 0; m < module_count_; ++m) w.put(modules_[m]);
  w.put(last_reward_);
  w.put(mean_plasticity_);
  w.put(structural_);
  w.put(dropped_synapses_);
  w.put(dropped_reverse_);
  for (uint32_t m = 0; m < kMaxModules; ++m) {
    w.put(dropped_by_module_[m]);
    w.put(dropped_reverse_by_module_[m]);
  }
  // THE INTERNEURON POOL AND THE REBOUND'S MEAN. Neither was saved before, and
  // it did not matter while nothing shipped that read them: `pool_fast_`
  // reconverges in tens of ms, and `rebound_mean_` did not exist. DNA v44/v45
  // ships ON and reads both every tick — `drop = mean_rate[src] -
  // pool_fast_[src]`, then a mean with a FIVE SECOND time constant subtracted
  // from it. A resumed creature restarted that mean at zero and ran five
  // seconds of wrong drive, which `snapshot` caught as a divergence at the
  // first checkpoint with the arena hash matching exactly. State the hash does
  // not cover is exactly what that experiment is for.
  for (uint32_t m = 0; m < kMaxModules; ++m) {
    w.put(pool_fast_[m]);
    w.put(rebound_mean_[m]);
  }
  // THE CONTEXT INDEX'S RUNTIME STATE (§110, 2026-12-07). The table and the
  // prototypes live in the arena and were always restored; the scalars that
  // drive the index's NEXT step did not. §110's S0-SNAP measured the result on
  // the ear-index candidate (context_slots 2, source 4): a resumed creature
  // diverged at the first checkpoint with the arena hash identical, while the
  // shipped genome stayed exact for 1400 checkpoints. Written ONLY when the
  // genome has context slots, so a context-free creature's snapshot keeps its
  // byte layout and state size -- the format fingerprint -- exactly (§105's
  // rule for the critic). Runtime state only: the experiment-set configuration
  // (pin, noise probability, oracle window target) is re-applied by whoever
  // drives the creature, as it always was. Diagnostics are saved too, so every
  // accessor reads the same after a resume as before it.
  if (ctx_slots_ > 0) {
    w.put(ctx_seeded_);
    w.put(ctx_committed_);
    w.put(ctx_noise_left_);
    w.put(ctx_noise_open_);
    w.put(ctx_acc_n_);
    for (uint32_t c = 0; c < kMaxContextSlots; ++c) w.put(ctx_wins_[c]);
    w.put(ctx_dsum_);
    w.put(ctx_dn_);
    w.put(ctx_src_active_);
    w.put(ctx_latched_);
    w.put(ctx_events_);
    w.put(ctx_window_on_);
    w.put(ctx_env_run_);
    w.put(ctx_env_open_);
    for (uint32_t k = 0; k < 12; ++k) w.put(ctx_ep_hist_[k]);
    w.put(ctx_ep_n_);
    w.put(ctx_ep_sum_);
    for (uint32_t k = 0; k < 12; ++k) w.put(ctx_gap_hist_[k]);
    w.put(ctx_gap_n_);
    w.put(ctx_gap_sum_);
    w.put(ctx_off_run_);
    w.put(ctx_on_ticks_);
    w.put(ctx_margin_sum_);
    w.put(ctx_margin_n_);
    w.put(ctx_cd_sum_);
    w.put(ctx_pen_sum_);
    for (uint32_t c = 0; c < kMaxContextSlots; ++c) {
      w.put(ctx_proto_step_sum_[c]);
      w.put(ctx_proto_step_n_[c]);
    }
    w.put(ctx_uf_lost_);
    w.put(ctx_uf_n_);
    if (ctx_factored_) {  // §111: only when on, so every other layout is unchanged
      w.put(ctx_fac_n_);
      w.put(ctx_fac_clamp_shared_);
      w.put(ctx_fac_clamp_row_);
    }
    if (ctx_fs_) w.put(ctx_fs_n_);  // DNA v86: only when on, so every other layout is unchanged
    if (ctx_zs_pad_) {  // DNA v87: only under pad 9 (never the test switch), likewise
      w.put(ctx_zs_n_);
      w.put(ctx_zs_clamp_s_);
      w.put(ctx_zs_clamp_r_);
    }
    // DNA v88 (§115): the per-slot no-win counters the replacement fires on. Only under the
    // genome field (never the test switch), so every other layout is unchanged. Without
    // them a resumed creature would restart its counts at 0 and replace later.
    if (ctx_repl_field_) {
      for (uint32_t c = 0; c < kMaxContextSlots; ++c) w.put(ctx_repl_run_[c]);
    }
    if (ctx_param_ == 2u || ctx_param_ == 3u) {  // probe 4: only when on
      for (uint32_t c = 0; c < kMaxContextSlots; ++c) w.put(ctx_soft_p_[c]);
      w.put(ctx_soft_inv_p2_);
      w.put(ctx_soft_arg_);
      w.put(ctx_soft_live_);
      w.put(ctx_soft_n_);
    }
    if (ctx_trace_) {  // probe 5: only at ctx_param 4 | 5, so every other layout is unchanged
      const size_t nt = size_t(capacity_) * (ctx_slots_ + 1);
      for (size_t x = 0; x < nt; ++x) w.put(ctx_trace_[x]);
      w.put(ctx_mis_sum_);
      w.put(ctx_mis_n_);
      w.put(ctx_mis_wsum_);
      w.put(ctx_mis_w_);
      w.put(ctx_trace_dev_);
      w.put(ctx_row_n_);
    }
    w.put(active_ctx_);
    w.put(ctx_present_);
    w.put(bank_used_);
  }
}

void Network::load_state(SnapshotReader& r) {
  uint32_t saved_modules = 0;
  r.get(tick_);
  r.get(saved_modules);
  r.get(spike_count_);
  // The genome decides the module count and the genome is checked before this
  // runs, so a disagreement here is a corrupt file rather than a different
  // creature. Read what the file claims and let the caller's fingerprint check
  // fail, rather than walking off the end of modules_.
  if (saved_modules > kMaxModules) saved_modules = kMaxModules;
  for (uint32_t m = 0; m < saved_modules; ++m) r.get(modules_[m]);
  r.get(last_reward_);
  r.get(mean_plasticity_);
  r.get(structural_);
  r.get(dropped_synapses_);
  r.get(dropped_reverse_);
  for (uint32_t m = 0; m < kMaxModules; ++m) {
    r.get(dropped_by_module_[m]);
    r.get(dropped_reverse_by_module_[m]);
  }
  // Symmetric with save_state above. Reading these in the same order is what
  // keeps the layout fingerprint honest: a field added on one side only makes
  // every later field land one slot out of step.
  for (uint32_t m = 0; m < kMaxModules; ++m) {
    r.get(pool_fast_[m]);
    r.get(rebound_mean_[m]);
  }
  // §110: the context index's runtime state, in save_state's order, under the
  // same condition. The genome is checked before this runs, so ctx_slots_ here
  // is the saved creature's and the two sides agree on whether the block exists.
  if (ctx_slots_ > 0) {
    r.get(ctx_seeded_);
    r.get(ctx_committed_);
    r.get(ctx_noise_left_);
    r.get(ctx_noise_open_);
    r.get(ctx_acc_n_);
    for (uint32_t c = 0; c < kMaxContextSlots; ++c) r.get(ctx_wins_[c]);
    r.get(ctx_dsum_);
    r.get(ctx_dn_);
    r.get(ctx_src_active_);
    r.get(ctx_latched_);
    r.get(ctx_events_);
    r.get(ctx_window_on_);
    r.get(ctx_env_run_);
    r.get(ctx_env_open_);
    for (uint32_t k = 0; k < 12; ++k) r.get(ctx_ep_hist_[k]);
    r.get(ctx_ep_n_);
    r.get(ctx_ep_sum_);
    for (uint32_t k = 0; k < 12; ++k) r.get(ctx_gap_hist_[k]);
    r.get(ctx_gap_n_);
    r.get(ctx_gap_sum_);
    r.get(ctx_off_run_);
    r.get(ctx_on_ticks_);
    r.get(ctx_margin_sum_);
    r.get(ctx_margin_n_);
    r.get(ctx_cd_sum_);
    r.get(ctx_pen_sum_);
    for (uint32_t c = 0; c < kMaxContextSlots; ++c) {
      r.get(ctx_proto_step_sum_[c]);
      r.get(ctx_proto_step_n_[c]);
    }
    r.get(ctx_uf_lost_);
    r.get(ctx_uf_n_);
    if (ctx_factored_) {
      r.get(ctx_fac_n_);
      r.get(ctx_fac_clamp_shared_);
      r.get(ctx_fac_clamp_row_);
    }
    if (ctx_fs_) r.get(ctx_fs_n_);  // DNA v86
    if (ctx_zs_pad_) {  // DNA v87
      r.get(ctx_zs_n_);
      r.get(ctx_zs_clamp_s_);
      r.get(ctx_zs_clamp_r_);
    }
    if (ctx_repl_field_) {  // DNA v88
      for (uint32_t c = 0; c < kMaxContextSlots; ++c) r.get(ctx_repl_run_[c]);
    }
    if (ctx_param_ == 2u || ctx_param_ == 3u) {  // probe 4
      for (uint32_t c = 0; c < kMaxContextSlots; ++c) r.get(ctx_soft_p_[c]);
      r.get(ctx_soft_inv_p2_);
      r.get(ctx_soft_arg_);
      r.get(ctx_soft_live_);
      r.get(ctx_soft_n_);
    }
    if (ctx_trace_) {  // probe 5
      const size_t nt = size_t(capacity_) * (ctx_slots_ + 1);
      for (size_t x = 0; x < nt; ++x) r.get(ctx_trace_[x]);
      r.get(ctx_mis_sum_);
      r.get(ctx_mis_n_);
      r.get(ctx_mis_wsum_);
      r.get(ctx_mis_w_);
      r.get(ctx_trace_dev_);
      r.get(ctx_row_n_);
    }
    r.get(active_ctx_);
    r.get(ctx_present_);
    r.get(bank_used_);
  }
}

}  // namespace aibaby

namespace aibaby {
void Network::set_activity_gate(double tau_ms, Scalar strength) {
  // lambda = exp(-dt/tau). tau_ms 0 clears the gate.
  if (tau_ms <= 0.0 || strength <= kZero) { clear_activity_gate(); return; }
  act_gate_lambda_ = std::exp(-double(dt_ms_) / tau_ms);
  act_gate_strength_ = strength;
  act_slow_.assign(capacity_, 0.0);
  act_gate_sum_ = 0.0;
  act_gate_sq_ = 0.0;
  act_gate_n_ = 0;
}
Scalar Network::act_gate_mean() const {
  return act_gate_n_ ? Scalar(act_gate_sum_ / double(act_gate_n_)) : kZero;
}
// Probe 8, read-only (see network.h). The same stride and the same count the
// episode path and the per-tick read use.
const Scalar* Network::ctx_proto(uint32_t c) const {
  if (ctx_proto_ == nullptr || ctx_module_ < 0 || c >= ctx_slots_) return nullptr;
  return ctx_proto_ + size_t(c) * modules_[uint32_t(ctx_module_)].capacity;
}
uint32_t Network::ctx_proto_len() const {
  return ctx_proto_ != nullptr && ctx_module_ >= 0 ? modules_[uint32_t(ctx_module_)].count : 0u;
}
uint32_t Network::ctx_proto_begin() const {
  return ctx_proto_ != nullptr && ctx_module_ >= 0 ? modules_[uint32_t(ctx_module_)].begin : 0u;
}
Scalar Network::act_gate_spread() const {
  if (!act_gate_n_) return kZero;
  const double n = double(act_gate_n_);
  const double m = act_gate_sum_ / n;
  const double var = act_gate_sq_ / n - m * m;
  return Scalar(var > 0.0 ? std::sqrt(var) : 0.0);
}
}  // namespace aibaby
