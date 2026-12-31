// The genome: a compact, POD, little-endian binary blob.
//
// The core deliberately cannot read TOML. The host compiles the readable
// genome into this layout (see host/src/dna_toml.cpp) and the core just
// validates and points into it — on a microcontroller the blob can live in
// flash and never be copied to RAM at all.
//
// Every field here is a decision that is meant to be heritable. If something
// is tunable at runtime rather than born with the baby, it does not belong
// in this file.

#ifndef AIBABY_DNA_H
#define AIBABY_DNA_H

#include "aibaby/config.h"

namespace aibaby {

constexpr uint32_t kDnaMagic = 0x44424941;  // "AIBD"
// v2 adds module roles, homeostasis, and the sensory/motor transducer
// parameters that M1 needs; v3 adds the retina (§5.1) for M2; v4 adds
// structural plasticity (§3.4 growth, §3.5 myelination, §3.6 consolidation)
// for M4. Older blobs are rejected rather than upgraded: a silently
// reinterpreted genome would break G1 in the least visible way possible.
// 5: growth gained require_saturation / error_floor / patience, because the
//    literal §3.4 saturation test is unsatisfiable under §3.1's homeostasis and
//    no creature had ever grown outside the forced arm of `g4`.
// 6: audio gained self_gain — the creature can hear its own voice, without
//    which §5.3's account of babble cannot operate.
// 7: projections gained a `kind`, and with it the first *structured* wiring
//    rule (kGabor) and the visual-cortex role it exists to build. Every
//    projection before this one was "connect a random `density` of pairs"; the
//    retina→V1 map is a receptive field, and a receptive field is geometry, not
//    a probability.
// 8: kCurvature and the form-cortex role. v7 made orientation explicit and
//    measurement said that was not enough: area-matched, a cube and a ball
//    present the same orientations in the same amounts and differ only in how
//    those orientations are *arranged*.
// 9: wake_scale/sleep_scale moved from [homeostasis] onto each module. One
//    global rate cannot buy G2's reward effect without buying the drone: the
//    dial that stops homeostasis erasing a rewarded shift is the same dial that
//    stops it holding the larynx down. Neuromodulation is delivered to some
//    regions and not others, and so is this.
// 10: [exploration] and per-module explore_scale — motor variability that the
//    reward signal opens and closes, after LMAN in the songbird anterior
//    forebrain pathway. Babble was a fixed noise_amp before this, and a fixed
//    exploration rate cannot converge on anything.
// 11: v9's one dial per module became two, because §3.1's two mechanisms want
//    opposite things of the larynx. Intrinsic plasticity is what holds the duty
//    cycle — relax it and the creature drones — while synaptic scaling is what
//    erases a rewarded weight change before it can compound. v9 could only ask
//    for both or neither.
// 12: divisive normalisation, per module. Cortex divides a neuron's drive by
//    how active its neighbourhood is and this creature did not, which showed up
//    as an association module carrying cube-versus-ball in 4% of its neurons
//    where the vision module feeding it carries it in 22%.
//
//    Built on a sparse-coding argument that the measurement then refuted, and
//    the correction is the interesting part. It does not sparsen the code —
//    population sparseness *rises* with gain, 0.913 to 0.939 — and sparsening
//    the code directly does not help either: relaxing central's intrinsic
//    plasticity to zero gives the sparsest code in the project (0.79) and reads
//    chance, because nothing is left holding the neurons in their dynamic
//    range. What normalisation actually does here is raise per-neuron
//    discriminability, mean |d'| 0.177 -> 0.202, by dividing out a common-mode
//    "how busy is this module" component that was riding on every neuron at
//    once. Sparseness was the wrong variable; shared gain was the right one.
// 13: the fast half of a complementary learning system — a kHippocampus role
//     and a per-module eta_scale, so synapses onto one module can learn at a
//     rate the rest of the brain could not survive. Motivated by measurement,
//     not tidiness: cube-versus-ball sits at only +0.083 above chance at the
//     association module, and pattern separation is the one computation whose
//     entire purpose is to pull overlapping cortical codes apart.
// 14: a projection can say which presynaptic neurons it may recruit. Before
//     this every tract drew from both excitatory and inhibitory cells in the
//     source module, so there was no way to express a *subtractive* pathway —
//     and the creature's whole projection graph was feedforward apart from one
//     weak return, where cortex sends about as many fibres back as forward.
//     Implemented as a source filter rather than a sign flip because the
//     learning rule takes a synapse's clamp bounds from its presynaptic
//     neuron's is_inhib_ flag; flipping the weight instead would leave reward
//     driving it straight back across zero on the first update.
// 15: the critic's prediction is subtracted from what the ears deliver, so the
//     auditory module carries the *residual* rather than the signal. v14 added
//     top-down inhibition, but generic top-down inhibition is gain control: it
//     turns a module down without telling it what it was supposed to be
//     hearing. Predictive coding is the specific version — one number per mel
//     channel, cancelling that channel and no other — and the creature already
//     had the forward model needed to produce it, wired to nothing but a scalar
//     reward. See DnaCuriosity::predict_gain.
// 16: the eligibility trace carries a per-synapse baseline that is subtracted
//     before reward cashes it in, turning R-STDP from a correlation rule into a
//     covariance one. Motivated by measurement, not theory: `eligprobe` shows
//     the trace on central->vocal is large but object-blind, correlating +0.93
//     between the two conditions. See DnaStdp::elig_baseline_tau_ms.
// 25: the apical compartment — a neuron is two electrically separated
//     integration sites, and a tract says which one it lands on. Motivated by
//     the one thing v14 could not express: top-down feedback that modulates
//     without driving. See DnaModule::apical_threshold and
//     DnaProjection::apical.
// 26: subthreshold theta and nested gamma, per module. Aimed at the one thing
//     measurement says is wrong with the learning rule rather than at the fact
//     that cortex oscillates: STDP is a timing rule and central codes the
//     object as a rate, and an oscillation is what turns a rate difference into
//     a timing difference. See DnaModule::theta_hz.
// 27: the fovea can be pointed. REMOVED in v30 — see below.
// 28: the developmental arc. A tract can be born exuberant and pruned back by
//     experience, and a module's learning rate can close with its own age. The
//     first aims at projprobe's second named candidate — a structured tract
//     built by selection rather than by hand — and the second is the
//     developmental form of the fix that met G2. See DnaProjection::exuberance
//     and DnaModule::critical_tau_ms.
// 29: plateau-gated plasticity. Eligibility onto a module's neurons only
//     accumulates while that neuron's apical tuft is in a plateau. The first
//     mechanism aimed at the conditioning blocker itself rather than around it:
//     R-STDP's third factor is a global scalar and cannot steer a tract, but a
//     plateau is per-neuron and input-specific, and v25 measured that it
//     discriminates the object where the soma does not. See
//     DnaModule::plateau_gate.
// 30: the first version that *removes* things, and the removals are the point.
//     Eleven mechanisms now ship off, and each one costs a genome field, a
//     kernel branch and a required key in every TOML — the no-defaults rule
//     means a stale scratch genome fails to load once per dead mechanism. The
//     policy this sets: measured-and-refuted with no plausible revival gets
//     deleted, and its measurement table moves into the memory notes, because
//     the table is the valuable part and the field is the tax.
//
//     Deleted: DnaStdp::elig_pre_gate (v18, measured flat, no mechanism
//     proposed since); DnaStdp::hebb_rate (v19, superseded by v23's per-pathway
//     `hebb`, which solved the stability problem the global term failed); and
//     DnaVision's four saccade fields (v27's reflexive gaze controller, which
//     landed the eye ~4.4 px from the toy where the code needs ~1.4 — a
//     centroid over cells cannot be sharper than the cells). The retina keeps
//     its gaze and the edge-extend bug fix; `Retina::look_at` now drives it
//     directly.
//
//     Replacing that controller with an oracle immediately overturned what the
//     deletion was expected to confirm. With the fovea placed exactly on the
//     toy, `vision` reads 0.980 at a scatter that leaves the fixed eye at 0.540,
//     and `central` 0.860 against 0.520. **The visual code is not fragile, it is
//     retinotopic** — it is a perfect template in the eye's own coordinates and
//     displacement only breaks it because nothing moves the eye. Deleting the
//     controller was right; concluding that active vision has nothing to buy
//     here was wrong, and the open problem is how to aim, not whether aiming
//     helps.
//
//     NOT deleted, against an earlier plan that said otherwise: v22's
//     DnaInterneuron::tau_ms. It is not "uniform pooling" — it is the time
//     constant of the *live* v21/v22/v24 pooling mechanism, the one thing in
//     this project that measurably worked.
//
//     Added: DnaProjection::birth_weight, the companion without which v28's
//     exuberance is inert by arithmetic.
// 31: the fovea can be pointed again, by a controller built from what killed
//     the last one. v27 aimed at the response-weighted centroid over every
//     ganglion cell and landed ~4.4 px out where the code needs ~1.4; v30
//     deleted it and, in deleting it, measured that a *perfect* eye restores
//     the code completely (0.980 against 0.540 at 12 px of displacement). So
//     the mechanism was always worth having and only the aim was wrong. See
//     DnaVision::gaze_rate_hz.
//
// Built and removed inside one change, so it never took a version and the
// format below is unchanged: node perturbation cashed onto *synapses* rather
// than onto excitability, under a presynaptic gate. It was the last
// structurally untried learning rule here — R-STDP's output is buried and a
// per-neuron bias is a constant, so neither of this creature's two rules can
// make the voice a function of what the eye sees. The synaptic version can
// express that mapping and cannot estimate it: with the bias half switched off
// it scores -0.031x on G2 against the bias half's +1.742x and a no-exploration
// floor of -0.081x, which is the floor. So expressiveness was never what was
// missing. The tables are in `[exploration]` in dna/default.toml, under "the
// third half that did not work".
// 35: ModuleRole::kInterneuron — a relay population that exists to be sampled.
//     The genome language gains a role, not a field: no TOML has to mention it,
//     so unlike the mechanism above it costs nothing to carry. Built to test
//     `projprobe`'s E-I result in a spiking creature, and that test came back
//     negative for a reason worth more than the test: **the cap it targeted was
//     already closed.** `vision->vocal` ships, so the shipped creature already
//     reads the seen object at vocal at 0.660 across three seed families —
//     better than central's 0.600 — and there is no buried code left at the
//     larynx for a signed projection to recover. See DnaModule::ffi_source and
//     the README.
// 36: dynamic synapses — a tract's synapses deplete with use and recover on
//     their own time constant, after the model Barbara Webb's group used to
//     make a cricket robot recognise a calling song (Webb & Scutt 2000; Reeve &
//     Webb 2003). See the References section of the README. The year was 2002
//     here until a citation audit found it: that is the EPSRC/BBSRC workshop
//     version, and the README lists the journal paper.
//
//     The reason to want it is that this brain has nothing on this timescale.
//     Every plasticity mechanism it owns — R-STDP, the eligibility trace,
//     myelination, scaling, intrinsic plasticity — runs on seconds to minutes,
//     and a synapse's *transmission* has been a constant since M1. Recognition
//     of a temporal pattern needs neither learning nor a recogniser if the
//     synapse itself is a filter: Webb's BN1 fires efficiently only when the
//     gap between sound bursts is long enough for it to have recovered from
//     depression, and BN2 only when the onsets BN1 reports arrive close enough
//     together for facilitation to still be standing. The bandpass on syllable
//     rate is a side effect of two synapses with different time constants, and
//     no part of it is learned.
//
//     The second reason is closer to what this project keeps hitting. A
//     depressing synapse transmits its *changes* and not its steady traffic —
//     it is a per-edge common-mode remover, which is the same job DNA v21-v24's
//     pooling interneurons do at population level. That is the one thing here
//     that measurably worked (+0.077, 3/3 families) and its documented failure
//     mode is common-mode *swamping*: one shared scalar subtracted from every
//     target. A synapse can only ever deplete in proportion to what it
//     individually carries, so it has no shared term to swamp with.
//
//     Two decisions worth knowing before reading a number off it.
//
//     **Release is normalised by `stp_use`,** so the first spike after a
//     silence delivers exactly the genome's `weight`. Without that, switching
//     the mechanism on would scale a whole tract down by U and every number
//     taken afterwards would be about the recalibration rather than about the
//     filter. What depression then means is "less than the resting weight under
//     sustained traffic", which is the semantics the mechanism is for.
//
//     **Synaptic scaling still holds the nominal weight.** §3.1 regulates the
//     sum of `syn_weight_`, which is now the resting delivery rather than the
//     mean one, so a hard-depressing tract delivers less than the regulator
//     believes. That is a real interaction and not a bug: the resting weight is
//     the only rate-independent thing there is to regulate.
//
//     See DnaProjection::stp_use and the `stpprobe` experiment.
// 37: burst-dependent plasticity (Payeur, Guerguiev, Zenke, Richards & Naud,
//     Nature Neuroscience 2021). A neuron's postsynaptic **burst** rather than
//     its single spike carries the learning signal, and whether it bursts is
//     controlled by its apical dendrite — so a feedback signal arriving at the
//     tuft steers plasticity at that neuron's basal synapses. See the
//     References section of the README.
//
//     **This is the one structurally untried class in the conditioning cap.**
//     All five classes fenced there keep R-STDP's architecture: a *global
//     scalar* third factor multiplying a local trace. Reward composition
//     changed the scalar (v20), eligibility distribution changed the trace
//     (v16/v17/v18), the Hebbian arms removed the scalar (v19/v23),
//     representation changed the input (v12/v13/v14), perturbation changed the
//     exploration. Not one of them changed the fact that every synapse in the
//     brain is multiplied by the same number. What has never existed here is a
//     **per-neuron, input-specific** learning signal, which is what e-prop
//     (Bellec et al., Nature Communications 2020) says a spiking network needs
//     and what a burst code is a biological way to deliver.
//
//     **It is the "selects" version of v29, which attenuated.** The plateau
//     gate multiplies eligibility by (1 - gate), and its recorded post-mortem
//     is that the gate *attenuates instead of selecting*. A burst signal is
//     signed: a neuron bursting above its own baseline potentiates its
//     afferents and one bursting below depresses them. That is selection, and
//     it is the precise difference the v29 failure names.
//
//     **Two of the three ingredients the paper names were already here.** It
//     asks for regenerative apical activity (v25), plasticity in feedback
//     pathways (v14), and short-term synaptic dynamics (v36, built the same
//     day). What was missing is the burst itself: nothing in this kernel had
//     ever distinguished two spikes 5 ms apart from two spikes 500 ms apart.
//
//     See DnaModule::burst_ms, DnaModule::burst_refrac_scale,
//     DnaProjection::burst_learn, DnaStdp::burst_baseline_tau_ms, and the
//     `burstprobe` experiment.
// 38: competitive pruning. §3.6 removes a synapse that is weak AND idle, and
//     the exuberance post-mortem (v28/v30) measured that the second half is the
//     binding constraint: "in an exuberant tract every synapse carries traffic
//     because the source fires. An absolute traffic floor cannot express what
//     development actually does, which is COMPETITION — a synapse is removed
//     because its neighbours on the same target won, not because it fell below
//     a fixed bar." That file named the change and declined to build it, which
//     is what this is.
//
//     A synapse is now also prunable when it is weak *relative to the other
//     afferents of its own target*, with no idle test at all. Four arms on
//     `vision->central` had measured at most 58 of ~18,400 exuberant synapses
//     removed over seven sleep cycles, 0.3%, with no trend across a 10x range
//     of birth weight — selection had no gradient because nothing born could
//     ever become idle. A relative bar has a gradient by construction: half of
//     any distribution is below its own mean.
//
//     See DnaConsolidate::prune_compete.
// 39: a per-module eligibility time constant, which is e-prop's one concrete
//     experimental prediction made testable here (Bellec, Scherr, Subramoney,
//     Hajek, Salaj, Legenstein & Maass, Nature Communications 2020: "the time
//     constant of the eligibility trace for a synapse is correlated with the
//     time constant for the history-dependence of the firing activity of the
//     postsynaptic neuron"). This creature has one global tau_elig for every
//     synapse in the brain, which asserts that the larynx and the association
//     module credit the past over the same window. They do not: the larynx has
//     800 ms of articulator inertia and central carries an object code over
//     hundreds of ms.
//
//     **Honest placement: this lands inside a fence.** "Eligibility
//     distribution" is one of the five refuted conditioning classes — v16
//     subtracted a baseline, v17 scaled by the presynaptic mean, v18 selected,
//     and the recorded verdict is "the distribution is not the problem". A
//     per-module timescale is another knob on the same quantity, and it is
//     built because it is cheap and named in the literature rather than
//     because the fence has a gap in it. See DnaModule::elig_tau_scale.
// 40: the dendritic error microcircuit (Sacramento, Ponte Costa, Bengio &
//     Senn, NeurIPS 2018). The pooling interneuron moves onto the apical tuft
//     and its weight LEARNS to cancel what arrives there, so the compartment
//     carries a prediction *error* rather than a teaching signal. When the
//     lateral prediction is right the tuft reads zero and nothing is written;
//     when it is wrong, the residual is what drives learning.
//
//     **Why this and not another third factor.** v37 put a per-neuron learning
//     signal on the tuft and `burstprobe` measured what it cost: the plateau
//     carries the object at 0.913 and the burst derived from it at 0.673, on
//     3 of 3 seeds. A nonlinearity applied to a signal that was already there
//     loses a quarter of it. An error is not a nonlinearity on the signal — it
//     is the signal with the predictable part subtracted, which is the one
//     transform this project's standing diagnosis actually asks for: *a small
//     differential riding on a large common mode*, eight times over.
//
//     **Why it can be built out of parts that already exist.** v24 gave every
//     neuron its own weight on the pooled signal (`ffi_w_`, mean 1 within a
//     module) and v25 gave it an apical compartment. What was missing is that
//     `ffi_w_` is fixed at birth. v24's recorded failure is that `ffi`
//     subtracts *one shared scalar from every target*; a weight that learns
//     until the residual is zero is per-target by construction, and it is the
//     difference between a fixed gain and a cancellation.
//
//     It also needs no reward, which puts it outside the conditioning cap
//     rather than inside it — every one of the five classes fenced there is
//     about what reward multiplies.
//
//     See DnaModule::ffi_apical and DnaModule::ffi_learn, and `errprobe`.
// 50: inhibitory synaptic plasticity (Vogels, Sprekeler, Zenke, Clopath &
//     Gerstner, Science 2011: "Inhibitory plasticity balances excitation and
//     inhibition in sensory pathways and memory networks"). A rate regulator
//     that acts on inhibitory synapses instead of on a threshold.
//
//     **The measurement that asks for it.** `ipctx` ran ctxlearn's positive
//     control at four levels of context drive and read the larynx's regulator
//     directly. IP does not settle at a new operating point — the threshold
//     climbs +1.2 to +2.8 into a [0.20, 4.00] clamp, and 25% to 83% of the
//     module ends the session pinned at threshold_max. The share pinned tracks
//     the collapse of the control better than anything else in that table
//     (0.00/0.25/0.31/0.83 against +34.0/+14.7/+16.6/+1.5).
//
//     **Why that is structural rather than a tuning miss.** A threshold is
//     bounded, so threshold regulation has a finite budget; a sustained new
//     afferent spends it. The creature's only other rate regulator is synaptic
//     scaling, which v11 measured never runs on the larynx, and which is
//     multiplicative over the whole afferent set — it would attenuate the
//     tract that caused the error and every other tract with it. Inhibition is
//     neither bounded in the same way nor indiscriminate: Vogels' rule grows
//     the inhibitory input that matches the excitation that arrived.
//
//     **What it is aimed at.** ctxlearn's wall is a new KIND: not "the
//     condition does not arrive" — a zero-baseline context tract takes 28-79%
//     of the larynx's plasticity, so it arrives — but **arriving costs more
//     than it pays**, the positive control dying at every driven level on five
//     genomes. If the cost is the regulator running out of range, a regulator
//     with range is the repair, and it is testable on a quantity that is not
//     the milestone: ISP predicts the PINNED SHARE stays near zero while the
//     tract drives at the same rate. `ipctx` already prints that column.
//
//     **Honest placement.** This does not touch conditionality, which `g2cond`
//     shows is the wall, and it is not claimed to. It is aimed at the one
//     obstruction standing between the creature and a fair test of a
//     conditional afferent, which is a smaller and more answerable thing.
//
//     **BUILT, MEASURED AND REFUTED, and it took the hypothesis with it.**
//     `ipctx` as a 2x2 -- ip_wake_scale 1.0 / 0.25 crossed with isp_gain 0 / 1,
//     3 seed families, 48 sessions of 3.4M ticks. Every cell keeps the
//     saturation: the threshold climbs +1.1 to +2.9 into the clamp whether IP
//     runs at full strength or a quarter of it, and whether or not inhibition
//     is plastic. The prediction registered before the run -- that the pinned
//     share falls toward zero -- fails at every combination.
//
//     `inh sat` is what makes that readable rather than ambiguous. ISP reaches
//     only 6-25% of its own ceiling, so this is NOT the inhibitory budget being
//     too small; the rule has three quarters of its range unspent and still
//     does not absorb the drive. And relaxing IP fourfold does not slow the
//     threshold's walk to the clamp at all, which refutes the one excuse the
//     mechanism had -- that IP was winning the race and ISP never got the job.
//     It got the job and could not do it.
//
//     **What it settles, which is worth more than the mechanism.** `ipctx`
//     raised a narrower hypothesis and said in terms that it needed its own
//     experiment: that IP pushes the larynx onto its ceiling, where a per-neuron
//     bias perturbation has less purchase, so the PINNED SHARE and not the
//     learning score is the operative variable. This is that experiment, and it
//     comes out against. At 31.4 Hz of context drive the shipped larynx reads
//     pinned 0.31 and `change` +16.6 +/- 1.8; the IP-relaxed larynx at the SAME
//     drive reads pinned **0.00 on 3 of 3 seeds** and `change` **-2.3 +/- 1.1**.
//     Unpinning the module completely does not lift the collapse, it deepens
//     it. Pinned share and learning score come apart, with the sign reversed.
//
//     **And ISP costs the positive control on its own.** With the context tract
//     SILENT, `change` goes +34.0 +/- 4.7 -> +15.4 +/- 4.3. Not through the
//     drone that DNA v9 measured when IP was relaxed -- the voiced fraction is
//     0.66 in both -- so it is the exploratory pathway being paid for, not the
//     duty cycle.
//
//     Ships OFF, and kept rather than removed, on the precedent of v29, v40 and
//     v43: a refuted mechanism whose absence would invite the proposal again is
//     worth one field and one branch, and `mechverify` now pins it so it cannot
//     rot into a no-op. The measurement is the asset either way.
//
//     See DnaModule::isp_gain.
// 51: a context-indexed bias — node perturbation's excitability table split
//     one-per-context, which is the first parameterisation this creature has
//     had that is conditional by construction. See DnaExploration::context_slots
//     for the full argument and `areax` for the measurement. Ships OFF;
//     `context_slots = 0` is bit-identical to v50.
// 52: where that index COMES FROM. v51 works, but `areax` has the host write
//     the slice from the word label, which is an oracle. This field lets the
//     index be read from the creature's own larynx instead — the same argmax,
//     pointed at a different population. It is a change of WHERE the index is
//     read and not a new rule. See DnaExploration::context_source and
//     `ctxself`. Ships OFF; `context_source = 0` is bit-identical to v51.
// 53: the index the creature works out for ITSELF. v52 read it from a fixed cut
//     of the larynx and `ctxself` refused that on two seed families. `partprobe`
//     then priced every alternative read-only and found exactly one that works:
//     a COMPETITIVE partition of the auditory code, formed while the word plays
//     and LATCHED across the silence. See DnaExploration::context_source and
//     `ctxself`'s `ear` arms. Ships OFF; `context_source = 0` is bit-identical.
// DNA v84: the same index, read off THE RETINA -- `context_source = 5`. The
//     creature already names what it HEARS by this mechanism and cannot name
//     what it SEES, and the reason is measured rather than guessed: `g3probe`
//     reads object identity per neuron at kVision at 0.927 and the cascade to
//     the larynx costs it 0.44 (vision 0.927 -> central 0.724 -> voice ~0.487),
//     while every failed G3 route TRANSMITTED the object through a tract and the
//     object code is pooling-fragile. This source transmits nothing: like source
//     4 it reads a population in place and indexes the bias table, which is the
//     whole reason it costs the larynx nothing where DNA v47's tract cost it
//     everything. Two asymmetries against the auditory case, both in vision's
//     favour: the code is at 0.927 in the reward window where the word is at
//     chance 0.533 and needs the latch to survive, and an object does not stop.
//     A change of WHICH NEURONS THE LOOP WALKS and not a new rule. Ships OFF;
//     `context_source = 0` is bit-identical. See ROADMAP §49.
// v54: DNA v71 appends `threshold_sigma` and `leak_tau_sigma` to DnaModule. The
// blob is `sizeof(DnaModule) * module_count`, so the layout change is what the
// bump is for — a v53 snapshot read as v54 would misalign every module after the
// first. Both fields default to 0, which is bit-identical to v53 behaviour, so
// the bump invalidates saved snapshots and nothing else.
// v55: DNA v73 appends `refractory_sigma` to DnaModule, for the same layout
// reason. 0 is off and skips the draw rather than drawing and multiplying by
// zero, so the pinned hash does not move — `refrac_ticks_` is a birth constant
// recomputed from the genome and is not part of `state_hash` either way.
// v56: DNA v74 appends `ip_ramp_exempt` to DnaModule, same layout reason. 0 is
// off and takes the shipped branch, so the pinned hash does not move.
// v57: DNA v86, the fixed row share (ROADMAP, "FIXED-SHARE GENOME FIELD DRAFT"), appends
// `row_share` to DnaConsolidate; every padding slot was already taken. 0 is off
// and takes the shipped branch, so the pinned hash does not move.
// v58: DNA v87, the zero-sum row (ROADMAP, "§114 DRAFT"), appends `zero_sum` to
// DnaConsolidate after `row_share`, same layout reason. 0 is off and takes the shipped
// branch, so the pinned hash does not move.
// v59: DNA v88, dead-slot replacement (ROADMAP, "§115 DRAFT"), appends `ctx_replace_m` to
// DnaExploration after `leak_learn_max`. 0 is off and takes the shipped branch, so the
// pinned hash does not move.
// v60: DNA v89, the row step (ROADMAP, "§116 DRAFT"), appends `row_step` to DnaConsolidate
// after `zero_sum`, the v57/v58 layout reason. 0 is off and takes the shipped branch, so the
// pinned hash does not move.
constexpr uint32_t kDnaVersion = 60;

// What a module is wired to the world through. The host looks modules up by
// role, never by name or index, so renaming a module in the genome cannot
// silently disconnect a microphone.
enum class ModuleRole : uint32_t {
  kAssociation = 0,
  kAuditory = 1,
  kVision = 2,
  kSomato = 3,
  kVocal = 4,
  kExpression = 5,
  // Early visual cortex: the selective stage between the retina and the
  // association module. It owns no hardware channel — nothing in the host looks
  // it up — but it is a distinct role rather than a second association module,
  // because the wiring rule that fills it is retinotopic and growth must not
  // touch it. See the note on Network::growable().
  kVisualCortex = 6,
  // The stage after V1: form rather than edges. Named for what it does rather
  // than for a brain area, because the computation it carries — selectivity for
  // the radius of a curve — is documented in V4 while its position in the
  // hierarchy is V2's. Like kVisualCortex it owns no hardware channel and
  // cannot grow.
  kVisualForm = 7,
  // The fast half of a complementary learning system (McClelland, McNaughton &
  // O'Reilly). Cortex here learns slowly and represents things in overlapping,
  // distributed codes — good for statistics, bad for keeping this cube apart
  // from that ball. The hippocampus is the opposite: a sparse, expanded,
  // pattern-separated code learned at a rate cortex could not survive.
  //
  // It is a role rather than a second association module for the same reason
  // kVisualCortex is: experiments have to be able to find it, and what makes it
  // a hippocampus is a *combination* of genome settings — expansion, a high
  // threshold, strong normalisation, a large eta_scale — which is worth being
  // able to name and check in one place.
  kHippocampus = 8,
  // A relay of interneurons between two other modules — a population that
  // exists to be *sampled*, not to represent anything. It owns no hardware
  // channel and nothing in the host looks it up.
  //
  // It is a role rather than an unlabelled module because of what must not
  // happen to it. `Network::growable()` admits kAssociation and nothing else,
  // so a relay can never grow: adding neurons to it would change how every
  // downstream cell samples its source, which is the one property it is built
  // to hold fixed. The same argument as kVisualCortex, for the same reason.
  //
  // Why the creature wants one. `central->vocal` is an all-positive random
  // projection and central's object code is *balanced* — coherence 0.024-0.152
  // across three seed families, so 85-98% of the discriminative signal is some
  // neurons up and others down. A positive random sum of a balanced pattern
  // averages toward zero; a *signed* one preserves it. `projprobe`'s E-I arm
  // measures that, label-free, at 0.560 -> 0.680 on 3 of 3 seeds.
  //
  // The signed projection cortex actually builds is balanced feedforward
  // inhibition, and the thing that makes it *signed* rather than merely
  // subtractive is that each target draws its own independent inhibitory
  // sample. That is exactly what DnaModule::ffi_source is not — `ffi` subtracts
  // one shared scalar from every target, which removes the common mode and
  // leaves every target with the same positive sum of the remainder. A relay
  // gives each target its own draw. See the README synthesis.
  kInterneuron = 9,
  // DNA v47. A population the world writes into directly and nothing else
  // drives — no noise, no homeostasis, no spontaneous rate. It owns no hardware
  // channel; whoever runs the creature says which of its slices is active, the
  // way a caregiver's touch says which slice of `somato` is.
  //
  // **What it is for, and it is the one variable this project never varied.**
  // Every conditional-learning failure here has the same arithmetic, and the
  // synaptic-perturbation post-mortem states it in one line: the presynaptic
  // gate is a spike count, a spike count is a neuron's baseline rate plus a few
  // percent of condition, so the credit factorises into a shared term and a
  // differential one and the shared term is far larger. Seven common-mode
  // walls. The shared term has been subtracted (v24), signed (v35), gated
  // (v29, v37, v40), re-timed (v26, v42), re-routed (v43, v46) and re-rewarded
  // (v20). Its *cause* has never been touched: §3.1 makes rate homeostasis
  // mandatory and drives every neuron to a DNA target rate, so no population in
  // this creature has ever had a baseline of zero.
  //
  // A context module is that missing substrate. With `noise_amp`,
  // `target_rate_hz` and both ip/syn scales at zero it is **silent unless
  // written to**, so `trace_pre_` on its outgoing synapses is exactly zero for
  // every inactive unit and large for the active one. R-STDP's presynaptic gate
  // stops factorising, because there is no baseline to factor out.
  //
  // This is the HVC property the birdsong rule was ported without. An HVC_RA
  // neuron bursts once per motif and is otherwise silent; `genome_add_hvc.py`
  // built a chain module driven by its own noise, which has a baseline like
  // everything else here. Sparsity and silence are the substrate, not the rule.
  //
  // Like kInterneuron it is exempt from the one-per-genome rule — it owns no
  // hardware channel, so a limit of one is a restriction nothing asked for —
  // and like every role but kAssociation it can never grow: `Network::growable`
  // admits kAssociation and nothing else, and a context module that gained
  // neurons would change which slice means what.
  kContext = 10,
  // §83. THE SECOND BRAIN: the enteric plexus, after Gershon (1998) and
  // Furness (2012). It is a role rather than another association module for
  // the reason kVisualCortex and kInterneuron are — an experiment has to be
  // able to FIND it, and what makes it a second brain is a property that must
  // be checked rather than asserted.
  //
  // THAT PROPERTY IS AUTONOMY UNDER DISCONNECTION. Furness is explicit that the
  // enteric nervous system keeps controlling the intestine when it is
  // completely severed from the CNS, and that is the only thing separating a
  // second brain from a module sitting in its own corner of the network. So the
  // experiment cuts `enteric -> central` and asks whether this module still has
  // dynamics; `growable()` admits kAssociation alone, so it cannot grow its way
  // out of the answer either.
  //
  // What drives it is the creature's own interior. `DnaDrives` has carried
  // hunger, comfort and fatigue since §3, and until now they only MULTIPLIED
  // REWARD and gated sleep: nothing in the brain could perceive them. A module
  // with this role is injected from those three drives in `Brain::step`, which
  // is the first afferent this creature has ever had from inside itself.
  //
  // A genome that declares no module with this role gets NOTHING — no injection,
  // no tract, no state — because `module_with_role` returns -1 and
  // `has_enteric_` stays false. That is what makes the shipped creature
  // bit-identical rather than merely unaffected.
  kEnteric = 11,
  // ROADMAP §87. A module the instruments can FIND, and nothing else: no code
  // path in the kernel or the brain reads this role. It exists so samediff's
  // session can read and dose a module other than `vocal`, and the M6 mechanism
  // can be tested on a tract that is not the voice's.
  kComparator = 12,
  kRoleCount,
};

// How a projection decides which pairs to connect.
//
// kRandom is every projection the genome had before DNA v7: draw `density` for
// each (source, target) pair and wire the winners. It can make a module louder
// or quieter, and it can carry a pattern, but it cannot make a *distinction*
// explicit that its input did not already contain.
//
// kGabor is a receptive field. The target's position in its own module volume
// is read as a position on the retina and a preferred orientation, and the
// source cells it draws from are chosen by where they fall in that field.
// kCurvature is the conjunction stage. Its target pools *oriented* cells rather
// than retinal ones, and it asks a question about their arrangement: are these
// orientations tangent to a common circle, and how big is that circle? A disc
// drives such a cell with every point on its boundary at once; a square of the
// same area can be tangent to a circle at four points and nowhere else. That
// difference is the whole of what separates the two toys, and it is invisible
// to any amount of local orientation.
// Which presynaptic neurons a projection may recruit (DNA v14). kEither is
// what every projection did before and is bit-identical to it.
//
// Top-down feedback in cortex is largely excitatory *axons* that terminate on
// local interneurons, so a descending pathway can be net-inhibitory. Selecting
// inhibitory sources is the cheap way to express that here, and unlike a forced
// negative weight it keeps every sign invariant in the learning rule intact.
enum class ProjectionSource : uint32_t {
  kEither = 0,
  kExcitatory = 1,
  kInhibitory = 2,
  kSourceCount,
};

enum class ProjectionKind : uint32_t {
  kRandom = 0,
  kGabor = 1,
  kCurvature = 2,
  // DNA v43. A place-to-place map: source position picks destination position.
  // The two structured kinds above are vision-specific, and everything reaching
  // the larynx has been kRandom — which is why it delivers drive and not
  // pattern. See the topo_* fields on DnaProjection.
  kTopographic = 3,
  kKindCount,
};

struct DnaSim {
  float dt_ms;                        // simulation timestep
  uint32_t max_delay_ticks;           // ring-buffer depth for axonal delay
  float conduction_velocity;          // spatial units per ms
  uint32_t plasticity_interval_ticks; // how often eligibility is cashed in
  // DNA v68. The fast per-neuron rate estimator's time constant, which was
  // HARDCODED at 50 ms in network.cpp from the beginning. Appended at the end,
  // default 50.0, so the shipped creature is bit-identical and the pinned hash
  // does not move.
  //
  // WHY IT BECAME A FIELD. The motor readout reads `rate_fast`, and the larynx
  // then smooths that again at `gate_smoothing_ms` (60 ms) -- TWO cascaded
  // first-order lags in series on the amplitude path, which is exactly where
  // `framehold` measures the 3 Hz ring. Their geometric mean is
  // sqrt(50*60) = 54.8 ms, a corner at 2.91 Hz.
  //
  // That predicts the gate sweep's argmax where a single pole does not. Over the
  // FULL swept range the measured exponent is log(4/2)/log(120/30) = 0.500 --
  // the signature of moving ONE pole of a PAIR -- and 0.5 reproduces all three
  // argmaxes (2.05 / 2.91 / 4.11 Hz -> arms 2 / 3 / 4) where the single-pole
  // prediction of 1.0 (1.33 / 2.65 / 5.31 -> arms 1 / 3 / 5) is wrong at both
  // ends. The earlier refusal of `gate_smoothing_ms` as the ring's origin was
  // fitted on ONE leg of that sweep (0.42) and tested only against 1.0.
  //
  // This is the one lag in the vocal path with no genome field, which is why
  // six parameter sweeps missed it and why the origin hunt concluded "it is in
  // the plumbing -- architecture rather than a parameter". Correct, and this is
  // the line.
  float rate_fast_tau_ms;
};

// The plasticity interval is a real design constant, not a performance hack:
// decaying every eligibility trace on every tick is O(synapses) at 1 kHz,
// which is the one loop that would stop this scaling. Reward is integrated
// over the interval and applied once. Keep it well under tau_elig.

// DNA v20. When enabled, each reward term keeps its own running baseline and
// each module weights the four channels itself (DnaModule::nm_*). When
// disabled the four are summed against one baseline and one scalar reaches
// every synapse, which is exactly the v19 behaviour and bit-identical to it.
// DNA v22. Time constant of the pooling interneurons' estimate of their source
// module's activity. v21 reused `mean_rate_fast`, a one-second EMA, and that is
// the reason it did not work: the common mode that buries the object code moves
// trial-to-trial, and a constant offset is invisible to the classifier anyway
// because holdout_accuracy z-scores every dimension. Only the fast component
// matters. Real feedforward inhibition acts within about ten milliseconds.
struct DnaInterneuron {
  float tau_ms;
  uint32_t pad;
};

constexpr uint32_t kModulatorChannels = 4;

struct DnaNeuromod {
  uint32_t enabled;
  uint32_t pad;
};

struct DnaStdp {
  float a_plus, a_minus;        // trace increments
  float tau_plus_ms, tau_minus_ms;
  float tau_elig_ms;            // ~2000ms: the human-feedback latency window
  float eta;                    // reward-gated learning rate
  float reward_clip;            // |R| ceiling, so one poke cannot wipe a brain
  // DNA v16. Time constant of a slow per-synapse running mean of the
  // eligibility trace, subtracted before the trace is cashed in. 0 disables it
  // and reproduces v15 exactly.
  //
  // This is the reward baseline's trick applied one level down, and for exactly
  // the same reason. R(t) already has its running mean subtracted, because
  // otherwise the common-mode part of reward "walks every eligible synapse in
  // the same direction". The trace has the same disease and no such cure: on
  // `central->vocal` the eligibility pattern correlates **+0.93** between the
  // two objects, so almost all of what reward multiplies is a constant of the
  // wiring rather than anything about what the creature is looking at.
  //
  // Subtracting a per-synapse mean turns the correlation rule into a covariance
  // rule. What is left is the part of the trace that is unusual *for that
  // synapse*, which is the only part that can carry a condition.
  //
  // Why this rather than the `a_minus` route, which was measured first and
  // does raise the trace's conditionality a long way (0.576 -> 0.912): making
  // STDP more depression-dominant buys that by pushing the whole weight
  // distribution down, and the calibration echo falls 0.825 -> 0.675 with it.
  // A baseline subtraction is sign-neutral by construction — it removes a
  // common mode without biasing the drift — so it should not cost the drive.
  float elig_baseline_tau_ms;
  // DNA v37. The timescale of the per-neuron baseline burst rate that
  // burst-dependent plasticity reads its learning signal as a deviation from.
  // 0 disables the mechanism brain-wide, because without a baseline the signal
  // is a rate — non-negative at every neuron at every moment — and a rule that
  // can only potentiate is the failure mode v19 already paid for.
  //
  // Slow relative to the burst rate itself, which follows the 50 ms motor
  // readout constant: the baseline has to describe what this neuron ordinarily
  // does, not what it is doing now, or the deviation is always zero.
  float burst_baseline_tau_ms;
  // DNA v17. How much of the presynaptic module's *instantaneous population
  // mean* trace to subtract before the potentiation term reads it. 0 disables
  // it and reproduces v16 exactly; 1.0 subtracts the mean entirely.
  //
  // The rule this fixes is a product of two rates. Split each into its
  // population mean and that neuron's deviation from it:
  //
  //   e_ij ~ (mean_i + d_i)(mean_j + d_j)
  //        = mean_i*mean_j + mean_i*d_j + d_i*mean_j + d_i*d_j
  //
  // Only the last term is conjunctive — the one that says *this* input
  // together with *this* output. The first is pure common mode and it
  // dominates, which is why `dwprobe` finds 31% of what reward writes is
  // reproducible but object-independent, and why the eligibility pattern on
  // central->vocal correlates +0.93 between the two objects.
  //
  // Why the presynaptic *population* mean and not the v16 baseline. v16
  // subtracted a slow per-synapse running mean of the eligibility itself, and
  // it was refuted — credit fell to chance (0.503 against 0.570 raw), because
  // the object-dependent part is slow too and went with it. `projprobe` then
  // measured which centring actually recovers a code that pooling has buried:
  // subtracting each *trial's own population mean across neurons* restores
  // vision from 0.510 to 0.940 and central from 0.500 to 0.690, and it is
  // label-free so it cannot be leaking. This is that operation moved from the
  // measurement into the learning rule.
  float elig_pre_centre;
};

// Rate regulation. §3.1: "Homeostasis is mandatory" — a spiking net without it
// falls silent or saturates within minutes, and every result after that is
// noise.
struct DnaHomeo {
  float ip_rate;                // threshold step per Hz of rate error
  float threshold_min;
  float threshold_max;
  float w_max;                  // |weight| ceiling for excitatory synapses
  float scaling_rate;           // fraction of the excess corrected per pass
  // Synaptic scaling has a dead band: it acts only when a neuron's total
  // incoming weight leaves [birth/band, birth*band]. §3.1 asks it to keep
  // total input weight *bounded*, and a bound is not a setpoint. Implemented
  // as a setpoint it pins the exact quantity reward learning has to change,
  // and it wins — measurably: with a setpoint the rewarded and yoked babies
  // are indistinguishable; with a band they separate.
  float scaling_band;
  uint32_t interval_ticks;      // how often intrinsic plasticity + scaling run
  // Whether reward may retune inhibitory synapses as well as excitatory ones.
  // Potentiating an inhibitory synapse means *more* inhibition, so if
  // inhibitory activity happens to correlate with reward the module quietly
  // shuts itself down — a runaway with no restoring force. Off by default.
  uint32_t inhib_plastic;
};

// Growth (§3.4). Every field here is a guardrail: the point of the section is
// that a network which grows whenever it feels like it hides the fact that
// learning is broken, so each of the three trigger conditions has a number and
// none of them is optional.
struct DnaGrowth {
  uint32_t plateau_window_ticks;
  float epsilon;                // improvement below this counts as a plateau
  uint32_t insert_k;            // neurons added per growth event
  float saturation_rate_hz;     // module counts as saturated above this
  // The second half of "saturated": rate alone is not enough, because a module
  // can be busy and still have room to learn. A module is only saturated when
  // its incoming weights are also pressed against the ceiling — that is what
  // "little headroom" means, and it is the difference between a module that
  // needs more neurons and one that is merely loud.
  float saturation_weight;      // mean |w| / w_max above which headroom is gone
  // Whether the two bars above are required at all.
  //
  // They describe an *unregulated* network, and §3.1 makes regulation
  // mandatory: intrinsic plasticity drives every module's rate back to its
  // genome setpoint, and sleep downscaling pulls weights away from their
  // ceilings. Measured over 25 minutes of life, a healthy creature peaks at
  // 13.5 Hz against a 20 Hz bar and its share of edges near the ceiling *falls*
  // from 2% to nothing. So a literal reading of §3.4 condition 2 can never be
  // satisfied by a creature that §3.1 is working on, and the two clauses of the
  // requirements contradict each other.
  //
  // The resolution kept here: "little headroom" means the module cannot
  // explain any more of what happens next with the structure it has — which is
  // a plateau that persists while the creature is still wrong, not a hot
  // module with full weights. Set this back to 1 for the literal reading, and
  // for the behaviour every measurement before DNA v5 was taken on.
  uint32_t require_saturation;
  // How wrong the creature must still be for more neurons to be the answer.
  // Below this the forward model already explains what happens next, and a
  // brain that keeps growing after that is padding, not developing.
  float error_floor;
  // Consecutive growth events that fail to reduce prediction error before
  // growth gives up. This is §3.4's "growth without limits masks bugs" made
  // mechanical: if adding neurons is not helping, the flat neuron count goes
  // back to being evidence that learning is broken rather than hiding it.
  uint32_t patience;
  float new_weight;             // mean |w| of a grown neuron's synapses
  // Minimum gap between two growth events anywhere in the brain. A plateau
  // lasts as long as it lasts, and without this one flat stretch would grow
  // every module to its cap in a few seconds of simulated time.
  uint32_t refractory_ticks;
  uint32_t enabled;
};

// Myelination (§3.5) and sleep consolidation (§3.6). One struct because they
// are one mechanism seen at two timescales: traffic decides which edges are
// load-bearing, myelination speeds and protects those, and consolidation
// deletes what traffic never reached.
struct DnaConsolidate {
  // --- §3.5 myelination, continuous ---
  float traffic_tau_ms;         // leak of the per-edge traffic counter
  // Traffic at which an edge is half-myelinated. Traffic settles at roughly
  // (presynaptic rate in Hz) x (traffic_tau in seconds), so this is quoted in
  // the same units: at tau 10 s, a half of 50 means a 5 Hz axon.
  float traffic_half;
  float delay_floor_frac;       // shortest delay, as a fraction of the birth delay
  // Per-edge learning rate floor. A fully myelinated edge learns at this
  // fraction of eta: the pathway is consolidated and protected from being
  // overwritten, which is §3.5's defence against catastrophic forgetting.
  float eta_floor_frac;

  // --- §3.6 sleep, discrete passes ---
  float downscale;              // every weight is multiplied by this per pass
  // How far downscaling may erode a neuron's afferent budget, as a fraction of
  // what its structure entitles it to. Without a floor the multiplier compounds
  // over every sleep bout of a long life and the creature quietly fades: there
  // is no waking mechanism that restores total weight, because synaptic scaling
  // is silent inside its band and reward-modulated STDP is signed. This is the
  // restoring force, and it is a bound rather than a setpoint for the same
  // reason scaling_band is.
  float downscale_floor;
  float prune_weight;           // |w| below this, and quiet, is prunable
  float prune_traffic;          // traffic below this counts as negligible
  // DNA v38. Competitive pruning: a synapse whose |w| is below this fraction of
  // the MEAN |w| over its target neuron's afferents is removed, whether or not
  // it is idle. 0 is off and is the pre-v38 rule exactly.
  //
  // The absence of the idle test is the mechanism, not an oversight. Pruning
  // has always been "weak AND idle", and an exuberant tract fails the second
  // test everywhere: every synapse carries traffic because its source fires.
  // Development does not wait for a synapse to fall silent — it removes the
  // ones that lost to their neighbours on the same postsynaptic cell, which is
  // a comparison and not a threshold.
  //
  // Read it as a fraction: 0.5 removes afferents under half their target's
  // mean, which for a symmetric distribution is a large minority, and 1.0 would
  // remove everything below the mean and is almost certainly too much. It runs
  // once per sleep pass, so the effect compounds across a life.
  float prune_compete;
  // How many afferents a target needs before competition applies to it at all.
  // Without this, a neuron down to two inputs would keep losing the weaker of
  // them every sleep and end up disconnected — which the neuron pruner would
  // then remove, so a mechanism meant to sharpen a tract would quietly delete
  // it. Competition is only meaningful among enough candidates to have a
  // meaningful mean.
  uint32_t prune_compete_min_in;
  uint32_t replay_episodes;     // high-reward episodes kept and replayed
  uint32_t replay_ticks;        // how long each replayed episode is presented
  float replay_threshold;       // effective reward above which one is worth keeping

  // --- DNA v55: WHAT AN EPISODE CONTAINS ------------------------------------
  // The shipped replay stores a cue and the reward it earned, and pays that
  // scalar out again at the end of the replayed episode. For a value that is
  // enough. For a POLICY learned by node perturbation it is structurally not:
  // the cash-in is `u = step * perturb_[i]`, and during replay `perturb_[i]` is
  // whatever noise happens to be there now, so `E[u] = step * E[perturb] = 0`.
  // Replay writes zero drift and non-zero variance -- it rehearses the cue and
  // reinforces nothing, which is the opposite of consolidation.
  //
  // 1 makes an episode store the EXPLORATION as well: the perturbation vector
  // that was live when the reward landed. Replay restores it just before paying
  // the stored reward out, so the existing cash-in reproduces the original
  // update instead of crediting fresh noise. An episode becomes "this is what I
  // heard, this is what I tried, this is what it earned" -- which is the node
  // perturbation analogue of an episodic memory, and the minimum an episode has
  // to contain for replay to consolidate a policy at all.
  //
  //   0 — cue + reward. Bit-identical to v54.
  //   1 — cue + exploration + reward.
  uint32_t replay_credit;
  uint32_t interval_ticks;      // how often a sleeping brain runs a pass
  uint32_t enabled;
  uint32_t pad;
  // DNA v86, THE FIXED ROW SHARE (ROADMAP, "FIXED-SHARE GENOME FIELD DRAFT"). Under
  // `pad` 8 the table cash-in sends this fraction rho of each step to the active
  // word's row and the rest to `bias_`: probes 17-19's branch (pad 7 with its gain
  // forced to 2 rho) with no estimator. Strictly inside (0, 0.5) under pad 8, and
  // exactly 0 under every other pad. 0.5 would be the factored cash-in (pad 1).
  float row_share;
  // DNA v87, THE ZERO-SUM ROW (ROADMAP, "§114 DRAFT"; probes 22-23's switch). Under `pad`
  // 9 the table cash-in gives `bias_` the whole step and the rows only a contrast: +rho·v
  // on the active word, −rho·v/(slots − 1) on each other, so the rows sum to zero. Inside
  // (0, 0.5] under pad 9 (the probed range), and exactly 0 under every other pad.
  float zero_sum;
  // DNA v89, THE ROW STEP (ROADMAP, "§116 DRAFT"; probe 47's rows arm). Under `pad` 8 the
  // active word's row takes row_step times its share rho·v of each step, and `bias_` keeps
  // the shipped (1 − rho)·v. 0 is off. Otherwise only under pad 8, finite and strictly above
  // 1 (1 is the shipped branch bit for bit), and never beside a reader of the rows that
  // probe 47's switch refused (meta_commit, meta_flow, any module's ip_bias_gain, ctx_param).
  float row_step;
};

struct DnaDrives {
  float hunger_rate, comfort_decay, fatigue_rate;
  float curiosity_weight;
  float w_external, w_hunger, w_comfort;
  // Time constant of the running reward expectation. Learning is driven by
  // R - E[R], not by R: a creature that is praised constantly should learn
  // nothing from being praised again. Without this, the mean reward multiplies
  // the mean eligibility and every synapse in the brain drifts together —
  // motion, but not learning.
  float reward_baseline_tau_ms;
  // Sleep (§3.6). Fatigue is the only drive with no way back down on its own:
  // rest is what discharges it, and rest is a state, not a decay constant.
  float fatigue_recovery;       // per ms while asleep
  float sleep_threshold;        // fatigue at which the baby drops off
  float wake_threshold;         // and the lower level at which it wakes again
  // DNA v85 (§82). Dreaming: self-generated sensory experience during sleep,
  // as distinct from the replay this creature has had since §3.6. Replay
  // re-lives a STORED episode and measuring it found nothing (`interleave`,
  // 0.3 SE). A dream is a sound the creature makes and hears while the room
  // stays shut out, which is the arm it has never had.
  //
  //   0  OFF, and this is what ships. Sleep shuts the glottis exactly as before.
  //   1  FROZEN. The voicing valve opens but the decoder stays frozen, so the
  //      creature drones its last awake posture: self-generated sound with NO
  //      CONTENT. This is §82's control, and it is a better one than muting the
  //      ear, because it holds "hears its own voice asleep" fixed.
  //   2  GENERATED. The decoder runs too, so postures evolve from the sleeping
  //      network's own activity: self-generated sound WITH content.
  //
  // It takes the slot the padding float held, so no offset in this header
  // moves, `kDnaVersion` does not change, and a genome that never mentions
  // `dream` compiles to the same bytes it did before.
  float dream;
};

// The cochlea (§5.2). Window and hop live here rather than as host constants
// because they set the frame rate the auditory module is born expecting.
struct DnaAudio {
  uint32_t sample_rate;         // 16000
  uint32_t window;              // 512 samples
  uint32_t hop;                 // 256 = 50% overlap
  uint32_t mel_channels;        // 24
  float mel_low_hz, mel_high_hz;
  float floor_db;               // log-compression floor
  // How loud the creature is to itself. §5.3 makes babble "motor noise shaped
  // by the curiosity drive", and curiosity is prediction error on the next mel
  // frame — so without a path from the larynx back to the cochlea that
  // sentence describes nothing. 0 restores the deaf creature every measurement
  // before DNA v6 was taken on.
  float self_gain;
  float gain;                   // injected current per unit normalised energy
  // DNA v69. Delay, in ms, on the creature's own voice before it reaches its own
  // cochlea. Appended at the end, default 0.0, and at 0.0 the mix is the same
  // float it always was -- the pinned hash does not move.
  //
  // WHY IT EXISTS, AND THE CONSTANT IS DERIVED. The 3 Hz ring is a negative
  // feedback loop through this path with two lags, `rate_fast_tau_ms` (50) and
  // `gate_smoothing_ms` (60). At the geometric-mean frequency those two supply
  // EXACTLY 90 degrees of phase, so the loop is 90 degrees short of the 180 it
  // needs to oscillate rather than merely ring. Two lags can only reach 180
  // asymptotically, where the gain has already fallen to zero; a pure DELAY
  // supplies unbounded phase at finite attenuation.
  //
  // The delay that closes the gap is a QUARTER OF THE RING'S OWN PERIOD:
  //   d = (pi/2) / w0, w0 = 1/sqrt(0.050*0.060) = 18.26 rad/s  ->  d = 86 ms.
  //
  // At that point |L| = 1.00 and the loop self-sustains AT 2.91 Hz; past it the
  // crossing moves DOWN in frequency (2.65 Hz at 100 ms, 2.04 at 150, 1.24 at
  // 300), which is the dose-response that distinguishes a delay-driven
  // oscillator from the resonance already there.
  //
  // NOT A BIOLOGICAL CLAIM. Real auditory feedback is 10-30 ms, well under the
  // threshold, so this prices a mechanism rather than proposing the creature
  // should have one -- the same footing as the credit oracle.
  float self_delay_ms;
  // DNA v83. THE SYNTHESISER ONLY EVER HAD TWO FORMANTS AND A FIXED BANDWIDTH.
  //
  // `VocalDecoder` computes nine parameters and `VocalParams` exposes them, but
  // `VowelSource::render` took f0, f1, f2 and amplitude, with `const float bw =
  // 90.0f` for both resonators. So f3, bw1, bw2 and bw3 were commanded by the
  // creature, shown on the panel, written to the journal -- and thrown away
  // before anything was heard. §41 measured seven independent steerable axes at
  // the larynx and then found four of them reach no ear, the creature's own
  // included. The air carried f0, f1, f2 and nothing else.
  //
  // BOTH SHIP AT 0.0 AND 0.0 IS THE OLD CODE LITERALLY, not the old code's value
  // recomputed: at zero the third resonator is never evaluated and `bw` is the
  // same constant, so bit-identity is by construction rather than by a
  // floating-point argument. The pinned hash does not move. Same footing as
  // `self_delay_ms` above and `context_source`.
  //
  // GAINS RATHER THAN FLAGS, because an axis needs a dose and not a switch
  // (`aibaby-liveness-is-not-dose`). `render_f3_gain` is the third resonator's
  // weight in the output mix, 1.0 putting it level with f1 and f2.
  // `render_bw_gain` interpolates each resonator's bandwidth from the old fixed
  // 90 Hz toward the commanded one, so 1.0 is "the creature's bandwidths mean
  // what they say".
  //
  // NOT A FREE LUNCH, and it is the reason these default off: turning either on
  // changes what every creature hears of ITSELF, because `self_gain` is on. Any
  // result compared across this boundary is comparing two different creatures.
  float render_f3_gain;
  float render_bw_gain;
};

// The retina (§5.1). As with the cochlea, the sampling itself is host code and
// only the *shape* of the result is heritable: a foveated field of
// centre-surround cells, ON and OFF, arriving at a fixed frame rate.
//
// Foveation is not a saving here, it is the encoding. A uniform 64x64 grid
// would be 4096 numbers for a creature whose whole data budget is a few
// thousand interactions; spending the acuity where the baby is looking and
// coarsening outward is what makes the field describable in ~176.
struct DnaVision {
  uint32_t frame_size;      // the grayscale square the host delivers
  uint32_t fovea_size;      // central region sampled at full acuity
  uint32_t fovea_grid;      // ganglion cells across the fovea
  uint32_t ring_grid;       // cells across each peripheral ring
  float center_sigma;       // DoG centre, in cell pitches
  float surround_sigma;     // DoG surround, likewise
  float contrast_gain;      // DoG response that reads as full scale
  float contrast_floor;     // below this a cell has nothing to say
  // DNA v34. The same threshold, but for AIMING rather than for seeing.
  //
  // `contrast_floor` does double duty: `AuditoryEncoder`'s visual twin uses it
  // as the per-cell silence floor, and the gaze controller uses it to decide
  // whether anything is worth looking at. Those are different jobs and they
  // want different numbers. Perception should be conservative — a cell with
  // nothing to say should say nothing. Acquisition should be twitchy, because
  // the cost of a wasted saccade is one frame and the cost of not looking is
  // never seeing the object at all.
  //
  // Splitting them is what a retinotectal pathway is for: the colliculus drives
  // saccades from signals the geniculate pathway cannot yet resolve into a
  // shape. Set equal to `contrast_floor` for the pre-v34 creature exactly.
  float gaze_contrast_floor;
  // DNA v46 — a shape bank, the visual analogue of the cochlea.
  //
  // 0 is off and is bit-identical to v45: the retina emits its centre-surround
  // ON/OFF responses and nothing here executes.
  //
  // Non-zero replaces them with this many RADIAL MASS channels: the host
  // segments the frame, finds the object's own centroid, and reports what
  // fraction of it lies in each normalised annulus, radius scaled by the
  // equivalent-circle radius. Ordered, coarse, translation-free and
  // scale-free, which is what the retina's code is not.
  //
  // The reason it exists is measured. `projprobe` says the object's code dies
  // in a sparse tract where the word's survives; the per-knob table says it
  // dies again at the larynx; the oracle arm says it is present but carried
  // with no axis. `shapeprobe` then encoded candidate banks the way mel is
  // encoded and pooled them: the shipped retina goes into a d=0.40 tract at
  // 0.920 and comes out at 0.570 mean, and this bank comes out at 0.960, with
  // a word control lit at 1.000 and a channel-count control at 0.495 on four
  // seed families.
  //
  // It REPLACES rather than joins the retinotopic code, so a creature with it
  // on is a shape-only eye. The gaze controller still works — it reads the DoG
  // cells, which are still built and still sampled — but any structured visual
  // wiring (kGabor, kCurvature) has no cells to index and the panel's cell view
  // divides the count by two and will read half.
  //
  // **M2 was expected not to survive this and does: 100% against the
  // retinotopic eye's 98%**, once an empty field reads as empty (see
  // `Retina::present_radial`, where the first version did not and M2 read
  // 0.57). Predicting the loss and being wrong is worth leaving in place.
  uint32_t radial_bins;
  float gain;               // injected current for one latency spike
  float frame_hz;           // camera frames the module is born expecting
  // Latency coding (§5.1): a cell at full contrast fires at the top of the
  // frame and a barely-responding one fires this much later. The intensity is
  // in *when* the spike happens, which is the quantity STDP is built to read —
  // a rate code would hand the same information to the module as a number of
  // spikes, and the timing structure reward has to bind to would be gone.
  float latency_ms;
  // DNA v31. Pointing the eye, second attempt. `gaze_rate_hz` 0 never moves it
  // and is the v30 creature exactly.
  //
  // Two changes from v27, and each is aimed at a specific reason that one
  // missed by an order of magnitude.
  //
  // **Aim at the peak-responding cell, not the response-weighted centroid.** A
  // centroid over every cell averages the object with everything else in view,
  // and the periphery is where that hurts: a coarse ring cell that merely
  // overlaps the object still contributes, and it contributes *its own centre*,
  // which can be half a frame away. The peak cell is a worse estimator of where
  // the object's middle is and a far better one of where the object is at all.
  //
  // **Iterate.** v27 fired one open-loop jump every saccade period. This
  // corrects a fraction `gaze_gain` of the estimated error every re-aim, so
  // three re-aims at 0.7 leave 2.7% of the initial error — 0.3 px from a 12 px
  // start. Precision then comes from repetition rather than from any single
  // estimate being good, which is what real oculomotor control does and is why
  // a coarse peripheral estimate is enough to start with.
  //
  // The two together buy the third thing v27's post-mortem asked for without
  // needing a field for it: once the object is inside the fovea, the
  // peak-responding cell *is* a foveal cell, so the final correction is made at
  // 2x2 px resolution automatically.
  float gaze_rate_hz;   // how often the eye re-aims; 0 = never
  float gaze_gain;      // fraction of the estimated error corrected per re-aim
  // The peak cell alone is the wrong target and the first run said so in one
  // number: the eye settled ~5.4 px from the toy at *every* scatter level,
  // including 1.0 px, where it made things worse. A fixed error independent of
  // where the object is is not a convergence failure, it is convergence onto
  // the wrong point — and the wrong point is the object's **edge**. A
  // difference-of-Gaussians cell reports contrast, so the strongest response to
  // a disc is on its boundary, one radius (6-7 px here) from its middle.
  //
  // So aim at the centroid of the cells responding at least this fraction of
  // the peak. That is the synthesis of the two failures: v27's centroid was
  // over *every* cell and got diluted by a periphery that merely overlapped the
  // object, while a single peak cell is local but sits on an edge. A centroid
  // over the peak's neighbourhood is local *and* centred.
  //
  // 1.0 is the pure-peak behaviour and 0.0 is v27's whole-field centroid, so
  // this one number spans both previous attempts and the space between them.
  float gaze_peak_frac;
  // DNA v33. How far from the peak cell a cell may sit and still join the aim
  // centroid, in pixels. 0 = unlimited, which is the v31 rule exactly, and it
  // SHIPS AT 0 — this mechanism was built against a hypothesis and the
  // hypothesis was wrong. Kept because the refutation is worth more than the
  // field costs, and because the measurement below is the one that says where
  // peripheral acquisition actually breaks.
  //
  // The hypothesis. v31's neighbourhood is a MAGNITUDE test and nothing else:
  // every cell above `gaze_peak_frac` x the peak is averaged in, wherever it
  // sits on the retina, even though the comment above calls it "the peak's
  // neighbourhood". So with the toy outside the fovea, foveal cells clearing
  // the same bar on noise should drag the aim back to the layout centre — and
  // the symptom fits, because at scatter 0.25 the eye re-aims 133 times and
  // moves 0.7 px.
  //
  // The measurement, and it is a clean no:
  //
  //   radius   INSIDE the fovea      OUTSIDE it
  //   0 (v31)  0.870, gaze 1.3 px    0.440, gaze 11.4 px
  //   6        0.740, gaze 4.5 px    0.480, gaze 12.7 px
  //   10       0.640, gaze 2.5 px    0.460, gaze 11.4 px
  //   16       0.830, gaze 1.3 px    0.440, gaze 11.4 px
  //   24       0.870, gaze 1.3 px    0.440, gaze 11.4 px
  //
  // Outside the fovea the gaze error does not move at ANY radius, and inside
  // it a tight radius makes aiming worse — cutting the neighbourhood down
  // throws away the cells that centre the estimate on a DoG edge response.
  //
  // What it rules out, which is the useful part. The eye is not being dragged
  // off a good estimate; there is no estimate. `fixed` reads vision 0.540 at
  // 12.1 px, which is chance, so the retina does not localise the toy out
  // there at all and no aiming rule can help. Peripheral acquisition is a
  // RETINA problem — coarser rings that actually respond, or a separate
  // low-acuity channel for acquisition the way a retinotectal pathway is —
  // and not a controller problem. Do not tune the controller for it again.
  float gaze_peak_radius;
};

// Reward-modulated motor exploration (LMAN).
//
// §5.3 makes babble "motor noise shaped by the curiosity drive", and until now
// the noise half of that was a constant: every module drew its spontaneous
// drive from noise_amp and never varied it. A constant exploration rate is the
// one thing that cannot converge — the creature is exactly as random after
// being praised a hundred times as it was on its first babble.
//
// A zebra finch does not work that way. LMAN *injects* variability into the
// motor pathway rather than tolerating it, and the injection is gated by how
// well things are going: undirected practice is variable, directed song is
// stereotyped, and lesioning LMAN abolishes both the variability and the
// learning. Exploration that collapses on success is what turns a lucky
// vocalisation into a habit.
//
// That is also why this is worth building *after* per-module homeostasis rather
// than instead of it. Homeostasis regulates a module's firing *rate*, and
// collapsing variability changes *which posture* the larynx keeps returning to.
// Those are different quantities, so the memory stops being a weight that has
// to out-argue the regulator every session.
struct DnaExploration {
  // Two windows on total reward, and their difference is the performance
  // signal. It has to be a difference: the creature's reward baseline chases
  // its own reward with an 8 s time constant, so the prediction error the
  // synapses see averages to zero by construction and cannot tell "doing well"
  // from "doing badly". Fast above slow means things are going better than they
  // have been lately, which is the moment to stop experimenting.
  float fast_tau_ms;
  float slow_tau_ms;
  float sensitivity;            // how hard that difference moves exploration
  float floor;                  // most stereotyped the creature may become
  float ceiling;                // ...and most exploratory. 1.0 is plain noise_amp
  // What replaces the variability when exploration closes, as a fraction of
  // noise_amp — and without it the mechanism does not model LMAN, it models a
  // lesion.
  //
  // In this creature the motor module's spontaneous drive *is* its babble:
  // neurons fire on the positive excursions of a zero-mean noise term, so
  // shrinking the amplitude does not make the larynx stereotyped, it makes it
  // silent. Measured, and unambiguously: at sensitivity 500 five of nine
  // creatures produced too few vocalisations to score at all.
  //
  // A songbird does not have this problem because the variability and the drive
  // come from different places — HVC drives RA reliably and LMAN adds variance
  // on top. This is the HVC term. As exploration closes, the variance it
  // removes is handed back as steady depolarisation, so what falls is how
  // *unpredictable* the larynx is and not how much it moves. Around 0.5,
  // because that is the mean positive excursion of the uniform noise being
  // replaced.
  float drive_compensation;

  // --- directional exploration: node perturbation ---------------------------
  // The scalar gain above shrinks variability in every direction at once, which
  // is neither what LMAN does nor how a creature converges on anything. This is
  // the part that *steers* it.
  //
  // Each neuron keeps a decaying trace of its own recent perturbation — the
  // actual random numbers it was given — and when reward arrives its
  // excitability moves along that trace, scaled by the reward. A perturbation
  // that preceded a better-than-expected outcome is kept; one that preceded a
  // worse one is undone. Averaged over many perturbations this is an unbiased
  // estimate of the reward gradient with respect to each neuron's excitability,
  // which is why it works with no model of the vocal tract and no gradient
  // through the synthesiser (Fiete & Seung; it is also the standard account of
  // LMAN's instructive signal to RA).
  //
  // The reward it multiplies is the *centred* one — reward minus its running
  // expectation — and that is not a detail. Uncentred, every neuron's bias
  // would drift in the same direction at once, which is motion rather than
  // learning. Note this is the opposite requirement to the two windows above,
  // where centring was exactly what made the signal useless.
  float perturb_tau_ms;         // how long a perturbation stays creditable
  float perturb_rate;           // learning rate; 0 disables the whole mechanism
  float perturb_max;            // |bias| ceiling, or one lucky moment runs away

  // --- DNA v51: a context-indexed bias --------------------------------------
  //
  // How many separate excitability tables each neuron keeps, one per context.
  // 0 and 1 are both "the shared bias this creature has always had", and 0 is
  // bit-identical to v50.
  //
  // WHY THIS AND NOT ANOTHER LEARNING RULE. This project has stated the same
  // diagnosis twice, in contradiction. `vocallearn` concluded that node
  // perturbation cannot be conditional *because a per-neuron bias is a
  // constant*. The post-mortem on node perturbation cashed onto synapses
  // retracted that — "expressiveness was never the problem, variance is" —
  // after the synaptic version cut irreproducible learning noise 65% -> 8% and
  // still could not carry G2.
  //
  // Both are right, and Werfel, Xie & Seung (Neural Computation 2005) reconcile
  // them: learning time scales with the NUMBER OF PARAMETERS being estimated,
  // so perturbing weights is slower than perturbing nodes by the ratio of
  // synapses to neurons. The synaptic version bought expressiveness at roughly
  // sixteen times the parameter count and paid for it in variance. **The
  // parameterisation that is expressive AND cheap was never tried**, and this
  // is it: one bias per neuron per context is 2x the parameters, not 16x.
  //
  // WHAT IT IS, ANATOMICALLY. Fee & Goldberg's account of the songbird has the
  // conditional map learned outside the motor population: Area X receives HVC's
  // timing signal and a collateral of LMAN's exploratory signal, learns under a
  // dopaminergic performance error (Gadagkar et al., Science 2016), and biases
  // the motor population from outside. HVC's code is sparse and near-one-hot in
  // time, so a basal-ganglia stage driven by it and biasing the larynx **is** a
  // context-indexed bias table. This is that architecture reduced to its
  // computational core, with the sparse code supplied by a `kContext` module
  // rather than grown.
  //
  // WHY IT IS BUILDABLE NOW AND WAS NOT BEFORE. `ctxbias` measured the two
  // things this depends on. A bias arriving on neurons other than the ones
  // carrying the lesson costs the exploratory pathway nothing (+34.0 -> +31.2),
  // where DNA v47's context tract and v50's regulator both charged for
  // arriving — so the delivery route is free. And the same oracle on `central`
  // moves the voice not at all, so the table has to bias the larynx directly.
  // **The context module needs no projection whatsoever**: it is read as an
  // INDEX, not as drive, which is why this costs the larynx nothing at all
  // where v47 cost it everything.
  //
  // THE INDEX is the argmax over the `kContext` module's slices, by mean rate.
  // With no such module, or with every slice silent, there is no context and
  // the shared bias is used alone — which is what makes a genome without one
  // bit-identical to v50 and leaves G2 exactly as it was.
  //
  // THE CASH-IN goes to the active context's table, or to the shared bias when
  // there is no context. The two lessons therefore never touch the same
  // parameter, which is the entire point: `retain` measured a conflicting
  // lesson wiping a taught sound to 0.22 while `capacity` measured two
  // orthogonal lessons coexisting at 0.84, and Heald, Lengyel & Wolpert (Nature
  // 2021) say those are one computation — experiences assigned to one context
  // overwrite, experiences assigned to two do not. Naming is the conflicting
  // case by construction, and an index is what converts it into the other one.
  //
  // THE BAR IS ALREADY MEASURED, which is unusual here and is the point of
  // having run `ctxbias` first: an oracle bias steers the voice 236 Hz of F1,
  // 51% of the gap between the two words. A context-indexed bias that reaches a
  // small fraction of that says the estimator cannot find a conditional optimum
  // even when one is REPRESENTABLE — a firmer closure of G3 than anything on
  // file, because every earlier null had a delivery excuse and this one does
  // not.
  uint32_t context_slots;

  // --- DNA v52: where the context index comes from --------------------------
  // v51 worked — `areax` measured 112.9 Hz of dF1 against 27.1 with the table
  // shared — but the index it was keyed on was written by the HOST from the
  // word label. That is an oracle, and it is the honest limit on the result.
  // For naming, the creature has to derive the index from its own state.
  //
  //   0 — the kContext module's slices, argmax by rate. DNA v51, unchanged.
  //   1 — the LARYNX's own slices, argmax by rate, over the neurons OUTSIDE
  //       the two articulator groups the F1/F2 readout is scored on.
  //   2 — DNA v53. A COMPETITIVE partition of the AUDITORY code, learned online
  //       with no labels, formed while the word plays and LATCHED afterwards.
  //
  // WHY 2 EXISTS AND WHY IT IS NOT 1 WITH A DIFFERENT MODULE. `partprobe`
  // measured every candidate read-only, on identical trials and splits:
  //
  //   the ear, supervised                     1.000
  //   the ear, batch k-means (no labels)      1.000
  //   the ear, ONLINE competitive + conscience 1.000   <- what 2 runs
  //   the ear, online competitive, no conscience 0.584
  //   the ear, A FIXED CUT (rule 1's rule)     0.466   <- CHANCE
  //   the larynx, best unsupervised            0.670
  //
  // **Moving rule 1's index to the ear would sit at chance.** A fixed
  // equal-halves cut of a roughly tonotopic array does not separate two vowels;
  // their formant PATTERN does, and finding it needs a learned boundary. That is
  // the opposite of what the larynx rows say, where learned beats fixed by
  // +0.062 and neither is enough.
  //
  // THE CONSCIENCE IS NOT AN EXTRA KNOB, it is the difference between 0.584 and
  // 1.000. A unit that wins early becomes the running mean of what it won, and
  // in high dimensions a mean is nearer every point than any single point is, so
  // it keeps winning and the other unit starves — DeSieno's dead unit, which
  // killed 78% of random inits here. Penalising a unit for exceeding its share
  // fixes it, and **this creature already runs that fix**: per-module
  // homeostasis drives each unit toward a target rate and DNA v32's lateral
  // competition is what makes them compete at all.
  //
  // Nothing in it is a guessed constant. The penalty is expressed in the data's
  // own distance units (the running mean distance from a sample to its winner)
  // and the fair share is 1/K for K contexts, which is arithmetic. The learning
  // rate is MacQueen's 1/wins, so each prototype is the running mean of the
  // words it has won.
  //
  // ONE UPDATE PER WORD, not per tick. The rate vector is accumulated while the
  // source is active and the competition is run once on the falling edge, which
  // is what `partprobe` scored (one feature vector per trial) and what keeps
  // 1/wins meaningful — per-tick wins would drive the rate to zero within a
  // single word and freeze the prototypes on noise.
  //
  // AND IT LATCHES, which is the other half. `ctxsrc` reads the ear at 1.000
  // while the word plays and 0.541 once it stops, and that decay looked fatal
  // only under the assumption that the index is RECOMPUTED when reward lands.
  // It is not: the index is formed at the end of the word and held until the
  // next word, so the context is "the last thing I heard" — which is what a
  // context is in Heald, Lengyel & Wolpert's account. `ctx_present_` therefore
  // stays true once anything has been latched, so the cash-in reaches the
  // latched context's table rather than the shared bias.
  //
  // Why the larynx and not the ear. `ctxsrc` measured every candidate carrier
  // in the window where reward actually lands — the 800 ms AFTER the word
  // stops — and the ear is at 0.541 there while the articulators are at 0.740.
  // The voice carries the word BETTER once the word has ended (0.818) than
  // while it plays (0.510), which is a delayed copy: the motor state is the
  // only thing in this creature that holds a context across the silence. It is
  // also, at 0.740 against a derived bar of 0.75, only just not enough — which
  // is why the direct measurement is now cheaper than the proxy.
  //
  // Why OUTSIDE groups 2 and 3. Those are F1 and F2, the pair the bias table
  // steers and the score is computed from. An index read from them would be
  // read from the very quantity the mechanism is changing, and the arm would
  // measure a feedback loop rather than a context. `ctxbias` already separated
  // these two populations for exactly this reason: its `offaxis` arm put the
  // same ramp on groups the score does not read, and it arrived in full and
  // scored zero.
  //
  // The rule is the SAME argmax v51 already runs, over a different population.
  // No new state, no new constant, no new learning: the whole change is which
  // neurons the loop walks. That matters because `ctxsrc`'s 0.740 is the upper
  // bound of a SUPERVISED held-out readout, and a fixed unsupervised partition
  // can only do worse — so this field buys a measurement, not an expectation.
  uint32_t context_source;

  // --- DNA v54: HOW the context bias is PARAMETERISED -----------------------
  // Werfel, Xie & Seung 2005: node perturbation's learning time scales with the
  // number of parameters estimated. That law is already load-bearing here -- it
  // is the argument that took v51 from ~4000 synaptic parameters down to 252 and
  // produced the first conditional effect on this creature's voice. It was never
  // applied a second time.
  //
  // `boundprobe` says why a second application is the move: after ~4900 trials
  // the aligned and useless directions grow at IDENTICAL exponents with the shape
  // frozen, which is node perturbation sitting on its variance floor. Seven routes
  // to a bigger bias are priced and closed, and every one of them tried to make
  // the bias larger. None tried to make it cheaper to estimate.
  //
  //   0 — one bias per neuron per context. 126 x 2 = 252 parameters. DNA v51,
  //       and bit-identical to it.
  //   1 — one GAIN per articulator group per context, applied to the centred
  //       position ramp within that group. kVocalGroups x 2 = 18 parameters,
  //       fourteen times fewer.
  //
  // WHY THE RAMP IS NOT CHEATING, which is the obvious objection. The larynx
  // reads each articulator group as a rate-weighted CENTROID over neuron index,
  // so a zero-mean ramp across a group is not a hint about the answer -- it is
  // the readout's own coordinate. A uniform lift of a group is invisible to a
  // ratio, and `ctxbias` measured that the ramp shape delivers 236 Hz through
  // this exact readout. Mode 1 expresses the parameter in the coordinates the
  // thing being steered actually responds to, and drops the 234 directions that
  // a centroid cannot see.
  //
  // AND IT IS THE SAME ESTIMATOR, not a new rule. The gradient with respect to a
  // group's gain is the projection of the per-neuron node-perturbation estimate
  // onto that group's ramp: `d gain[c][g] = step * sum_i ramp(i) * perturb_[i]`.
  // Same perturbations, same reward, same cash-in. Only the projection is new,
  // which is what makes this a test of the parameterisation and of nothing else.
  //
  // NOTE FOR ANY COMPARISON: `aligned`, `common` and `gain` are NOT comparable
  // across modes. Mode 1 forces alignment by construction -- `common` is exactly
  // zero because the ramp is zero-mean. The gate has to be on delivered dF1.
  uint32_t ctx_param;

  // --- DNA v41: metaplastic consolidation -----------------------------------
  // The rule above is an unbiased gradient estimate, and `driftprobe` measured
  // what that costs. A neuron with no effect on the current lesson's reward has
  // a covariance of exactly zero with it — the rule is already telling it "you
  // get nothing" — but it cannot say so on any single sample. It says it as
  // zero-mean NOISE, and zero-mean noise applied to a standing bias is a random
  // walk. Measured on the larynx: while one vocal group is being taught, the
  // OTHER group diffuses just as hard (0.0164 against 0.0160) with nine times
  // less directional motion, and that diffusion is what erodes the older lesson.
  //
  // So the missing machinery is not a better third factor. Every attempt at one
  // here has been refuted — burst plasticity (v37), the dendritic microcircuit
  // (v40), plateau gating (v29) — and if the covariance is already right, they
  // were all answering a question the learning rule had answered. What is
  // missing is a way to stop moving what has already been decided.
  //
  // Each neuron keeps two running moments of its OWN bias updates, and their
  // ratio is a purely local estimate of how much of what it is being told is
  // signal:
  //
  //   snr = E[u]^2 / E[u^2]        1 = every update agrees, 0 = pure noise
  //
  // Plasticity is gated on that, so a neuron receiving a consistent gradient
  // learns at full rate and one receiving noise is quieted toward `meta_floor`.
  // This is metaplasticity in Fusi's sense — the plasticity of a synapse
  // depending on its own history of change rather than on any signal from
  // elsewhere (Fusi, Drew & Abbott 2005; Benna & Fusi 2016) — and it is the
  // per-neuron version of exactly the statistic `driftprobe` reads per group.
  //
  // It needs no credit assignment, no third factor and no teacher, which is why
  // it is a different class from everything in the conditioning fence.
  // Counted in REWARD EVENTS, not milliseconds, and that is not cosmetic. The
  // moments may only advance when reward actually arrived: updating them on
  // every plasticity interval would decay E[u]^2 faster than E[u^2] through a
  // quiet stretch, so the SNR would fall to zero from silence alone and the
  // gate would quiet every neuron almost all the time. The question this
  // statistic asks is "of the rewards I have had, how consistently did they
  // point the same way", and silence is not evidence either way.
  float meta_window;            // reward events in the window; 0 disables
  float meta_floor;             // plasticity left to a neuron whose updates are noise
  float meta_ref;               // the SNR that already counts as fully consistent

  // The SECOND way of asking the same question, and the cheaper one. The bias
  // IS the accumulated evidence: a neuron driven consistently walks away from
  // zero, one fed noise stays near it, and the distance is integrated over the
  // whole lesson rather than over a window. That matters, because the moment
  // ratio above has a noise floor of 1/meta_window and a lesson holds only a
  // few thousand reward events, so it has almost no headroom to work in.
  //
  // Plasticity falls with how far this neuron has already committed:
  //
  //   gate = 1 - (1 - meta_floor) * meta_commit * |bias| / perturb_max
  //
  // A neuron that has learned something is hard to move; a fresh one is free.
  // That is Fusi's cascade in its simplest form and it costs no state at all,
  // because the quantity it reads is one the kernel already keeps. It is also
  // the standard soft-bound on a weight, arrived at from the other direction.
  //
  // Independent of the moment gate: a genome may run either, both or neither.
  float meta_commit;            // 0 disables; 1 is the full brake at |bias| = max

  // The THIRD way, and the one that is actually Benna & Fusi's. Both gates
  // above work by refusing updates, which is why the commitment brake costs 14%
  // of the learning rate: a gate cannot tell "this neuron should stop" from
  // "this neuron is still working", so it slows both.
  //
  // This one refuses nothing. The bias becomes the fast variable of a
  // two-compartment chain, coupled to a slow one that stores:
  //
  //   bias  += flow * (slow - bias)
  //   slow  += flow * ratio * (bias - slow)
  //
  // A random walk injected into `bias` becomes an Ornstein-Uhlenbeck process
  // with bounded variance instead of one that wanders without limit, so the
  // DIFFUSION `driftprobe` measured decays away on its own. Sustained drive is
  // not damped the same way: it drags `slow` with it, the pair settles at the
  // driven value, and with no drive at all the two converge and stay — so what
  // a lesson bought is kept rather than leaked back to zero.
  //
  // The learning rate is never touched, which is the whole point.
  // The exchange CONSERVES `meta_ratio * bias + slow`, which is what makes this
  // a store rather than a leak — nothing drains to zero and a lesson is kept.
  // It is also what makes `meta_ratio` the parameter that matters, and the one
  // this project first got wrong. Starting from an empty store the pair settles
  // at `bias = ratio * B / (1 + ratio)`, so the readout keeps `r/(1+r)` of what
  // was learned: at 0.05 that is FIVE PERCENT and the creature looks frozen no
  // matter how `meta_flow` is set. `meta_flow` only sets how fast that happens.
  //
  // The trade is therefore between damping and readout: larger `meta_ratio`
  // keeps more of the lesson and shares less of the noise away.
  float meta_flow;              // fast-to-slow coupling per cash-in; 0 disables
  float meta_ratio;             // the store's capacity ratio; keeps r/(1+r) of the signal



  uint32_t enabled;

  // DNA v59. WHEN THE CONTEXT PROTOTYPES LEARN.
  //
  // `ctxfeat` measured the ear's per-neuron rate_ema distinguishing two words at
  // 97.8% held-out (d' 3.51) AT THE MOMENT REWARD LANDS, while `credgate` measured
  // the index built on that same feature separating the same two lessons at 0.012.
  // The index extracts about 1.2% of what the feature carries, so the SOURCE is
  // right and the classifier is what fails.
  //
  // The suspect is the sampling. For `context_source` 4 the INDEX is read every tick
  // from the EMA, but the PROTOTYPES only learn inside a gate on the LARYNX BEING
  // QUIET (`gms.mean_rate < ctx_gate_target_`). So they are fitted at moments chosen
  // by the creature's own vocal state rather than by which word is playing -- a
  // nearest-prototype rule fitted to the wrong sampling distribution.
  //
  //   0  the shipped larynx-quiet gate. BIT-IDENTICAL.
  //   1  update the prototypes wherever the index is READ, on the same feature
  //      vector the index is computed from. Source 4 only.
  //
  // WHAT WOULD REFUSE IT: separation staying near credgate's 0.012. The feature
  // ceiling is 0.978, so a gate that is the whole story should move it a long way;
  // a small move means the sampling was only part of the problem.
  uint32_t ctx_proto_gate;

  // DNA v60: A FLOOR UNDER THE PROTOTYPE LEARNING RATE, in milliseconds. 0 is OFF
  // and bit-identical.
  //
  // MacQueen's rule makes each prototype the running mean of what it has won, at a
  // rate of 1/wins. That is optimal for a STATIONARY distribution and wrong for a
  // creature being taught: `ctxfeat` measures a-vs-i separating at 0.999 when the
  // two words alternate from the start and at EXACTLY 0.000 when the second word
  // arrives halfway through, on the same creatures with the same conscience. By
  // then the rate has decayed to about 1e-6 and the prototypes cannot move. That is
  // also why `credgate` reads 0.084 where `ctxpc` reads 0.999: teaching introduces
  // the second word late, and teaching is the only protocol that matters.
  //
  // The floor is `lr >= dt_ms / ctx_proto_tau_ms`, which makes the prototype an EMA
  // with time constant tau once 1/wins drops below it.
  //
  // THE CONSTANT IS BRACKETED, NOT GUESSED. Below the feature's own EMA window
  // (1000 ms, `rate_alpha_ = dt_ms/1000`) the prototype merely tracks the
  // instantaneous feature and cannot be a class mean. Above the length of a lesson
  // phase it cannot track a change of word at all. Everything useful is between
  // those two, so the value is swept across that bracket rather than picked.
  uint32_t ctx_proto_tau_ms;

  // DNA v61: ART VIGILANCE. 0 is OFF and bit-identical.
  //
  // DNA v60 is REFUSED and no learning RATE can work: a rate fast enough to acquire
  // a word introduced late is fast enough to destroy the pair that already worked
  // (0.999 -> 0.480), and a rate slow enough to preserve it cannot learn the new one
  // (0.000 at every tau that moves the prototype at all). That is Grossberg's
  // stability-plasticity dilemma, so the answer has to be ALLOCATION rather than
  // speed: Carpenter & Grossberg's vigilance test commits a NEW unit when an input
  // is far enough from every committed prototype, instead of dragging an old one.
  //
  // Slots start UNCOMMITTED. The first non-degenerate feature commits slot 0.
  // Thereafter, if the winning distance exceeds `ctx_vigilance` times the running
  // mean winning distance and a slot is still free, the input commits the next slot
  // instead of updating the winner.
  //
  // THE THRESHOLD IS A MULTIPLE OF A MEASURED QUANTITY, NOT A GUESS. The scale is
  // `ctx_dsum_/ctx_dn_`, the running mean winner distance the conscience is already
  // fed from, so the field is dimensionless. Below 1 every input commits a slot;
  // the useful range is bounded above by the ratio of between-word to within-word
  // distance, which the ear's measured d' of about 3.5 puts in the low tens.
  float ctx_vigilance;

  // DNA v70: THE GAIN ON THE CONSCIENCE. 0 means the shipped strength (gain 1) and is
  // bit-identical.
  //
  // WHY, AND IT IS A MEASURED PREDICTION RATHER THAN AN IDEA. For two balanced words the
  // derived index obeys `match <= 1.5 - occupancy`, where occupancy is the share of
  // episodes the busier slot takes. Four word-boundary detectors were built and all are
  // beaten by reading the index off the ear's rate EMA with no detector at all, and that
  // arm sits at its ceiling to within 0.006 -- it is short of CEILING, not of accuracy.
  //
  // `ctx_proto_gate = 2` then tested the ceiling by intervening on it, switching DeSieno's
  // conscience on in the per-tick path that source 4 uses (source 4 skips the episode and
  // skipped the conscience with it, so the shipped gate 0 selects a plain nearest
  // prototype). Occupancy fell 0.641 -> 0.605, the ceiling rose 0.859 -> 0.895, and the
  // index followed it up and stayed pinned: +0.0338 +/- 0.0148, 2.3 SE, slack unchanged.
  // THE CEILING RELATION IS CAUSAL. What did not move is the voice: +3.1 +/- 4.9 Hz,
  // 0.6 SE -- and the ema-to-oracle gap implies 118 Hz per unit of index, so +0.0338
  // predicts +4.0 Hz. The measurement equals the prediction and the step is 8x below the
  // noise floor. Gate 2 covers only 26% of the distance to the oracle's occupancy of 0.500.
  //
  // THIS FIELD IS WHAT COVERS THE REST. DeSieno's conscience adds
  // `(slots * win_fraction - 1) * dscale` to each slot's distance, where `dscale` is the
  // running mean winner distance, so the penalty is zero at perfect balance, positive for a
  // slot winning too often, and in the units of the distance it joins. That term had an
  // implicit gain of exactly 1 and no way to say otherwise. Raising it presses occupancy
  // further toward 0.500, where the ceiling reaches 1.000 and the predicted prize is the
  // full +17.2 Hz -- which IS resolvable at 36 creatures, unlike +4.
  //
  // IT WAS WRITTEN, REVERTED, AND RESTORED, and the reason is worth keeping. The first
  // version was reverted before running because the per-tick conscience is gated on
  // `ctx_proto_gate` in {2,3,6,7} while the arm it was for ships at 0, so the gain was
  // INERT exactly where it was needed. It is restored now that gate 2 is known to put the
  // conscience in the path. A knob is only a knob where the thing it scales is running.
  //
  // TWO-SIDED ON PURPOSE. Forcing a balanced split against the data's own shape can cost
  // match rather than buy it, and `ctxfeat` has already seen this conscience produce a
  // total monopoly (p(slot0) 1.000) on one word pair -- so occupancy RISING is a live
  // outcome too. The sweep traces the trade-off; neither direction may be quoted as the
  // expected one.
  //
  // 0 MEANS 1, DELIBERATELY. The shipped creature runs the conscience at gain 1 wherever it
  // runs at all, so the usual "0 is off" reading would invert the default and make every
  // existing genome a different creature. Gain exactly 0 -- no conscience -- is neither
  // reachable nor wanted: it is DeSieno's dead unit, which `partprobe` measured killing 78%
  // of random initialisations and which the conscience took to 0 of 16.
  float ctx_conscience_gain;

  // --- DNA v72: node perturbation on the LEAK, not the drive ----------------
  //
  // WHERE THIS COMES FROM. `stageprobe` decomposed the naming ceiling by stage and
  // named `bias -> rate` at 0.34 as the compressive one — the neuron's own
  // drive-to-rate TRANSFER. Everything this creature learns moves the transfer's
  // horizontal OFFSET: `bias_` is zero at birth and reward-modulated node
  // perturbation is the only thing that moves it, so learned per-neuron
  // heterogeneity in the offset is already shipped and `g2`'s +0.0338 is its
  // measurement. v71 then showed that imposing a RANDOM offset spread on top costs
  // 20% of the lesson per 0.1 of sigma, monotone, with no optimum — because a
  // random spread is noise in the exact parameter the rule is trying to set.
  //
  // What has never been learned is the transfer's SHAPE. `leak_tau_ms` sets how fast
  // the membrane forgets its input, which is the gain of drive to rate rather than
  // its offset, and it is identical for every neuron in a module for the creature's
  // whole life — nothing moves it, not even homeostasis, which only ever moves
  // thresholds.
  //
  // THE RULE IS THE ONE ALREADY HERE, APPLIED TO A DIFFERENT PARAMETER. The leak is
  // jittered once per plasticity interval rather than per tick: it is a slow
  // structural constant, and a 1 kHz jitter would be averaged away by the membrane
  // it modifies, leaving nothing for reward to credit. One interval therefore runs
  // at one perturbed leak, and the centred reward says whether that leak was better
  // — episodic node perturbation, with the same `per_module` reward and the same
  // cash-in clock as `bias_`.
  //
  // `leak_perturb` 0 DISABLES THE WHOLE MECHANISM and is bit-identical to v71: no
  // jitter is drawn, so nothing is consumed from any stream and `leak_alpha_` keeps
  // the value the module gave it.
  //
  // TWO CHECKS THIS PROJECT'S OWN RECORD DEMANDS OF IT. `ipctx` measured intrinsic
  // plasticity on the larynx SATURATING under drive — 25-83% of neurons pinned at
  // `threshold_max` — so the fraction of neurons pinned at `leak_learn_max` is a
  // first-class output here, not an afterthought. And perturbation on synapses is
  // already refused, so perturbing a new parameter class is not automatically a new
  // idea: the vacuity check has to show this channel moves something the bias
  // channel does not, rather than merely moving.
  float leak_perturb;           // jitter sigma in LOG space; 0 disables
  float leak_learn_rate;        // step on the learned log-offset per unit reward
  float leak_learn_max;         // |log-offset| ceiling, so one lucky interval cannot run away
  // DNA v88, DEAD-SLOT REPLACEMENT (ROADMAP, "§115 DRAFT"; probes 26-28's switch). After an
  // episode commit, a slot other than the winner that has won none of the last
  // `ctx_replace_m` commits takes the episode mean just committed as its prototype, with 1
  // win; nothing else moves. 0 is off and takes the shipped branch. Non-zero only on the
  // EMA ear index (context_source 4) with two or more slots, never under ctx_param 1.
  uint32_t ctx_replace_m;
};

// Divisive normalisation (§3.1, DNA v12). The per-module strength lives on
// DnaModule::norm_gain; these are the guardrails that keep the division from
// becoming a runaway.
//
// The factor is 1 / (1 + gain * (mean_rate / target_rate - 1)), so a module at
// its target rate is untouched whatever the gain, a busier one is divided down,
// and a quieter one is multiplied up. That reference to the target is what
// makes gain = 0 exactly inert rather than approximately so.
struct DnaNormalisation {
  // Bounds on the factor. The lower one matters most: mean_rate is an EMA and
  // the loop through it is delayed by a tick, so an unbounded divisor can
  // oscillate. The upper one stops a module that has fallen silent from
  // amplifying its own noise back up.
  float floor;
  float ceiling;
  uint32_t enabled;
};

struct DnaTouch {
  float gain;                   // injected current per unit intensity
  float duration_ms;            // how long a touch keeps driving B4
};

// The vocal tract (§5.3). These ranges are body plan: two babies with
// different formant ranges are physically different creatures.
struct DnaVocal {
  float f0_min, f0_max;
  float f1_min, f1_max;
  float f2_min, f2_max;
  float f3_min, f3_max;
  float bw_min, bw_max;
  float voicing_threshold;      // normalised group activity that opens the glottis
  // Two inertias, because a vocal tract has two. The tongue and jaw are heavy:
  // an articulatory posture is held for the length of a syllable, and that
  // persistence is also what lets a delayed reward find the behaviour that
  // earned it. The glottis is a valve — voicing and loudness start and stop in
  // tens of milliseconds. Giving both the same time constant makes the
  // creature either drone continuously or lose its posture between the sound
  // and the praise.
  float smoothing_ms;           // articulator inertia (formant targets)
  float gate_smoothing_ms;      // glottal inertia (voicing and loudness)
  float rate_norm_hz;           // group rate that reads as full scale

  // --- DNA v56: how SHARPLY the larynx pools ---------------------------------
  // `read_group` is a rate-weighted centroid, sum(r_i * p_i) / sum(r_i). That is
  // the smoothest readout there is, and the smoothness is measured: over 12000
  // motor frames the F1 centroid never leaves the middle fifth of its range
  // (histogram 0 0 0 0 4298 7702 0 0 0 0), and `align-split` fitted the delivered
  // formant to the bias that moves it as dF1 ~ aligned^0.61.
  //
  // THAT COMPRESSION IS NOW KNOWN TO DO TWO JOBS, which is why it is the last
  // thing standing. It limits DELIVERY, so a learned bias arrives smaller than it
  // is. And its DERIVATIVE limits LEARNING: the drift is -Cov(e, perturb_i),
  // which factors through dF1/d(drive), and a 0.61 power law has a derivative
  // falling as aligned^-0.39. So the same curve that shrinks what arrives also
  // shrinks the gradient that would build more. Nine mechanism routes attacked
  // the bias, `baseprobe` attacked the reward's resolution and `baseref` its
  // reference; all failed, and all of them had to, because none touched this.
  //
  // beta sharpens the pooling: sum(r_i^beta * p_i) / sum(r_i^beta). 1.0 is the
  // shipped centroid and is bit-identical. Large beta approaches winner-take-all,
  // which the superior-colliculus modelling literature reports as more precise
  // than a vector average -- but `centroid-is-steerability` measured that a
  // dictionary readout is NOT TEACHABLE here while a centroid is, on five
  // configurations against two, so a hard argmax is expected to be untrainable.
  // The interesting values are the ones in between, and this exists to find out
  // whether any of them widen the range without losing teachability.
  //
  // It does NOT need the group to be differentiated to do anything -- that was
  // the objection that killed deviation coding on 2026-08-11. Sharpening
  // amplifies whatever rate asymmetry the bias already creates, rather than
  // trying to recover structure the group never had.
  float pool_beta;

  // --- DNA v48: a dictionary of postures, instead of a centroid -------------
  //
  // 0 is off and is bit-identical to v47: the larynx is the nine population
  // centroids it has always been.
  //
  // WHY. Two independent measurements say the centroid readout is the problem
  // and not the code arriving at it. The `vocal->voice` slope is **+0.12**: at
  // matched input legibility the word route reaches the voice at 0.867 and the
  // object route at 0.523, so taking delivery to the larynx from 0.66 to a
  // perfect 1.00 buys about +0.04 against a bar needing +0.24. And the
  // per-knob table reads the object at the null in all eighteen of `vocal`'s
  // group readings while the population carries it at 0.860. A centroid over a
  // dense group is a second pooling stage, and it is where the object is lost.
  //
  // AND `ctxlearn` SAYS THE READOUT IS NOW A PREREQUISITE, not a refinement. A
  // zero-baseline conditional input takes 28-79% of the larynx's plasticity and
  // abolishes the fixed-target learning that G2 and M1c rest on -- five
  // genomes, twelve driven levels, control never survives. A single shared
  // motor population cannot host a learnable conditional input and a
  // reward-driven exploratory pathway at once. In the birdsong circuit HVC->RA
  // and LMAN->RA are separate afferents onto RA under separate rules.
  //
  // WHAT IT IS. `dictionary_units` slices of the same `vocal` neurons compete,
  // the most active slice wins, and the winner names a posture on a grid over
  // (F1, F2). The nine groups keep running and keep setting F0, the bandwidths,
  // amplitude and voicing -- two readouts of one population, not two
  // populations. So the neurons, their drive, their homeostasis and the rules
  // that write to them are all unchanged, and the ONLY thing under test is how
  // the larynx is read.
  //
  // WHY THIS MAKES THE PROBLEM EASIER RATHER THAN JUST DIFFERENT. Reward stops
  // being asked to do conditional *regression* on a shared continuous posture
  // and starts being asked to *select* among discrete alternatives. Selection
  // is the act this creature demonstrably performs: node perturbation raises
  // the biases of the neurons in a slice, that slice wins more often, and that
  // is the same mechanism that met G2 at x1.74 and moves a fixed formant target
  // +24 to +36 points. Adjacent grid cells differ by hundreds of Hz, so a
  // change of winner is audible by construction -- which is the +0.12 slope
  // removed rather than fought.
  //
  // The dictionary is INNATE and the selection is learned. A dictionary whose
  // postures also had to be learned would need a new rule for the posture, and
  // needing a new rule is what this whole line of work is trying to stop.
  uint32_t dictionary_units;    // 0 disables; the grid side is round(sqrt(n))
  // How long a chosen posture is held before a different slice may take over.
  // A vocal tract does not chatter between vowels at the readout rate, and an
  // argmax over near-equal activities would do exactly that. Distinct from
  // `smoothing_ms`, which is how fast the tract MOVES once the target changes;
  // this is how often the target is allowed to change at all.
  float dictionary_dwell_ms;
  // Softmax temperature over the unit activities. 0 is the hard argmax above,
  // and the hard argmax is MEASURED NOT TO WORK: it buys 5.9x the F1 spread and
  // 8.4x the F2 spread and takes `vocallearn`'s positive control from +36.5 to
  // +2.3, which is UNDERPOWERED. The reason is a design error worth keeping.
  //
  // Node perturbation writes a per-neuron BIAS. Under the centroid readout that
  // shifts the formants smoothly and monotonically, so `Cov(R, perturb_i)` is
  // an estimate of something; under an argmax the output is a STEP FUNCTION of
  // those biases -- almost every perturbation leaves the winner unchanged and
  // produces an identical sound, and the rare one that flips it jumps
  // discontinuously. The gradient is zero almost everywhere and undefined at
  // the boundaries. Replacing a pooling stage with a non-differentiable one is
  // not an improvement.
  //
  // A softmax blend over the POSTURES restores a gradient without going back to
  // a centroid, and the distinction is the whole point: a centroid pools
  // fourteen neurons into an index-weighted mean, which is where the object is
  // lost; this pools unit activities into weights over well-separated ANCHORS
  // in formant space, so a small change in the weights still moves the voice a
  // long way. Spread survives because the things being averaged are far apart.
  float dictionary_temp;

  // --- DNA v49: a categorical policy gradient ------------------------------
  //
  // 0 disables it and is bit-identical to v48.
  //
  // WHY A NEW RULE, when not needing one was the whole argument. v48 measured
  // that a dictionary cannot be steered by anything this creature has: five
  // configurations, none teachable, against a centroid readout's +36.5. Node
  // perturbation writes a per-neuron bias and estimates Cov(R, xi), which needs
  // the output to be a smooth function of those biases; a discrete selection is
  // a step function of them. The gradient is not buried, it does not exist.
  //
  // For a categorical choice the correct estimator is REINFORCE. With postures
  // sampled from a softmax policy pi over the unit activities,
  //
  //     d log pi(a) / d score_u  =  [u == a] - pi(u)
  //
  // so the chosen posture's score rises and every other falls in proportion to
  // how likely it was, scaled by reward. That is a different KIND of rule from
  // the eight in the conditioning fence: every one of those is an eligibility
  // trace times a third factor, and a scalar cannot carry a condition. This is a
  // gradient of a log-likelihood, and it is exact rather than estimated.
  //
  // WHERE IT IS CASHED, and this is the part that decides whether it can ever be
  // conditional. A learned per-POSTURE score would be a constant -- it could
  // learn "always say /a/" and never "say /a/ when you hear A", which is exactly
  // the wall node perturbation hits. So the term is written onto the SYNAPSES
  // onto that posture's neurons, gated by presynaptic activity:
  //
  //     d elig_ij  +=  rate * ([u == a] - pi(u)) * trace_pre_i
  //
  // Credit lands only on synapses whose source was firing, so two contexts write
  // to different synapses without the rule knowing anything about either. Paired
  // with the v47 context module -- whose inactive slices sit at exactly zero --
  // the update lands only on the present condition's synapses. That combination
  // is the one this project has never had: a categorical policy gradient on a
  // zero-baseline conditional input.
  //
  // It rides the existing `syn_elig_` and therefore the existing reward cash-in,
  // so the caregiver's two-second delay is bridged by the machinery that already
  // does it rather than by a second trace.
  //
  // NOTE: at `dictionary_temp` 0 the policy is deterministic and pi is one-hot,
  // so the term is identically zero -- a deterministic policy has no REINFORCE
  // gradient. Sampling is not optional here, it is where the exploration comes
  // from, and it replaces LMAN's role for this readout.
  float dictionary_policy_rate;

  // DNA v56. A SPIKE-TRIGGERED ADAPTATION CURRENT on the larynx — the state
  // variable this project has never had, and the reason nothing here keeps time.
  //
  // WHY. `aibaby-syllable-band-is-empty`: the full per-neuron state carries no
  // spike-triggered hyperpolarising process with its own time constant. The only
  // two things that lower excitability after a spike are `refractory_ms` = 3.0,
  // which is all-or-none and does not accumulate, and the IP threshold, whose
  // slow partner is a rate average hard-coded at tau 1000 ms with gain 3e-4. And
  // the genome's timescale ladder has a HOLE from ~60 ms to ~800 ms with a
  // syllable sitting in it.
  //
  // A relaxation oscillator needs a fast variable and a slow one near the period.
  // A half-center oscillator (Brown 1911; Matsuoka 1985) needs mutual inhibition
  // PLUS a fatigue process that releases the winner — inhibition alone settles on
  // a winner and stays there. This larynx has always had the inhibition (v32
  // lateral competition) and never had the fatigue.
  //
  // That one gap retro-explains four separate nulls: loop gain could not make the
  // 3 Hz ring self-sustain (gain is not a slow variable); the `voicing_threshold`
  // sweep found it was "not a threshold relaxation oscillator" (correct — the
  // threshold is a fine fast variable whose only slow partner is 3x too slow); the
  // CPG route died on a self-cancelling kernel, independently; and "no module
  // holds a kick for 10 ms" is what a 5 ms membrane predicts.
  //
  // THE CONSTANT IS DERIVED, not guessed, because four guessed constants have cost
  // a run each here. A relaxation oscillator's period runs roughly 2-4 tau_a, so
  // 3 Hz wants tau_a ~ 85-170 ms. The principled pick is ~167 ms: that is the loop
  // delay the measured 3 Hz resonance already implies, and equality between the
  // fatigue constant and the ringing delay is the condition for that resonance to
  // become a limit cycle rather than some new, unrelated rhythm.
  //
  // `adapt_jump` 0 is OFF and bit-identical: the whole mechanism is one branch on
  // a per-module flag that is only ever set for the vocal role.
  //
  // WHAT WOULD REFUSE IT. It must ring with NO caregiver, in BOTH halves of the
  // silence (loop gain died exactly there), without merely muting the voice — and
  // sweeping tau_a must MOVE THE FREQUENCY. A rhythm that appears at 3 Hz whatever
  // tau_a is set to is the pre-existing resonance being re-measured.
  float adapt_jump;     // added to the adaptation variable on each spike; 0 = OFF
  float adapt_tau_ms;   // its decay constant, the missing rung of the ladder

  // DNA v57. THE OTHER HALF OF THE HALF-CENTER: reciprocal inhibition between two
  // vocal sub-populations.
  //
  // WHY v56 WAS NOT ENOUGH, and `adaptclock` measured it. A fatigue current was
  // added at the derived constant and the voice still did not alternate: peak
  // frequency followed tau_a with exponent +0.104 where a relaxation oscillator
  // requires 1.000, and the peak never left the 3.0-3.9 Hz band the pre-existing
  // resonance already occupies. That is exactly what Matsuoka 1985 predicts, and
  // re-reading it is what found the mistake: the result there is that mutual
  // inhibition ALONE settles into a winner, and that adaptation is what makes it
  // OSCILLATE. You need both, wired as two mutually inhibiting populations.
  //
  // This larynx has never had that wiring. v32's lateral kernel is
  // local-minus-field-mean -- a bump kernel where each neuron is suppressed by its
  // own neighbourhood's mean. That produces a place code, not two populations
  // taking turns. So v56 is a prerequisite rather than a failed attempt, and this
  // field supplies the piece it was missing.
  //
  // THE FORM IS A BOUNDED CONTRAST, and that is not a stylistic choice. The v32
  // comment records that the first lateral formulation subtracted hertz from hertz
  // and was unstable at every gain tried including the smallest, because a term
  // that scales with the quantity it is derived from amplifies itself -- vocal
  // free-ran at 66 Hz against 4.4 with duty pinned at 1.00. So the inhibition here
  // is the DIFFERENCE of the two half-means normalised by the module's own mean and
  // clamped: "the other half is busier than this one, by this fraction", never "by
  // this many hertz". Bounded by construction, scale-free, and it cannot run away.
  //
  // 0 is OFF and bit-identical.
  float halfcenter_gain;
  // DNA v57b. WHICH READOUT GROUP hosts the competition, and getting this wrong
  // voided an entire run. v57a split the whole vocal module at its midpoint, which
  // with 126 neurons and 9 groups puts the VOICING GATE (group 1) and F1 (group 2)
  // entirely in the lower half and AMPLITUDE (group 8) entirely in the upper. So
  // "reciprocal inhibition between the two halves" was competition between
  // {voicing, F1, ...} and {..., amplitude} -- not two competing STATES of one
  // variable but two different control PARAMETERS. Suppressing the loser killed
  // voicing (duty 0.00); boosting the winner pinned amplitude (0.999).
  //
  // A half-center needs two populations coding the SAME variable in OPPOSITE
  // directions. Inside one readout group that is exactly what the two halves are:
  // group 2's lower half is a low-F1 posture and its upper half a high-F1 one
  // (`preferred_i = (i - begin + 0.5)/n`, so position IS the coded value). Their
  // alternation moves the rate-weighted centroid, which IS F1 sweeping down and up
  // -- an articulatory gesture rather than a gate being throttled.
  //
  // And because the term is zero-mean, the group's TOTAL activity is preserved, so
  // voicing and amplitude are untouched. That is what v57a broke.
  //
  // 2 = F1, which is where a formant gesture lives. Only read when
  // `halfcenter_gain` > 0.
  uint32_t halfcenter_group;
  // DNA v57d. A TONIC DRIVE to the competing populations -- Matsuoka's S parameter,
  // and the axis the regime map is actually about.
  //
  // WHY IT IS NEEDED, derived rather than guessed. At steady state the adaptation
  // variable balances at `adapt = jump * rate * tau_a/1000`. At the jump that is
  // strong enough to release a settled winner (1.00) and the derived tau (167 ms),
  // the free-running rate of ~4.9 Hz implies adapt ~0.835 -- ABOVE the vocal spike
  // threshold of 0.645. So the only stable fixed point is a nearly silent one, which
  // is exactly what was measured: rate fell to 0.54 Hz, 9x below baseline, and the
  // one arm that looked like alternation was drift plus sparsity in a population the
  // fatigue had almost switched off.
  //
  // A tonic drive of ~0.8 cancels that, and Shpiro/Curtu/Rinzel/Rubin say the
  // oscillating regime is a BOUNDED WINDOW in exactly this parameter -- with a
  // winner-take-all gap in the middle, fusion below and simultaneous activity above,
  // and boundaries that do NOT move with the time constants. Every run before this
  // swept tau and inhibition and left this axis at the shipped operating point.
  //
  // 0 is OFF and bit-identical. Applies only inside `halfcenter_group`, and only
  // when `halfcenter_gain` > 0.
  float halfcenter_drive;
  // DNA v62 — THE ARTICULATOR DECODER READS VELOCITY, NOT POSITION.
  //
  // WHY. `target_f1 = lerp(f1_min, f1_max, group_value_[2])` maps a bounded
  // quantity onto a bounded one. The centroid is a ratio in [0,1]; the creature
  // can push it +-0.063 from rest (measured: 0.4343 teaching toward 320 Hz,
  // 0.5611 toward 950, rest 0.4993), and the lerp turns that straight into
  // +-47 Hz. The measured swing is 95.1 Hz against an independently recorded
  // dF1 of 93. Absolute naming needs ~230. **No gain can fix this** -- the lerp
  // already spans the full 750 Hz, so the binding constraint is the 0.063, and
  // `dF1 ~ aligned^0.61` is that constraint wearing a curve. Fourteen routes at
  // the naming ceiling all returned x1.1 because none of them touched it.
  //
  // Under velocity the same 0.063 buys TIME instead of DISTANCE, and a sustained
  // drive IS a glide -- which is what `never-heard-a-glide` measured at 3-6% of
  // allowance, because a position command must be re-issued to move and the
  // 800 ms pole fights every re-issue. Here the pole becomes the integrator.
  //
  // 0 is OFF and is bit-identical to v61: the decoder takes the lerp path and
  // neither field below is read. DIVA (Guenther) is the source of the idea:
  // Directions Into Velocities of Articulators.
  //
  // dF1/dt = f1_velocity_gain * (centroid - 0.5), integrated only while VOICING,
  // so an unvoiced stretch cannot random-walk the tract. DERIVED, not guessed:
  // covering naming's 230 Hz across the 900 ms a caregiver word sounds, from the
  // 0.1268 of centroid swing actually measured, needs 2015 Hz/s. The largest
  // deflection a centroid can reach is 0.5, so that is a peak velocity of
  // 1008 Hz/s and 744 ms to traverse the range, against real formant
  // transitions at 5000-10000 Hz/s -- x5 to x10 BELOW the slowest real one, so
  // this is not asking the tract to be fast.
  float f1_velocity_gain;
  // The anchor. Without one a velocity code is a random walk that parks at a
  // clamp. It runs ONLY in the silence: inside the word the integrator must be
  // pure, or the leak is algebraically a position decoder with a renamed time
  // constant and the whole change is vacuous.
  //
  // WAS 633 ms, AND THAT WAS DERIVED FROM THE WRONG SILENCE. The original
  // derivation read: "a trial is 2800 ms with the caregiver sounding for the first
  // 900, so 1900 ms of silence; returning 95% of the way to rest in that window is
  // tau = 633 ms." The arithmetic is right and the window is not. 1900 ms is the
  // CAREGIVER's silence -- the part of the trial with no caregiver sound in it. This
  // anchor gates on the CREATURE's voicing (group 1 against `voicing_threshold`),
  // and the creature is not silent in one long block: [[aibaby-voicing-gate]]
  // measures its gate alternating at 3.02 Hz with a mean UNVOICED stretch of
  // 136.5 ms. So the available window was overestimated 13.9x, and the anchor closed
  // only 19% of the gap per silence (exp(-136.5/633) = 0.81) where it was meant to
  // close 95%.
  //
  // RE-DERIVED WITH THE SAME RULE AND THE MEASURED WINDOW: 95% back to rest within
  // one typical unvoiced stretch is 3*tau = 136.5, tau = 45.5 ms.
  //
  // AND THE SWEEP CONFIRMS THE DERIVATION RATHER THAN FITTING IT. `syllf1` swept this
  // constant with no gate and read cycle-start F1 drift 137.5 Hz at 633 ms, 55.1 at
  // 60, 48.9 at 30, 46.5 at 15 -- a curve that SATURATES. The derivation predicts
  // where: shortening stops buying anything once the anchor completes inside a
  // typical silence, i.e. near tau = 45. The measured knee sits between 30 and 60.
  // The prediction locates the knee; it was not read off it.
  //
  // This changes nothing that ships, because v62 ships OFF (`f1_velocity_gain` 0) and
  // this value is only read inside that branch -- the pinned hash is unmoved. It
  // changes what every FUTURE velocity-decoder run does.
  float f1_return_tau_ms;
  // DNA v63 — THE BURST CHANNEL, SUBTRACTED FROM THE RATE CHANNEL.
  //
  // WHY. The ceiling is not the readout's range: the centroid's labels span
  // 0.036..0.964 and teaching in both directions moves it 0.4343..0.5611, which
  // is 13.7% of what is already there. The limit is DIFFERENTIATION, and
  // per-module homeostasis defends flatness by driving every neuron toward a
  // common target RATE. Gain cannot help — it scales signal and noise together.
  //
  // THE OPENING: IP regulates MEAN RATE and says nothing about how that rate is
  // DISTRIBUTED IN TIME. A neuron can carry its homeostatic rate as bursts or as
  // singles, so the burst channel is differentiated where homeostasis is not
  // looking. MEASURED on 12 creatures: the burst centroid carries the lesson at
  // +0.1228 while the rate centroid carries it at -0.0926 — OPPOSITE SIGNS, with
  // the untaught control at chance (0.5024) and the burst signal 10.7 SE from it.
  //
  // So SUBTRACTING the burst centroid ADDS the two deflections: 0.2154, or 1.41x
  // the 0.153 that 230 Hz of two-word separation needs on a 750 Hz lerp. The two
  // channels are anti-correlated because one is regulated and the other is not.
  //
  //   c_eff = c_rate - f1_burst_weight * (c_burst - 0.5)
  //
  // 0 is OFF and bit-identical. Requires the vocal module's `burst_ms` > 0, or
  // there are no bursts to weight and the readout falls back to c_rate alone —
  // which is the guard, not a silent failure.
  //
  // THE RISK THIS SHIPS WITH: burst events run 0.44 Hz against ~4.5 Hz of spikes,
  // a tenth the events, so the burst centroid is a SPARSE estimate. Per-frame
  // noise is exactly the trade that refused the two-pool readout, and the run
  // that turns this on measures delivered F1's sd and averaged error, not just
  // its excursion.
  float f1_burst_weight;
  // DNA v64 — A JAW. THE FRAME IS A BODY PART, NOT A NEURAL MECHANISM.
  //
  // Five routes to a syllabic frame are refused and every one was NEURAL: a CPG
  // kernel that self-cancels as it widens, no free-running rhythm, loop gain that
  // will not self-sustain, a fatigue current that was mostly a mute dial, and a
  // target-free transient reward. The literature says why that list had to end
  // this way. MacNeilage's frames-then-content has the syllabic frame BEING
  // rhythmic MANDIBULAR oscillation; babbling contains SILENT mandibular
  // oscillations, so the rhythm is there before the sound is; the rate is the
  // syllable rate (~4 Hz jaw in motor cortex, envelope peaking 4-5 Hz, pure motor
  // productions most precise at 4.5-5.5 Hz); and Gafos & Kuberski (2025) put a
  // LIMIT CYCLE at the level of individual articulatory actions, explicitly not
  // in a neural pacemaker. Warlaumont's model, which got canonical babbling,
  // drove masseter and orbicularis oris in Praat's synthesiser with coupled
  // mass-spring walls.
  //
  // THIS SYNTHESISER IS A FORMANT FILTER DRIVEN BY SCALARS. No mass, no spring,
  // no resonance, no mandible. Five neural routes failed to produce a mandibular
  // oscillation because there was nothing to oscillate. This adds the missing
  // body part and fills a hole already named: `syllable-band-is-empty` found the
  // timescale ladder empty from 60 to 800 ms, and 4.5 Hz is 222 ms.
  //
  //   x'' + 2*zeta*w0*x' + w0^2*(x - drive) = 0
  //
  // The spring's REST POSITION is the neural drive, which fixes the gain instead
  // of leaving it to be guessed: at DC the jaw follows the command exactly, and
  // transients ring at w0. The jaw's position then IS the aperture, so amplitude
  // is what it gates.
  //
  // The drive is the RAW group reading, NOT the 60 ms smoothed one: that pole
  // sits at 2.65 Hz, below a 4.5 Hz jaw, and would attenuate the kick to 0.51.
  // The jaw supplies its own smoothing — the same relocation v62 made.
  //
  // 0 is OFF and bit-identical. Resonance in Hz.
  float jaw_hz;
  // Damping ratio, and it is bounded on BOTH sides. zeta 0.1-0.2 rings 1.6-3.2
  // cycles (350-700 ms) -- long enough to be a frame carrying two or three
  // syllables, short enough to stop between utterances. Below that it never
  // stops, which is v32's runaway and a jaw stuck open is a mute dial. Above it a
  // kick produces no second cycle, which is a low-pass rather than an oscillator
  // and is what `halfcenter` kept measuring.
  float jaw_damping;
  // DNA v65 — THE JAW SELF-OSCILLATES. 0 keeps v64's damped spring exactly.
  //
  // v64 built a damped resonator and it was refused on TRACKING at slope 0.01:
  // the envelope peak sat at 3.2-3.7 Hz whatever `jaw_hz` said. The reason is
  // structural rather than a tuning miss. `x'' + 2*zeta*w0*x' + w0^2*(x - drive)`
  // is a band-amplifying FILTER: driven by a signal whose energy lies below w0 it
  // FOLLOWS the drive, and rings at its own frequency only when kicked
  // impulsively. A damped spring cannot create a rhythm that is not in its input.
  //
  // Gafos & Kuberski (2025) said LIMIT CYCLE, and a limit cycle is not a damped
  // spring -- it self-oscillates with NO periodic input. Reading "limit cycle
  // organisation at the level of individual articulatory actions" and building a
  // passive resonance was the wrong physics for the claim.
  //
  //   u = x - drive
  //   u'' - mu*(1 - (u/jaw_limit)^2)*u' + w0^2*u = 0
  //
  // van der Pol, centred on the drive rather than on zero: damping is NEGATIVE
  // inside |u| < jaw_limit and positive outside, so the jaw grows out of rest and
  // settles onto a cycle instead of decaying to the command.
  //
  // This is mu as a RATIO to w0, so the cycle's SHAPE does not need re-tuning at
  // every frequency. Small values keep the cycle near w0, which the tracking test
  // requires: a relaxation oscillator's period is set by mu as much as by w0 and
  // would blur the very slope being scored. 0.10 is nearly sinusoidal.
  float jaw_selfosc;
  // The limit cycle's half-amplitude. 0.25 gives u in [-0.5, 0.5], so against a
  // drive near 0.3 the jaw swings roughly 0 to 0.8 -- a real open and close. The
  // position clamp at 0 and 1 already catches the ends.
  float jaw_limit;
  // DNA v66 -- THE JAW CYCLE GATES THE F1 INTEGRATOR. 0 keeps v62/v65 exactly.
  //
  // v65 gave the creature a rhythm that TRACKS (slope 0.86) and wired it to
  // amplitude ALONE: `target_amp = jaw_` and nothing else reads the jaw. v62 gave
  // it an F1 integrator gated on the neural VOICING group. So the frame and the
  // content channel were mechanically unconnected -- a rhythm and a formant with
  // no relation between them, which is why a tracking jaw did not make the voice
  // any more speech-like.
  //
  // This gates the integrator on jaw PHASE instead: F1 integrates while the jaw
  // is OPENING and anchors back toward rest while it is CLOSING. One bounded
  // articulatory excursion per cycle, which is frames-then-content as mechanism
  // rather than as metaphor.
  //
  // WHAT THIS IS NOT FOR, DERIVED BEFORE BUILDING. It does not fix v62's aim.
  // Gain 7123 Hz/s at the taught deflection (centroid 0.4570 against 0.4993 rest)
  // is 306 Hz/s, so one 222 ms cycle buys 34-68 Hz. Raising the gain scales the
  // within-cycle command noise identically, and staying off the 250 Hz clamp caps
  // the mean excursion near 750/(peak/mean deflection) ~ 65 Hz per cycle
  // IRRESPECTIVE of gain or cycle length. That is a second identity bound of the
  // same shape as the position decoder's 95 Hz, and it sits BELOW position's
  // measured 82.5 Hz. A per-cycle reset does not change the reach/aim exchange
  // rate, exactly as the v62 close argued.
  //
  // WHAT IT IS FOR. 65 Hz is useless for an absolute vowel target (~230 Hz) and
  // is the scale of the two-word SWING the creature already produces (93 Hz
  // measured against a 95 Hz bound). A syllable sequence does not need absolute
  // formants -- "ba-di" needs consecutive cycles to DIFFER. The jaw supplies a
  // boundary to differ across, which is the one thing `no-sequence-anywhere` and
  // `the-voice-drones` never had.
  //
  // 0 is OFF. Otherwise the jaw counts as OPENING while its velocity clears
  //
  //   threshold = (jaw_gate_f1 - 1) * peak_speed,   peak_speed = w0 * jaw_limit
  //
  // so 1.0 is the pure sign test -- threshold zero, the cycle split in half at
  // its own turning points -- and the knob is centred on that. Above 1.0 narrows
  // the open window toward the middle of the opening stroke; just above 0 puts the
  // threshold near -peak, which holds the gate open all cycle and recovers plain
  // v62 with the jaw still on amplitude. That bottom end is a MATCHED CONTROL
  // rather than a wasted setting: same jaw, same amplitude rhythm, no phase gate.
  //
  // A fraction of peak speed rather than an absolute rate because peak speed
  // scales with w0 * jaw_limit, and a fixed threshold would silently change the
  // duty cycle at every jaw_hz -- which would confound the tracking sweep. Same
  // reason `jaw_selfosc` is a ratio to w0.
  float jaw_gate_f1;
  // DNA v67 -- AN ALWAYS-ON LEAK, AND IT EXISTS TO BE A CONTROL. 0 is OFF.
  //
  // This is the arm v66 has to beat, not a mechanism anyone should want. v62's
  // anchor fires only when the integrator is NOT integrating -- unvoiced under v62,
  // or gate-closed under v66 -- so it is part of the phase-locked structure and
  // cannot test whether the phase locking matters. Varying `f1_return_tau_ms` was my
  // first attempt at that test and it was not one: it changes how hard the LOCKED
  // anchor pulls, so both of its arms were phase-locked too.
  //
  // A leak applied EVERY frame, during integration included, is the honest control.
  // Its steady state is `f1_velocity_gain * tau * (centroid - 0.5)`, which is a
  // position decoder with a renamed time constant -- exactly what
  // [[aibaby-velocity-decoder-v62]] said is the only other way to bound an
  // integrator, and exactly what v66 must outperform to be more than decoration.
  //
  // THE TEST IT SERVES: at MATCHED cycle-start drift, does the phase-locked reset
  // carry more per-cycle F1 range than this? Equal range at equal drift means the
  // jaw cycle contributed nothing a scalar could not, and v66's "boundary for F1"
  // reading has to go.
  //
  // Milliseconds, as a first-order return toward `f1_rest_`.
  float f1_leak_tau_ms;

  // DNA v76. THE WEIGHT ON THE HALF-CENTRE'S DIFFERENTIAL TERM, and it exists because
  // v75 proved the two kernels are not a one-parameter family of each other.
  //
  // WHAT v75 TRIED AND WHY A GAIN COULD NOT FIX IT. v75 divided each half's inhibition
  // by the module's `target_rate_hz` instead of by the pair's own mean, which sets
  // within-population coupling to exactly 0 (Baruzzi, Lodi, Storace & Shilnikov 2020,
  // Phys Rev E 102:032406). It was refused at both gains measured, and the reason is
  // arithmetic rather than empirical. Write T for the setpoint and m for the half-mean
  // the module actually runs at:
  //
  //     v57   tonic = g        between = g/(2m)      within = -g/(2m)
  //     v75   tonic = g*m/T    between = g/T         within = 0
  //
  // v57's tonic is scale-FREE: m_hi/mean is ~1 whatever the rate, so the operating
  // point does not move with it. v75's is proportional to m/T. Demanding equal tonic
  // gives g' = g*T/m; demanding equal between-coupling gives g' = g*T/(2m). **The two
  // demands differ by exactly a factor of two, so no single gain satisfies both** --
  // and the vocal module runs at m = 3.7-4.6 Hz against T = 5.0, not at its setpoint,
  // so the factor does not vanish. v75 also loses the clamp's headroom: m_hi/mean <= 2
  // by construction, where m_hi/T passes 2 above 10 Hz and saturates the fast arms,
  // destroying the very between-coupling it was added to isolate.
  //
  // THE FORM, which keeps the normaliser scale-free and weights only the difference:
  //
  //     hc_lo = g * clamp((1-k) + k*(m_hi/mean), 0, 2)      mean = (m_lo+m_hi)/2
  //
  // Since m_hi/mean = 1 + D/S for D = m_hi - m_lo and S = m_lo + m_hi, this is
  // g*(1 + k*D/S): tonic g for every k, between +k*g/(2m), within -k*g/(2m). Within and
  // between are EQUAL AND OPPOSITE at every k and cannot be separated here -- a term
  // that depends on the normalised difference has no other option -- so this field is
  // the strength of the COMPETITION, not a within-coupling knob. Isolating within would
  // need a normaliser that tracks the rate without tracking the instantaneous balance,
  // i.e. a slow filter of the group's own mean; that is a different mechanism.
  //
  // WHY TURN IT UP RATHER THAN OFF. The v75 pair measured a dissociation the project
  // had the sign of backwards: across arms, the DEEPEST competition produces the
  // SMALLEST formant swing, because deeper competition alternates faster and the vocal
  // tract is a low-pass with an 800 ms pole (|H| = 1/sqrt(1+(2*pi*f*tau)^2), corner
  // 0.2 Hz) that every oscillator here sits an order of magnitude above. Period is the
  // amplitude lever. Larger k suppresses the loser harder and the winner less, so the
  // winner holds longer -- which is the only measured handle on the period.
  //
  // BOUNDED BY CONSTRUCTION, which this kernel requires: the clamp to [0,2] caps the
  // asymmetry at "loser 2g, winner 0" and never injects drive, so the v57b runaway
  // (vocal at 125 Hz against a 4.9 baseline, from handing +d to the WINNER) cannot
  // return at any k. The two offsets still sum to exactly 2g, clipped or not.
  //
  // 1.0 IS v57 AND IS BIT-IDENTICAL: (1-k) is exactly 0 and k*x is exactly x in IEEE
  // arithmetic at k == 1, so the archived arms must re-print to every decimal and this
  // run carries its own specificity check. 0 removes the competition and leaves the
  // tonic -- the control the v75 pair never had. A genome without the key defaults to
  // 1.0 and is disclosed by `Network::halfcenter_within()` rather than inferred.
  float halfcenter_within;

};

// Curiosity (§3.3) is a forward model of the next sensory frame plus two
// error windows. Reward is the *reduction* in error — learning progress —
// which is what keeps the baby off the noisy TV.
struct DnaCuriosity {
  float learn_rate;             // LMS rate of the forward model
  float fast_tau_ms;            // short error window
  float slow_tau_ms;            // long error window
  float gain;                   // progress -> reward
  // Predictive coding (DNA v15). How much of the predicted frame is taken off
  // the frame the ears deliver, before it is encoded. 0 is v14 exactly: the
  // forward model still runs and still pays curiosity reward, it just does not
  // reach the network. 1 subtracts the whole prediction, which makes B2 a pure
  // error module — it fires for the part of the sound the creature did not see
  // coming, and falls silent for the part it did.
  //
  // Two reasons to expect this to be worth more than the generic top-down
  // inhibition of v14. It is *specific*: the prediction for mel channel 7
  // cancels channel 7 and nothing else, where a random inhibitory tract turns
  // the whole module down. And the loudest predictable thing in this creature's
  // world is its own voice, which reaches its own ears (DNA v6) — so a forward
  // model driven by the same association module that drives the larynx is in a
  // position to cancel it, which is what reafference suppression is.
  //
  // The residual is rectified: a channel quieter than predicted reads as zero
  // rather than as negative energy, because the encoder's intensity population
  // code has no way to express "less than nothing". That is the standard
  // single-population approximation to predictive coding, and it does throw the
  // negative half of the error away. Splitting each channel's slice into ON and
  // OFF error units — the same trick the retina already uses here — is the
  // follow-up if this one measures well and the rectification is what limits it.
  float predict_gain;
  // What the forward model predicts. 0 is the model this creature has had
  // since M1: the absolute mel frame, from a coarse binning of association
  // activity and nothing else. 1 predicts the *change* from the frame before
  // it, so the model starts from "the world stays as it is" and has only to
  // learn the correction.
  //
  // Measured before it was built, in `pcprobe`. The absolute model loses to
  // persistence — predicting that the next frame looks like this one — in
  // every condition, and it is not learning its way out: R^2 goes 0.546 ->
  // 0.517 over four minutes while persistence holds flat. A prediction that
  // loses to a one-line baseline is not one to subtract from a sensory input,
  // and it is also a poor thing to pay curiosity reward for and a poor thing
  // for the growth detector to watch, which is why this is a switch on the
  // model rather than a detail of predictive coding.
  //
  // Persistence as a *prior* is not a hack bolted on to flatter the number.
  // Sensory adaptation is exactly this prior implemented in wetware: a neuron
  // that has been driven at one level stops reporting it, and what reaches the
  // next stage is the departure. Predicting the change and correcting it with
  // cortical state is the standard shape of a predictive-coding model.
  uint32_t persistence_base;
};

struct DnaModule {
  char name[kMaxNameLen];
  uint32_t role;                // ModuleRole
  uint32_t neurons;             // at birth
  uint32_t n_max;               // hard cap; the arena is sized for this
  uint32_t max_out_degree;      // axonal branching limit — see note below
  float extent[3];              // spatial volume
  float conn_radius;            // hard cutoff for intra-module wiring
  float conn_density;           // connection probability at zero distance

  // --- DNA v42: a synfire chain, laid down at birth -------------------------
  // `seqprobe` measured that the intra-module wiring above cannot carry a kick
  // forward for even 10 ms: it lands at r = 0.92 and reads 0.03 one bin later,
  // at every weight up to eight times the shipped one. `trajprobe` measured the
  // consequence at the output — an utterance is a HELD VOWEL, 10 Hz of movement
  // against the 750 Hz the body plan allows, and 1-8% of even that shared
  // between utterances. Reward cannot select a trajectory that is never
  // repeated, which is why every taught result in this project is a setpoint.
  //
  // The wiring above is distance-based and therefore SYMMETRIC: if i drives j
  // then j drives i just as hard, and a symmetric loop has no direction to
  // carry anything along. What a sequence needs is asymmetry — one population
  // driving the next and not the reverse. That is a synfire chain, and it is
  // structure rather than a constant, which is why no sweep of `conn_density`
  // or `weight_init` was ever going to find it.
  //
  // The chain is between POPULATIONS, not between neurons, and getting that
  // wrong is the first way this was built. Neurons are cut into consecutive
  // groups of `chain_group`, and every neuron in group k drives group k+1:
  //
  //   group k  ->  group k+1   at chain_density
  //
  // A per-neuron window instead of a group — i driving i+4..i+11 — was tried
  // first and does exactly nothing (reliability 0.022 against 0.034 for no
  // chain at all). It fails for a reason worth keeping: at that span each
  // target receives about three synapses from its predecessors, and three
  // coincident spikes at this weight cannot make a neuron fire. A synfire chain
  // needs CONVERGENCE — tens of inputs arriving together on each cell of the
  // next link — and convergence is what a group-to-group rule buys and a
  // narrow window does not.
  //
  // Nothing wraps. A wrapping chain is a loop that either sustains forever or
  // seizes; a finite one is a syllable, which is the thing that is missing.
  //
  // SHIPS OFF at chain_weight = 0, which skips the pass entirely and is
  // bit-identical to the pre-v42 creature.
  //
  // This is the cheap stepping stone, and it is deliberately INNATE: the chain
  // is a fixed genome-specified sequence, so reward can select where in it to
  // sing but cannot change what it is. The interesting version — a chain that
  // self-organises out of asymmetric plasticity — needs this same wiring
  // primitive and this same measurement, and is not worth attempting until a
  // hand-built chain is shown to sustain anything at all in this kernel.
  float chain_weight;           // 0 disables the whole pass
  float chain_density;          // connection probability from group k to group k+1
  uint32_t chain_group;         // neurons per link; 0 disables
  float chain_delay_ms;         // one link's delay, and so the step of the chain
  float threshold;
  float v_rest;
  float leak_tau_ms;
  float refractory_ms;
  float target_rate_hz;         // homeostatic setpoint
  float inhib_fraction;
  float inhib_gain;             // inhibitory weights scale by this
  float weight_init;            // mean initial |weight|
  float noise_amp;              // spontaneous drive; also the babble source
  // The synaptic homeostasis hypothesis (§3.1 meets §3.6), per module: how
  // strongly this module's intrinsic plasticity and synaptic scaling act while
  // the creature is awake, and while it sleeps.
  //
  // Global versions of these were tried first and the result is why they are
  // here instead. Weakening regulation everywhere does preserve G2's reward
  // effect — measured directly, the rewarded-share advantage at 420 s goes from
  // +0.0012 to +0.0518 — and it also drives the babble duty cycle to 0.93,
  // because the vocal module already sits 1.8 Hz above its target and the same
  // dial was holding it down. Two demands on one number, in opposite
  // directions.
  //
  // A real neuromodulator is not a global constant either: it is released into
  // some regions and not others, which is exactly the freedom the single dial
  // was missing.
  //
  // v11 splits each of those two numbers again, because §3.1's two mechanisms
  // are not one mechanism with two names and the larynx is where that shows.
  // Intrinsic plasticity moves a threshold to hold a firing rate: that is what
  // keeps the babble duty cycle where the genome asked, and relaxing it is what
  // made the creature drone. Synaptic scaling multiplies a whole afferent set
  // back inside a band: that is what erases a rewarded weight change before it
  // can compound. Under v9 the larynx had to keep both at full strength to
  // avoid the drone, and so it kept the eraser too.
  //
  // Biologically the split is the more honest layout anyway. Threshold
  // regulation is a cell-intrinsic conductance change; synaptic scaling is a
  // receptor-trafficking process at the synapse. They share a purpose, not a
  // machine, and they run on different clocks.
  // --- DNA v57: WHAT the homeostat regulates ---------------------------------
  // Intrinsic plasticity is `threshold_[i] += ip_rate * (rate_ema_[i] - target)`,
  // which is PER NEURON: each neuron's own rate error moves its own threshold.
  //
  // `stageprobe` measured what that costs. The larynx's readout is a centroid, so
  // it reads the TILT -- which neuron in a group fires more. A per-neuron rate
  // homeostat drives every neuron toward the SAME rate, so it does not merely damp
  // an injected bias, it actively FLATTENS the tilt, which is the one thing the
  // centroid can see. Measured: `bias -> rate` runs at 0.34 with IP on and 0.91
  // with it off, and with IP on the mean rate FALLS as drive doubles.
  //
  // That is the ninth appearance of this project's common-mode wall, and the first
  // where the mechanism is named: a signal that lives in WHICH unit fires, meeting
  // machinery that regulates HOW MUCH each unit fires.
  //
  //   0 — per neuron. The shipped rule, and bit-identical.
  //   N — pool over N equal slices of the module: every live neuron in a slice
  //       gets the same step, driven by that slice's MEAN rate error. The common
  //       mode is still regulated -- which is what v9 built IP for and v50 showed
  //       cannot simply be removed -- while the tilt INSIDE a slice is left alone.
  //
  // THE SLICE COUNT IS THE WHOLE DESIGN, and getting it wrong cost a run. Pooling
  // over the WHOLE vocal module (N = 1) dilutes the error by nine, because the
  // larynx has nine articulator groups and a bias steers one of them: the
  // homeostat then pushes back 2.6x less than the per-neuron rule and the module's
  // mean rate runs away. Measured -- transfer recovered to 0.82, regulation gone,
  // 15.98 Hz against the shipped 5.18. For the larynx the right N is
  // `kVocalGroups`, because that is the unit the readout pools over, so a slice
  // sees the drive undiluted and the tilt it must not flatten is inside it.
  //
  // WHAT WOULD REFUSE IT: the slice's mean rate drifting away from target. A
  // homeostat that keeps the tilt by giving up regulation is just IP turned off
  // with extra steps, and v50 already measured that as worse.
  // --- DNA v58: does the homeostat treat LEARNING as a fault? ----------------
  // The IP error is `rate_ema_[i] - target_rate_[i]`, so a neuron that reward has
  // deliberately pushed up reads as firing too fast and gets pushed back down.
  // That is the compression, measured: `bias -> rate` runs 0.34 with the homeostat
  // on and 0.91 with it off (`stageprobe`).
  //
  // Every route tried before this one changed how much bias reward could write or
  // how it was read, and all thirteen failed. This changes what the regulator
  // counts as an error:
  //
  //     err = rate_ema_[i] - (target_rate_[i] + ip_bias_gain * delivered_bias_i)
  //
  // so a neuron carrying a learned bias is ALLOWED to fire faster, by as much as
  // the bias asked for. Input-driven rate stays fully regulated -- which `ipoff`
  // proved is essential, dF1 103.9 -> 17.7 and gain to 1.00 without it -- and only
  // the deliberate, learned offset is exempt. The network stays homeostatic about
  // everything it did not choose.
  //
  // THE UNITS. `delivered_bias_i` is a drive, and the target is a rate in Hz, so
  // the gain converts one to the other. It is a genome field and not a derived
  // constant precisely because that conversion is the thing being measured: this
  // project has had four guessed constants cost a run each, so the sweep is the
  // experiment rather than a number chosen in advance.
  //
  // WHAT WOULD REFUSE IT, and it is the failure `ipoff` already demonstrated: the
  // larynx's rate running away. Exempting the bias must not become exempting the
  // neuron. The pair has to move together -- delivered dF1 up AND rate still near
  // target -- or this is `ipoff` with extra steps.
  //
  // 0 is the shipped rule and bit-identical.
  float ip_bias_gain;
  uint32_t ip_pool;
  float ip_wake_scale;
  float ip_sleep_scale;
  float syn_wake_scale;
  float syn_sleep_scale;
  // DNA v50. Inhibitory synaptic plasticity — the third regulator, and the
  // only one of the three that regulates a rate without spending a budget that
  // runs out. Vogels, Sprekeler, Zenke, Clopath & Gerstner, Science 2011.
  //
  // 0 is off and is bit-identical to v49. It is off everywhere in the shipped
  // genome; the whole mechanism is one branch on this field.
  //
  // WHY IT EXISTS. `ipctx` measured what happens when a second afferent
  // arrives at the larynx: the threshold climbs +1.2 to +2.8 into a
  // [0.20, 4.00] clamp and a quarter to five-sixths of the module ends the
  // session PINNED at threshold_max. That is the shape of a regulator running
  // out of range, and it is not a tuning accident — a threshold is a bounded
  // quantity, so threshold regulation has a finite budget by construction, and
  // a sustained new input spends it. The creature's other rate regulator does
  // not help: synaptic scaling is multiplicative on the whole afferent set and
  // v11 measured that it never executes on the larynx at all.
  //
  // Inhibition has no such bound. Vogels' rule drives each neuron's inhibitory
  // input until the neuron sits at a target rate, and it does so at the
  // synapse, per afferent — so a new excitatory input is cancelled by matched
  // inhibition rather than by a threshold every OTHER input then has to climb.
  // That is the difference the mechanism is for: raising a threshold attenuates
  // every afferent this neuron has, and growing inhibition attenuates the one
  // that caused the error.
  //
  // THE RULE, and why the constant is derived rather than guessed. Vogels'
  // spike-timing form has mean drift eta * nu_pre * (nu_post - rho0), i.e.
  // gradient descent on the postsynaptic rate error with the presynaptic rate
  // as the input. Written here in that mean-field form on the rates the
  // creature already keeps, and normalised so that one pass moves the neuron's
  // mean drive by exactly what one pass of intrinsic plasticity moves its
  // threshold:
  //
  //     x_s   = rate_ema[source of s] / spike_rate_unit   (drive per tick per
  //                                                        unit of weight)
  //     dw_s  = -isp_gain * ip_rate * (rate - target) * x_s / sum_t x_t^2
  //
  // so sum_s dw_s * x_s = -isp_gain * ip_rate * (rate - target). At
  // isp_gain = 1 inhibition removes per pass exactly the drive a threshold step
  // would have removed, which makes `isp_gain` the same kind of number
  // `scaling_rate` is — a fraction of the error corrected per pass — and leaves
  // no free constant to fit. Four guessed constants have cost this project a
  // run each; ip_rate is already calibrated, so ISP is quoted in units of it.
  //
  // Inhibitory afferents only, which is what makes it Vogels' rule and not
  // another synaptic scaling. Excitatory weights are untouched, so nothing here
  // erases what reward wrote — the failure mode that made v11 split this field
  // in the first place.
  float isp_gain;
  // How much this module's spontaneous drive answers to the exploration signal
  // (see DnaExploration). 0 leaves it at the fixed noise_amp above, which is
  // what every module did before DNA v10; 1 hands it the full range between
  // floor and ceiling.
  //
  // Per module because LMAN projects to RA and not to the whole brain. The
  // creature that explores is the one making the movement, and adding noise to
  // the ears in proportion to how badly the larynx is doing would be a
  // different and much stranger animal.
  float explore_scale;
  // Divisive normalisation (DNA v12). How strongly this module divides each
  // neuron's *synaptic* drive by how active the module currently is, relative
  // to its own target rate. 0 leaves the drive untouched, which is what every
  // module did before v12 and is bit-identical to it.
  //
  // Per module because normalisation pools are local: a cortical neuron is
  // divided by its own neighbourhood, not by the whole brain. Applied to the
  // synaptic drive only and not to noise or bias — normalisation is a circuit
  // phenomenon, and dividing the babble source by it would make the larynx
  // quieter rather than more selective.
  //
  // What it buys that intrinsic plasticity cannot: IP acts on one neuron over
  // seconds and pushes every neuron toward the *same* rate, which is a force
  // for a uniform code. Normalisation acts across the population within a tick
  // and lets the best-driven neurons keep their drive while the rest lose
  // theirs. It is also what separates "this module is busy" from "this module
  // is saying something different" — the confound that capped the
  // vision->central density at 0.06.
  float norm_gain;
  // How fast synapses *onto* this module learn, as a multiple of [stdp].eta
  // (DNA v13). 1.0 is what every module did before and is bit-identical to it.
  //
  // Postsynaptic, not presynaptic, because that is where plasticity is gated in
  // a real synapse — the NMDA receptor is on the receiving side. So this says
  // "this module learns fast", not "this module teaches fast", and a
  // hippocampus can learn quickly from a cortex that is still learning slowly
  // from everything else. That asymmetry is the whole point of a complementary
  // learning system: one rate would either wash out cortical statistics or make
  // episodes too slow to catch.
  float eta_scale;
  // DNA v20. Which neuromodulator channels this module's plasticity listens to.
  // Only read when [neuromod] enabled is true; otherwise the single summed
  // scalar is used and these are ignored.
  //
  // The creature's reward has four terms — the caregiver, hunger, comfort and
  // curiosity — and until v20 they were summed into one number delivered to
  // every synapse in the brain. `dwprobe` measured what that costs: with the
  // caregiver silent the weights still move 76% as much, because three of the
  // four channels are object-blind and none of them knows which toy is in view.
  // A real neuromodulator is not global either; it reaches some regions and not
  // others, which is the freedom the single dial never had.
  float nm_external;   // the caregiver
  float nm_hunger;
  float nm_comfort;
  float nm_curiosity;
  // DNA v21. A pooling interneuron class: this module subtracts
  // `ffi_gain` x the *population mean rate* of module `ffi_source` from every
  // one of its neurons' synaptic drive. -1 for ffi_source disables it.
  //
  // This is the one operation the measurements actually call for and the
  // genome could not express. `projprobe` showed that what a random sparse
  // tract delivers is dominated by an object-independent common mode, and that
  // subtracting each moment's population mean recovers the buried code —
  // vision 0.510 -> 0.940, central 0.500 -> 0.690, label-free. Divisive
  // normalisation cannot do it: `norm_gain` computes one scalar per module and
  // *multiplies*, which rescales the common mode and the signal together.
  // Subtraction changes their ratio; multiplication cannot.
  //
  // Why a dedicated class rather than the existing inhibitory neurons. A
  // `source = "inhibitory"` projection was tried on central->vocal and read
  // flat, because it draws a random subset of the source's own 20% inhibitory
  // pool — a poor estimator of the population mean, and one that carries its
  // own selectivity. A pooling interneuron samples the source broadly and
  // inhibits uniformly, which is what a PV basket cell does and what makes it
  // a common-mode estimator rather than another feature detector.
  // v24: the subtraction is now weighted per neuron by how much of the source
  // module that neuron actually receives, normalised to mean 1 so this gain
  // keeps the scale it had in v21/v22. A uniform term (v21-v23) does not match
  // what `centred` computes unless every target has identical fan-in, and at
  // density 0.03 the spread is about 18%.
  int32_t ffi_source;   // module index to pool from, -1 for none
  float ffi_gain;
  // DNA v44. A post-stimulus REBOUND: this module's drive rises when the named
  // source's activity FALLS. -1 disables it and 0 gain is bit-identical to v43.
  //
  //     drive += rebound_gain * max(0, mean_rate[src] - pool_fast_[src])
  //
  // Both terms already exist — `pool_fast_` is the interneuron's tens-of-ms
  // estimate and `mean_rate` is a one-second EMA — so slow-minus-fast is an
  // OFFSET detector for free, the mirror of the depressing synapse's onset
  // detector. During sustained input the two converge and the term vanishes;
  // when input stops the fast pool collapses, the slow one lags, and the
  // difference decays over the slow EMA's own time constant.
  //
  // WHY. `turntake` measured that the creature does not answer: after a word it
  // RECOVERS toward baseline (0.408 at 200-600 ms against its own 0.440) rather
  // than overshooting it. The listening reflex is an inhibitory auditory->vocal
  // tract whose suppression outlasts the word, so an answering burst needs a
  // term of the opposite sign that outlasts the reflex. This is that term, and
  // it has to clear roughly 0.03-0.06 of voiced fraction to show.
  //
  // Rectified at zero on purpose: without that, a module whose source is RISING
  // would be suppressed, which is a second listening reflex nobody asked for.
  int32_t rebound_source;
  float rebound_gain;
  // DNA v45. The rebound's own baseline. 0 is v44 exactly.
  //
  // v44's term is rectified — max(0, slow - fast) — and rectifying a
  // fluctuating difference gives a POSITIVE MEAN even when nothing is
  // happening. Measured: it lifts `vocal`'s silent-arm voiced fraction from
  // 0.379 to 0.45. While a word plays the fast pool sits above the slow one and
  // the term is exactly zero, so the word REMOVES that tonic lift on top of
  // applying the listening reflex, and the creature falls to 0.018.
  //
  // The burst that follows is therefore two things at once: a genuine response
  // to the offset, and the restoration of a baseline the creature was deprived
  // of. Subtracting the term's own slow mean removes the second and leaves the
  // first:
  //
  //     raw = max(0, slow - fast)
  //     drive += rebound_gain * (raw - mean)      mean tracks raw on this tau
  //
  // The tau must be long relative to the transient it is meant to preserve. The
  // rebound decays on the source's one-second EMA, so anything at or under a
  // second would subtract the event along with the baseline; seconds, not
  // hundreds of ms.
  float rebound_mean_tau_ms;
  // DNA v40. Where the pooling interneuron lands, and whether its weight
  // learns. Both 0 is the pre-v40 module exactly.
  //
  // `ffi_apical` moves the subtraction from the soma's synaptic drive onto the
  // apical compartment. That is the whole architectural change: at the soma a
  // pooled inhibition is gain control, and on the tuft it is a prediction being
  // cancelled. The module needs an apical compartment for it to land in —
  // `apical_threshold` above zero and a tract marked apical — or the genome is
  // refused, for the same reason v29's gate is.
  //
  // `ffi_learn` is the rate at which each neuron's own `ffi_w_` moves to make
  // the residual zero:
  //
  //     ffi_w_[i] += ffi_learn * v_apical_[i] * ffi
  //
  // Positive residual means the tuft is receiving more than the interneuron
  // predicts, so the weight rises until it does not. It is clamped at zero
  // from below: an inhibitory pooling weight that went negative would stop
  // being inhibitory and the microcircuit would run away rather than settle.
  //
  // At `ffi_learn` 0 the weight stays at v24's in-degree-weighted value, which
  // is the mechanism that measurably worked (+0.077, 3/3 families) and is worth
  // keeping as the control arm rather than replacing.
  uint32_t ffi_apical;
  float ffi_learn;
  // DNA v25. The apical compartment. Until now a neuron here has been a point:
  // every synapse, from every source, summed into one membrane. A real
  // pyramidal cell is at least two electrically separated compartments — a
  // perisomatic one that feedforward input drives directly, and an apical tuft
  // 500 um away that top-down input arrives on and that cannot make the soma
  // fire on its own. What the tuft does instead is generate a slow regenerative
  // calcium plateau, and a soma that is *already* being driven responds to that
  // plateau with a burst. Larkum's coincidence detector: feedforward alone
  // gives regular spiking, feedback alone gives nothing, both together give a
  // burst.
  //
  // Why this creature needs the distinction rather than merely deserving it.
  // DNA v14 added top-down feedback and had nowhere to put it, so it lands on
  // the same membrane as the sensory input and is indistinguishable from it —
  // which is why it had to be built as *inhibition* to keep the loop from
  // diverging (see the v14 note above). A segregated compartment is the reason
  // real cortex can afford excitatory feedback: it modulates rather than
  // drives, so there is no positive feedback loop to run away.
  //
  // The gain is multiplicative on the synaptic drive, not additive to it, and
  // that is the whole content of "segregated". An additive plateau would let
  // apical input fire the soma by itself, which is exactly the property a
  // two-compartment neuron exists to deny. Multiplying preserves it: with no
  // feedforward drive there is nothing to amplify.
  //
  // apical_threshold <= 0 disables the compartment on this module, and no
  // projection marked apical means no input reaches it in any case, so a v24
  // genome is bit-identical under a v25 core.
  float apical_tau_ms;      // tuft integration constant; tens of ms, not the soma's 5
  float apical_threshold;   // plateau trigger; <= 0 disables the compartment
  float apical_gain;        // somatic gain during a plateau: drive x (1 + gain)
  float apical_plateau_ms;  // how long one plateau lasts
  // DNA v26. Subthreshold oscillations: a theta rhythm, a gamma rhythm nested
  // inside it, added to every neuron in the module as a current. Both
  // amplitudes at zero is off and is bit-identical to v25.
  //
  // The motivation is a specific measured failure, not the fact that cortex
  // oscillates. `eligprobe` shows the eligibility trace on central->vocal is
  // large but **object-blind** — it correlates +0.93 between the two
  // conditions. The reason is structural: pair-based STDP adds
  // `+a_plus * trace_pre` and subtracts `-a_minus * trace_post`, both scaling
  // with the same firing rates, so the rule is very nearly rate-balanced by
  // construction — and central codes the object as a *rate* difference. STDP
  // is a timing rule being asked to read a rate code.
  //
  // An oscillation is the standard way that conversion happens in cortex. On a
  // rising subthreshold ramp, a neuron with more synaptic drive crosses
  // threshold *earlier in the cycle* than one with less: phase-of-firing
  // coding. The rate difference the rule cannot see becomes a spike-timing
  // difference, which is the only thing it can see. The falsifiable prediction
  // is therefore not about accuracy anywhere — it is that the trace on
  // central->vocal becomes object-conditional, measured by the probe that
  // found it blind.
  //
  // Added as a current rather than as a gain, because that is what the
  // mechanism has to be for the argument above to hold. A multiplicative term
  // scales each neuron's own drive and cannot reorder threshold crossings; a
  // shared additive ramp is what makes crossing time a function of drive.
  //
  // Gamma nests in theta the way it does in cortex: `gamma_theta_coupling` at
  // 1 gives gamma full amplitude at the theta peak and none at the trough, at 0
  // gives a flat gamma independent of theta phase.
  float theta_hz;
  float theta_amp;
  float gamma_hz;
  float gamma_amp;
  float gamma_theta_coupling;
  // DNA v28. The critical period: how much this module can still learn, as a
  // function of its own age. The reward-gated learning rate onto this module is
  // multiplied by
  //
  //     critical_floor + (1 - critical_floor) * exp(-age / critical_tau_ms)
  //
  // so it starts at 1 and settles at the floor. `critical_tau_ms` <= 0 disables
  // it and is the pre-v28 creature.
  //
  // Per module because that is the one thing everybody knows about critical
  // periods: they do not close together. Ocular dominance shuts within months
  // and phonology stays open for years, in the same head. A single global
  // schedule would be the version that cannot express the interesting case.
  //
  // Why a brain would want plasticity to close at all is the part worth stating,
  // because it is not obvious that less learning is ever better. A rate that
  // stays high forever is a brain that keeps overwriting what it knows, and this
  // creature has the sharpest possible demonstration of that: G2's reward effect
  // was being *erased* by its own regulation until DNA v9 turned the regulation
  // down per module. Closing the period is the developmental version of the same
  // move — learn while the input is worth learning from, then protect it.
  float critical_tau_ms;
  float critical_floor;
  // DNA v29. Plateau-gated plasticity: how much the eligibility written onto
  // this module's neurons depends on their apical tuft being in a plateau.
  //
  //     factor = (1 - plateau_gate) + plateau_gate * (in a plateau ? 1 : 0)
  //
  // At 0 the rule is the v28 one exactly. At 1 a synapse becomes eligible only
  // during a plateau on its *postsynaptic* neuron.
  //
  // This is the one idea left that attacks the blocker head-on instead of
  // routing around it, and it is motivated by a measurement rather than by
  // theory. The blocker is that three-factor learning's third factor is a
  // global scalar: it can scale a whole tract up or down, but it is the same
  // number for every synapse, so it cannot make one tract do different things
  // for two different inputs. Eight variants of that scalar have now been
  // refuted, and the eligibility on central->vocal is object-*weak* (0.654
  // against the arcuate's 0.892 on the identical readout).
  //
  // A plateau is not a scalar. It is per-neuron, it is input-specific, and DNA
  // v25 measured that vocal's plateaus discriminate cube from ball at **0.835**
  // where the same neurons' spikes manage 0.524 — with an object-blind control
  // at 0.529, so the tuft reports what its input carries rather than being an
  // easier thing to classify. Gating eligibility on it makes the learning rule
  // conditional **by construction**: during a cube the plastic neurons are the
  // ones the cube's tuft input plateaus, during a ball they are a different
  // set, and a single global reward then writes two different things.
  //
  // Both halves of the STDP pair are gated, and on the postsynaptic neuron's
  // state in both cases. Gating potentiation alone would leave depression
  // running whenever the tuft is quiet, which is a net downward drift dressed
  // up as a gate rather than a gate.
  //
  // A gate > 0 on a module with no apical compartment is rejected rather than
  // silently ignored: it would multiply every eligibility by (1 - gate) and
  // switch learning off, which is a mechanism that looks like it ran.
  float plateau_gate;

  // DNA v32. Lateral competition inside a module, so a population code can
  // have a *place* in it.
  //
  // The problem it is built for, measured rather than assumed. The vocal
  // readout is a centroid over neuron index — value = sum(rate_i * i) / sum
  // (rate_i) — and every parameter read that way is pinned near the middle of
  // its range while every parameter read as a firing rate uses all of its. The
  // instantaneous centroid is not stuck: it ranges 0.068 to 0.880, which on the
  // formant map is F1 from 300 Hz to 910 Hz, real vowel territory at both ends.
  // What it never does is DWELL. An untuned group excited by an arbitrary input
  // produces a wandering average, and an average that wanders is noise however
  // wide it wanders — there is no posture for a reward to find twice.
  //
  // So this is not about widening the range. The acoustic yardstick says a
  // +/-1sd swing of the F1 the creature ALREADY delivers is d' = 3.2, which a
  // listener hears. It is about making a position in the group stable enough to
  // be aimed at.
  //
  // The mechanism is local excitation against the field mean: each neuron's
  // drive gains `lateral_gain` x (smoothed rate over its neighbourhood minus
  // the field's own mean rate). Locally-active regions reinforce themselves and
  // suppress the rest, which is the standard continuous-attractor arrangement
  // and produces a bump whose position is set by whichever part of the field
  // the afferents happen to favour. Index then means something — to a neuron's
  // neighbours rather than to its afferents, which is enough for the centroid
  // to have a metric under it.
  //
  // Rate-based rather than spike-based, exactly as `ffi_source` above already
  // is: this is the same interneuron approximation the pooling class uses, on
  // the same `rate_fast` the decoder reads.
  //
  // `lateral_fields` tiles the module into that many competitive fields using
  // the same `slice_begin` the decoders use, because a bump has to form inside
  // ONE readout group. A single field spanning the vocal module would light one
  // group and starve the other eight, taking voicing and loudness with it.
  //
  // gain 0 is off and is bit-identical to not having it.
  float lateral_gain;    // strength; 0 disables the whole mechanism
  float lateral_sigma;   // excitation width, as a fraction of one field
  uint32_t lateral_fields;  // competitive fields per module; 0 or 1 = whole module

  // DNA v37. What counts as a burst in this module, and what the apical
  // compartment does about it.
  //
  // `burst_ms` is the inter-spike interval under which a spike is scored as
  // part of a burst rather than as a lone event. 0 means this module has no
  // burst code at all and is bit-identical to the pre-v37 creature. A real
  // pyramidal burst is two to four spikes at 100-200 Hz, so the interval that
  // means "burst" is a handful of milliseconds and not a tenth of the
  // refractory period — set it too wide and every spike in a busy module is a
  // burst spike, which is a rate code with a new name.
  //
  // `burst_refrac_scale` is how the tuft gets a say. Larkum's BAC firing is a
  // dendritic calcium spike turning a somatic single spike into a burst, and
  // the cheapest faithful version of that here is to shorten the refractory
  // period while the tuft is in a plateau: the same drive then produces a
  // doublet where it produced one spike. 1.0 is no effect and is the pre-v37
  // creature exactly; below 1 an apical plateau makes bursting easier.
  //
  // This is the whole causal chain the mechanism needs — feedback arrives on
  // the tuft (v14 + v25), the tuft raises burst probability (here), and the
  // burst signs the weight change (DnaProjection::burst_learn) — and each link
  // is separately measurable by `burstprobe`, which is the point of splitting
  // it this way rather than hiding it in one number.
  float burst_ms;
  float burst_refrac_scale;

  // DNA v39. This module's eligibility time constant, as a multiple of the
  // genome's global tau_elig. 1.0 is what every module did before and is
  // bit-identical to it.
  //
  // Read on the POSTSYNAPTIC side — a synapse decays at its target module's
  // rate, not its source's — because that is what e-prop's prediction is
  // about: the trace's timescale tracks the history-dependence of the neuron
  // whose firing the credit is for.
  float elig_tau_scale;

  // DNA v71. Per-neuron HETEROGENEITY in this module's two intrinsic constants.
  // Both are the standard deviation in LOG space, so the draw is
  // `value * exp(sigma * normal())`: the genome field stays the median, the
  // spread is multiplicative, and a positive quantity cannot be drawn negative.
  // Perez-Nieves et al. (2021) report the distributions a learning rule
  // converges on as log-normal or gamma, which is the shape being imitated here
  // rather than guessed.
  //
  // 0.0 is OFF and is BIT-IDENTICAL to v70: the draw is skipped entirely rather
  // than drawn and multiplied by zero, because consuming an rng value would
  // shift every later draw in the stream — positions, E/I assignment, wiring —
  // and move the pinned hash without changing a single parameter.
  //
  // WHY THIS MODULE AND NOT THE WIRING. `stageprobe` decomposed the naming
  // ceiling by stage and found the compressive one at the learned operating
  // point is `bias -> rate` at 0.34, against 0.66 for pooling: the limit is the
  // NEURON's drive-to-rate transfer, not how many of them there are. These two
  // fields are the smallest change that acts on that stage.
  //
  // A PREDICTION, recorded before the first run: `threshold_sigma` should buy
  // something and `leak_tau_sigma` should not. Threshold spread is a GAIN
  // property, which is what this creature's rate-coded learning reads;
  // Perez-Nieves's gains are largest on tasks with rich TEMPORAL structure, and
  // the delay axis established four ways over that this creature does not read
  // fine timing. If the tau half helps anyway, the rate-coding synthesis is
  // wrong and that is worth more than the parameter.
  float threshold_sigma;
  float leak_tau_sigma;
  // DNA v73. The third and last intrinsic constant, for the same reason as the
  // first two: `stageprobe` put the ceiling in the NEURON's drive-to-rate
  // transfer, v71 measured the OFFSET (threshold spread costs 61% of the
  // lesson, monotone, no optimum) and v72 measured the leak (nothing, learned
  // or random). `refractory_ms` is what is left — a per-module scalar
  // identical for every neuron for life, moved by nothing, not even
  // homeostasis.
  //
  // WHAT IT ACTUALLY CONTROLS, which is not what its name suggests. A
  // refractory tick is not a blocked spike: `network.cpp` clamps the membrane
  // to rest while `tick_ < refrac_until_`, and the inbox slot was already
  // drained above that branch, so input arriving in the window is DISCARDED.
  // The quantity this constant sets is therefore the share of its input a
  // neuron throws away, which is `rate * refractory_ms` — and at the vocal
  // module's 5 Hz setpoint, three milliseconds is 1.5% of the time.
  //
  // THE DOSE IS NOT THE SIGMA, and that was measured before this field was
  // written. Two pre-flights, neither of which needed a build:
  //
  //   (1) QUANTISATION (`tools/refrac_quantisation.py`). The genome is 3.0 ms
  //       at dt 1.0, so `refrac_ticks_` is the integer 3 and a spread has to
  //       survive rounding. sigma 0.05 leaves 99.9% of neurons on 3 ticks —
  //       VACUOUS, so v71's 0.05 rung cannot be reused here. sigma 0.30 moves
  //       58% of them onto a six-point lattice at CV 0.320, against a
  //       continuous log-normal's 0.307: matched as a relative spread in the
  //       constant.
  //   (2) LEVERAGE (`calibrate` across refractory_ms 1/3/6/12/24). Monotone in
  //       all four self-driven modules, and weak: an 8x change in the constant
  //       moves vocal 4.12 -> 3.47 Hz, so d log rate / d log refractory is
  //       -0.083. Matched as a spread in the constant is therefore NOT matched
  //       as a spread in rate, which is the quantity v71's 61% was delivered
  //       in.
  //
  // A PREDICTION, recorded before the first run. `calibrate` FAILS at
  // threshold_sigma 0.04 — it is a sensitive, already-calibrated detector of a
  // spread that has moved the operating point. The duty-cycle account above
  // says this field cannot move it comparably, so `calibrate` should still
  // PASS at refractory_sigma 0.30 and plausibly at 1.00. If it does, then
  // equal sigma is not equal dose by a factor of at least 7.5 and a lesson
  // cost measured here is NOT like-for-like against the threshold's 61% — the
  // honest output is the dose ratio, not a null. If instead it breaks early,
  // the blackout account is wrong and the leverage lives somewhere other than
  // the discarded-input fraction, which is worth more than the parameter.
  float refractory_sigma;
  // --- DNA v74: exempt the READOUT'S OWN COORDINATE from regulation ----------
  // `stageprobe` put the ceiling's compression in intrinsic plasticity:
  // `bias -> rate` runs 0.34 with the larynx's homeostat on and 0.91 with it
  // off. Three generations have now tried to keep the tilt the readout reads
  // while keeping the regulation the creature needs, and each exempted the
  // wrong thing:
  //
  //   v57 ip_pool = 9     one pooled error per articulator group. Exempts 13 of
  //                       the 14 directions in a group — everything but its
  //                       mean. Transfer 0.34 -> 0.51 and `ippool` measured the
  //                       delivered formant NOT following: -15.6 +/- 17.5
  //                       (-0.90 SE), with `aligned` HALVED 0.0458 -> 0.0237.
  //   v58 ip_bias_gain    exempts the learned bias AMOUNT, in whatever
  //                       direction it happens to lie — a magnitude and not a
  //                       direction. aligned +21%, and dF1 ~ aligned^0.61 turns
  //                       that into +12.3% against the x1.68 the ceiling needs.
  //   v74 (this)          exempts ONE direction of fourteen: the group's
  //                       zero-mean ramp.
  //
  // WHY THE RAMP IS THE RIGHT DIRECTION, and this is not a new claim. The
  // larynx reads each articulator group as a rate-weighted centroid over neuron
  // index, so the group's zero-mean ramp is not a hint about the answer — it is
  // the readout's own coordinate, which is stated in `ctx_gain_mode`'s comment
  // above and is the basis of mode 1. `ctxgain` then measured that the
  // ESTIMATOR loses nothing by working in it: 18 ramp parameters match 252
  // per-neuron ones. The regulator is the one part of this creature that still
  // does not speak in the readout's coordinates, and this field is that and
  // nothing else — the same `ctx_ramp_` and `inv_ramp_ss_` mode 1 already
  // builds, applied to the IP error instead of the reward gradient.
  //
  // THE RULE. Per articulator group, with r_i the stored zero-mean ramp:
  //
  //     err_i  ->  err_i - ip_ramp_exempt * r_i * (sum_j r_j err_j) / sum_j r_j^2
  //
  // At 1.0 the ramp component of the error is removed exactly and the other
  // thirteen directions, the group's mean among them, are regulated exactly as
  // they ship. It is a float and not a flag because this project has had four
  // guessed constants cost a run each: a partial exemption is a dose, and a
  // dose can be laddered.
  //
  // WHY IT IS NOT v57 WITH EXTRA STEPS, by the mechanism v57's own write-up
  // named. `ippool` explained its estimator cost precisely: pooling pushes the
  // threshold back 3x harder (+0.344 against +0.105), because every neuron in a
  // slice receives the slice's MEAN error where per-neuron errors of opposite
  // sign largely cancel, and a harder-pushed slice is noisier to estimate a
  // gradient in. This subtracts a component rather than replacing each error
  // with a mean, so the uniform direction stays exactly as regulated as it
  // ships and the common push does not grow. That is a prediction, not a hope:
  // if the threshold push comes back at v57's +0.344, this is pooling in
  // disguise and the arm refutes itself before dF1 is read.
  //
  // AND POOLING'S OTHER HALF ALREADY PAID, which is the reason to expect the
  // plant half to work. `aimpool` ran ip_pool = 9 on the actuator and cut
  // hysteresis 107.1 -> 7.0 Hz, 97% of the way to the homeostat-off plant. So
  // relieving per-neuron regulation along the read direction demonstrably fixes
  // the plant; the estimator was the only thing that stopped v57.
  //
  // A PREDICTION, recorded before the first run, and the bar is v58 and not
  // zero. `aligned` must beat v58's +21%, because dF1 ~ aligned^0.61 already
  // closes +21% by arithmetic (x1.123 against the x1.68 the ceiling needs). A
  // positive that lands near x1.2 is this line closing again, not a result.
  //
  // WHAT WOULD REFUSE IT, three ways, each measured on a column already on file
  // from `ippool`: the transfer not moving past v57's 0.51 (then the
  // compression is not acting along the ramp and the geometry claim is wrong);
  // `aligned` halving the way v57's did (then the cost is not about how broadly
  // regulation is relieved); or the larynx rate drifting past v57's 19% (then
  // it is v50's refused trade and exempting a direction has become exempting
  // the neuron).
  //
  // THE EXEMPTION IS EXACT ONLY AT CENTROID 0.5, which is worth stating because
  // it is the one approximation here. The centroid's true sensitivity to neuron
  // i is proportional to (p_i - value), so the direction it responds to is the
  // ramp only when the group reads at its centre. `pool_beta`'s comment records
  // that the F1 centroid never leaves the middle fifth of its range over 12000
  // motor frames (histogram 0 0 0 0 4298 7702 0 0 0 0), so the ramp is a close
  // approximation throughout — and it is the SAME approximation mode 1's
  // estimator already makes, which is what keeps the two in one coordinate
  // system rather than two.
  //
  // 0 is the shipped rule and bit-identical. Refused together with ip_pool in
  // dna.cpp: they are competing answers to one question, and a pooled error has
  // no within-group structure left for a projection to remove.
  float ip_ramp_exempt;
};

// max_out_degree is what makes growth allocation-free: every neuron owns a
// fixed slice of the synapse pool, so adding a neuron in M4 never has to move
// anyone else's synapses. It costs memory we may not use — that is the trade
// for never calling an allocator after birth. The same slicing is reused for
// the reverse (incoming) index, so it bounds in-degree as well.

struct DnaProjection {
  uint32_t src, dst;            // module indices
  // For kRandom, the probability that any given pair is connected. For kGabor,
  // a thinning factor applied *after* the geometry has chosen the pair, so that
  // a genome can build a sparse map without changing the shape of the field.
  float density;
  float weight;
  float delay_ms;
  float delay_jitter_ms;
  uint32_t kind;                // ProjectionKind
  uint32_t source;              // ProjectionSource; kEither is the pre-v14 rule
  // DNA v23. A reward-INDEPENDENT Hebbian rate for this pathway alone. 0 is off
  // and is bit-identical to v22.
  //
  // DNA v19 showed a *global* Hebbian term cannot work: it potentiates every
  // tract at once — including the dense auditory->vocal arc — and the creature
  // drones at rates as low as 0.002, with no window between stable and useless.
  // But the classical-conditioning route only ever needed it on **one** pathway:
  // vision->vocal, the conditioned stimulus. The word already drives the right
  // vocal pattern natively (echo 0.825, above G3's 0.75 bar) and the object now
  // reaches vocal at 0.720, so pairing the two and binding only the CS side is
  // the one route to G3 that never needs reward to name the object.
  //
  // Stored as a (source module, target module) pair rather than per synapse,
  // because the two tracts that must be separated differ in their source and
  // the kernel already knows both ends. The consequence is that two projections
  // sharing a src/dst pair share this value; nothing in the shipped genome does.
  //
  // MEASURED 2026-08-16. It does what it was built to do and the conditioning
  // still does not happen. With the CS tract at d=0.03 / w=0.30 and `hebb` on
  // it alone, scored by `pairprobe` (teach object+word, probe the object alone)
  // against `g3probe` at the same rate as the unpaired control:
  //
  //   hebb    cal    duty   PAIRED   unpaired  shuffled  echo
  //   0.0     PASS   0.69   0.538    0.541     0.485     0.700
  //   0.01    PASS   0.84   0.575    0.577     0.485     0.650
  //   0.05    PASS   0.81   0.541    0.558     0.470     0.775
  //   0.15    PASS   0.79   0.561    0.549     0.468     0.650
  //
  // PAIRED never separates from unpaired: -0.003, -0.002, -0.017, +0.012.
  //
  // The mechanism itself is a success and worth keeping. DNA v19's global
  // Hebbian term droned the creature at 0.002 with no viable window at all;
  // confined to one sparse tract it is stable at **0.15**, fifty times that
  // rate, still calibrated and still babbling. Per-pathway confinement solves
  // the stability problem exactly as intended. What it does not do is make a
  // paired CS come to evoke the response.
  //
  // --- and the one rule that did NOT read this trace: also refuted -----------
  // Built and removed 2026-08-20 as `covar`, a per-pathway **rate covariance**
  // applied once per plasticity interval and multiplying no eligibility at all:
  //
  //     dw_ij = covar * (r_i - mean_r(src)) * (r_j - mean_r(dst))
  //
  // The motivation was the sharpest available. *Every* learning write in this
  // creature, `hebb` above included, multiplies a quantity assembled from spike
  // timing inside +-20 ms windows — while central codes the object as a rate
  // difference over hundreds of ms. Every rule tried had been a timing rule
  // asked to read a rate code. It also predicted the one result nothing else
  // explains: the decile test, where a synapse off central's most
  // object-discriminative neuron carries no more conditional eligibility than
  // one off its least, which is inexplicable for a rule that reads rates.
  //
  // It is not inert and it is not unstable. `babble` PASSes across 1e-7..1e-1,
  // six orders of magnitude, and `dwprobe` shows it writing hard — mean |dw|
  // per synapse 2.99e-02 -> 1.64e-01. What it writes is the problem:
  //
  //   covar   mean|dw|    corr(A,A')  corr(A,B)   noise  obj-indep  obj-spec
  //   0       2.99e-02    0.349       0.322       65%    32%        2.7%
  //   1e-4    1.64e-01    0.630       0.616       37%    62%        1.4%
  //   1e-2    1.82e-01    0.349       0.308       65%    31%        4.1%
  //   1e-1    1.89e-01    0.246       0.275       75%    28%        -2.9%
  //
  // Large, reproducible and **object-independent**, with the object-specific
  // share bouncing around zero. Then the milestone test, both CS tracts on,
  // three seed families, each against its own covar = 0 control and read
  // against the measured 0.115 noise floor of pairprobe-minus-g3probe:
  // **-0.009, -0.011, +0.050.** Null, and every arm readable.
  //
  // **The diagnosis, and it is why this file stops here.** Centring on the
  // population mean removes the *population's* offset and not each neuron's
  // own: `r_i - mean_r(module)` is dominated by the fact that some cells simply
  // fire faster than their neighbours, which is a static property of the
  // wiring. The product of two static offsets is a fixed pattern — reproducible
  // and object-blind, which is exactly what dwprobe measured. A true covariance
  // would centre each neuron on *its own* running mean, which needs a second
  // per-neuron array and a snapshot format bump.
  //
  // That refinement is named and not built, deliberately. This was the seventh
  // mechanism to hit the same wall — a small differential riding on a large
  // common component — and the point at which the search was stopped rather
  // than the point at which it ran out of ideas.
  float hebb;
  // DNA v25. Does this tract terminate on the target's apical tuft rather than
  // near its soma? See DnaModule::apical_threshold for what the compartment
  // does. Per pathway because that is what the anatomy is: feedback from a
  // higher area arrives in layer 1 on the tuft, feedforward from a lower one
  // arrives in layer 4 near the soma, and the same two cells are involved
  // either way. Nothing about a synapse's source or its weight says which; only
  // the tract does.
  //
  // Carried as a (source, target) module pair inside the kernel for the same
  // reason `hebb` is, with the same consequence: two projections sharing a
  // src/dst pair share this flag.
  uint32_t apical;
  // DNA v28. Synaptic exuberance: this tract is *born* at `density x
  // exuberance` and pruned back by experience. 1.0 is the pre-v28 genome.
  //
  // The developmental arc every mammal runs and this creature has never had.
  // A human cortex overproduces synapses through the first years and then
  // removes roughly half, and the half that survives is the half that carried
  // traffic. This creature does the opposite: it is born at its adult density
  // and M4 *grows* into a plateau.
  //
  // Motivated by a named open candidate rather than by the developmental
  // biology. `projprobe` measured why the object dies crossing a sparse tract —
  // a random projection pools, and pooling buries a fine distributed code under
  // an object-independent common mode — and listed "make the tract structured
  // rather than random, so each target samples a feature-defined group instead
  // of a uniform random subset" as the second thing to try. Activity-dependent
  // pruning from an exuberant start is how biology builds exactly that, and it
  // is the version that needs no hand-designed hierarchy: three of those have
  // been built here and all three attenuated the code.
  //
  // The pruning rule already exists and needs no changes — sleep removes a
  // synapse that is weak AND idle (DnaConsolidate::prune_weight and
  // prune_traffic). Exuberance only supplies the surplus for it to select from.
  //
  // Costs fan-out at birth: a tract at exuberance 3 needs three times the
  // out-degree headroom, so `max_out_degree` on the source module has to be
  // raised with it or the surplus is dropped rather than pruned, which is the
  // opposite of the experiment. Raising that cap is wiring-neutral; raising
  // n_max is not.
  float exuberance;
  // DNA v30. The companion that makes exuberance mean something: every synapse
  // of this tract is born at `weight` x this. 1.0 is the pre-v30 creature.
  //
  // v28 shipped `exuberance` alone and it was **inert by arithmetic** — tripling
  // the born density changed the number of synapses pruned from 58 to 52.
  // Pruning takes a synapse that is weak AND idle, `prune_weight` is 0.004, and
  // the tract is born at 0.12 +/- 30%. Nothing born could ever become weak
  // enough to qualify, so every synapse was equally established from birth,
  // selection had no gradient, and exuberance was a permanent density increase —
  // worse than neutral, since projprobe measures a random tract's capacity
  // *falling* with density.
  //
  // Development does not overproduce adult-strength contacts. It overproduces
  // *weak* ones and keeps the ones traffic strengthens, and that is the whole
  // difference between a surplus that can be selected from and a surplus that
  // cannot.
  //
  // Two arithmetic facts make this cheap, both checked before it was built:
  //
  //   - Set `exuberance * birth_weight = 1` and the module's total input drive
  //     at birth is unchanged, so the arm needs no recalibration. At E=3,
  //     B=1/3 a synapse is born at 0.04 against a 0.004 floor: a 90% reduction
  //     for R-STDP to achieve rather than 97%, and the same absolute distance
  //     ten times smaller.
  //   - Sleep's downscale floor does not fight it. `w_in_struct_` is captured
  //     as the *actual* sum of birth weights, not the genome's nominal
  //     `weight`, so a weak-born tract gets a proportionally lower floor — and
  //     the floor is on the per-neuron sum while downscaling multiplies all of
  //     a neuron's inputs equally, so it can never single a synapse out anyway.
  //     Differential weakening comes only from R-STDP's signed write.
  //
  // MEASURED AND REFUTED, 2026-08-17, and the reason is the useful part. Four
  // arms on `vision->central`, 1.6M ticks so sleep consolidates seven times,
  // `max_out_degree` raised on both ends so nothing is dropped:
  //
  //   exuberance  birth_weight  born at  synapses pruned  G4
  //   1.0         1.0           0.12     58               PASS
  //   3.0         1.0           0.12     52               PASS
  //   3.0         0.333         0.04     40               PASS
  //   3.0         0.100         0.012    47               PASS
  //
  // No trend. Born at a tenth of adult strength — three times *below* the
  // downscale floor's reach and only 3x above the prune floor — the surplus is
  // still not selected against. The counts are brain-wide, which is an
  // instrument limit worth fixing, but it is an *upper bound* on the tract and
  // the bound already settles it: at most 58 of ~18,400 exuberant synapses,
  // 0.3%, in a creature that lived seven sleep cycles.
  //
  // So v28's diagnosis was right that born-strong blocks selection, and wrong
  // that it was the only thing blocking it. The binding constraint is the other
  // half of the rule: pruning takes a synapse that is weak AND **idle**, and in
  // an exuberant tract every synapse carries traffic because the source fires.
  // An absolute traffic floor cannot express what development actually does,
  // which is **competition** — a synapse is removed because its neighbours on
  // the same target won, not because it fell below a fixed bar.
  //
  // The requirement for a third attempt is therefore not another genome field:
  // `consolidate()` would have to rank a target neuron's afferents against each
  // other and prune the losers. Both fields stay, because that change would
  // make them live; they are inert-but-revivable rather than refuted outright.
  float birth_weight;

  // DNA v36. Dynamic synapses (Tsodyks & Markram), the mechanism Webb's cricket
  // model puts song recognition in. 0 is off and is bit-identical to the
  // pre-v36 creature — no state is allocated, no table is built, and the
  // delivery loop keeps its old cost behind one branch.
  //
  // `stp_use` is U, the fraction of a synapse's available resources released by
  // one presynaptic spike. It is both the depth of the effect and its switch:
  // at 0 the synapse is the constant-weight one it has always been, and at 1 a
  // single spike empties it.
  //
  // Per spike, with `gap` the interval since this synapse last transmitted:
  //
  //   u <- U + u_prev (1 - U) exp(-gap / stp_facil_ms)     utilisation
  //   R <- 1 + (R_prev (1 - u_prev) - 1) exp(-gap / stp_recover_ms)  resources
  //   delivered <- weight * u * R / U
  //
  // Both stay inside [0, 1] by construction rather than by clamping, which is
  // worth stating because a clamp would hide a genome that had gone unstable.
  //
  // The two time constants are what make one synapse a low-pass and another a
  // high-pass, and that is the whole mechanism:
  //
  //   depressing   large U, long stp_recover_ms, stp_facil_ms 0. Passes the
  //                first spike of a burst and little of the rest. Webb's BN1,
  //                and the per-edge common-mode remover described above.
  //   facilitating small U, short stp_recover_ms, long stp_facil_ms. Passes
  //                almost nothing at rest and builds under a fast train.
  //                Webb's BN2, which is what turns "a burst started" into
  //                "bursts are arriving at the conspecific rate".
  //
  // Carried as a (source, target) module pair inside the kernel for the same
  // reason `hebb` and `apical` are, and with the same consequence: two
  // projections sharing a src/dst pair share these three numbers. Webb's pair
  // needs two different *targets* rather than two tracts onto one, which is
  // what the anatomy is anyway.
  float stp_use;          // U: released per spike. 0 = the mechanism is off
  float stp_recover_ms;   // tau_rec: how fast resources come back
  float stp_facil_ms;     // tau_facil: how long utilisation stays raised. 0 = none

  // DNA v37. The rate at which this pathway learns from the POSTSYNAPTIC
  // neuron's burst signal, rather than from the global reward scalar. 0 is off
  // and bit-identical to the pre-v37 tract.
  //
  //   dw = burst_learn * eta_scale * credit * (burst_rate_post - burst_base_post)
  //
  // Signed by construction: a target bursting above its own running baseline
  // potentiates whatever fired into it, one bursting below depresses. The
  // baseline is what makes it a *deviation* rather than a rate, and without it
  // the term could only ever potentiate — the same argument as v16's
  // eligibility baseline, one level up.
  //
  // Per pathway rather than global for the reason v23's `hebb` is, and with
  // the same measured motivation: v19's global Hebbian term potentiated every
  // tract at once, including the dense arcuate, and the creature droned.
  //
  // Carried as a (source, target) module pair inside the kernel, so two
  // projections sharing a pair share this rate.
  float burst_learn;

  // --- kGabor only -----------------------------------------------------------
  // A simple cell in the Hubel–Wiesel sense: an oriented envelope over the
  // retina, with the ON channel driving its positive lobe and the OFF channel
  // its negative one.
  //
  // Sigma and lambda are in *cell pitches* at the receptive field's own
  // eccentricity, the same unit DnaVision's centre and surround already use.
  // Fixed retinal units would not work: the fovea is sampled eight times finer
  // than the outer ring, so one field size is either blind in the periphery —
  // three sigma falls between two cells and the neuron has no afferents at all
  // — or a blur in the middle. Quoting them in pitches makes every simple cell
  // the same shape in the sampling lattice it actually sits in, which is what
  // an eccentricity-invariant field means.
  float rf_sigma;               // envelope width across the preferred orientation
  float rf_lambda;              // wavelength: one full ON-OFF-ON cycle
  float rf_aspect;              // elongation *along* the orientation (gamma < 1)
  // Cortical magnification. The target module's x and y are uniform over its
  // volume, but the retina is not uniform: 64 of the default body plan's 88
  // ganglion cells are inside the fovea, which is a sixteenth of the field.
  // Mapping position straight through would spend 94% of the visual cortex on
  // the coarse periphery and leave the fovea — the only place a held-up toy
  // ever is — with thirty neurons.
  //
  // s -> sign(s)*|s|^k about the centre of the field, so k = 1 is no
  // magnification and larger k pulls the map inward. This is the one place the
  // model is unapologetically a caricature of the real thing: cortex warps
  // roughly logarithmically, and a power law is the same shape with one
  // heritable number instead of three.
  float rf_magnification;
  // Minimum |lobe| a cell must sit in, as a fraction of the peak, before it is
  // wired at all. This is what keeps the field a field: without it every
  // retinal cell connects to every V1 neuron with a vanishing weight, and the
  // out-degree caps eat the map before the tick loop ever sees it.
  float rf_floor;

  // --- kCurvature only -------------------------------------------------------
  // The preferred radius of curvature, in normalised retinal units, spread over
  // the target's z axis exactly as orientation is spread over V1's. A cell at
  // z = 0 prefers the tightest curve its body plan can represent and one at
  // z = 1 the broadest; between them the module tiles the range of sizes a toy
  // held up to the creature can subtend.
  //
  // rf_sigma is reused here as the *radial* tolerance — how far off its
  // preferred circle a contributing edge may sit — since that is already what
  // it means, a distance in cell pitches. rf_lambda and rf_aspect are not read
  // by this kind, and rf_floor and rf_magnification mean what they do above.
  float rf_radius_min;
  float rf_radius_max;
  // How closely an edge's orientation must match the tangent of the circle at
  // its position, in radians. Wide, and every edge in the neighbourhood counts
  // and the cell is a contrast meter again; narrow, and the discrete retina
  // cannot supply enough matching edges to fire it at all.
  float rf_tangent_sigma;

  // ---- DNA v43: kTopographic ----------------------------------------------
  // Read only when `kind` is kTopographic; all zero is the pre-v43 genome and
  // wires nothing, so rule 1 holds by construction.
  //
  // WHY THIS KIND EXISTS. `VocalDecoder` reads each motor parameter as the
  // centroid of firing rate WITHIN one 14-neuron group: F1 is the centre of
  // mass of vocal[28..42]. Moving F1 therefore means differentially activating
  // positions inside a single slice. A kRandom projection touches every group
  // and every position with equal probability, so its centroid sits at 0.5 no
  // matter how loud it is — which is exactly the measured HVC result, that more
  // weight makes the creature drone before it makes a trajectory, and the same
  // reason genome_add_relay.py records for central->vocal.
  //
  // The source has to have somewhere to point FROM, and until DNA v42's chain
  // was measured per-repeat nothing here did: `central` now carries a wave
  // whose centre of activity sweeps 14 -> 265 of 400 neurons, reproducibly
  // within a repeat (travel r +0.583 against a +0.035 null). Mapped onto one
  // group, that is 471 Hz of F1 against the 20 Hz the larynx delivers today.
  //
  // Note this kind does NOT rest on the old argument that killed topography —
  // "a map delivers no more than the source's centroid carries" — which was
  // measured false: auditory's own centroid reads 0.520 and produces 0.840 at
  // vocal, because a map preserves a pattern and the source centroid is a
  // lossier projection of it.
  //
  // Positions are fractions of each module's live neuron count, so a genome
  // does not have to know how big a module is. The destination range is how a
  // projection targets ONE motor group: 2/9..3/9 is F1, 3/9..4/9 is F2.
  float topo_src_lo, topo_src_hi;
  // dst_lo > dst_hi REVERSES the map. That is not a flourish: [i] -> [a] moves
  // F1 up while F2 comes down, so a forward map into group 2 and a reversed one
  // into group 3 turn one travelling wave into a diphthong rather than into two
  // formants sliding the same way, which is a single articulatory dimension and
  // not a vowel trajectory.
  float topo_dst_lo, topo_dst_hi;
  // Spread of one source neuron's footprint, as a fraction of the DESTINATION
  // range. Too tight and 400 sources cannot cover 14 targets without holes; too
  // wide and every source reaches every target, which is kRandom with extra
  // steps and returns the centroid to 0.5.
  float topo_sigma;
};

struct DnaHeader {
  uint32_t magic;
  uint32_t version;
  uint64_t seed;
  uint32_t module_count;
  uint32_t projection_count;
  DnaSim sim;
  DnaStdp stdp;
  DnaHomeo homeo;
  DnaGrowth growth;
  DnaConsolidate consolidate;
  DnaDrives drives;
  DnaAudio audio;
  DnaVision vision;
  DnaTouch touch;
  DnaVocal vocal;
  DnaCuriosity curiosity;
  DnaExploration exploration;
  DnaNormalisation normalisation;
  DnaNeuromod neuromod;
  DnaInterneuron interneuron;
};

// The retina's shape, derived from the genome by one formula that the host
// sampler, the core encoder, and the genome validator all call. Three
// independent copies of this arithmetic would be three chances to disagree
// about how many numbers a frame contains, and the symptom would be a brain
// quietly reading the wrong cells.
//
// Ring 0 is the fovea. Each further ring doubles the window it covers and is
// sampled by the same small grid, so acuity halves with every step outward;
// the middle of each ring is dropped because the ring inside it already
// covers that ground at higher resolution.
uint32_t vision_rings(const DnaVision& v);
uint32_t vision_cells(const DnaVision& v);
inline uint32_t vision_features(const DnaVision& v) {
  // DNA v46: a shape bank replaces the retinotopic one. Zero keeps v45 exactly.
  return v.radial_bins ? v.radial_bins : vision_cells(v) * 2;
}

// Where a ganglion cell sits and how wide its field is, in normalised [0,1]
// frame coordinates. The host sampler used to own this arithmetic and the core
// had no opinion about it, which was fine for as long as nothing in the core
// needed to know *where* a retinal cell was looking. A receptive field does,
// so the layout moved here and the host now reads it back rather than
// recomputing it — the alternative is two descriptions of the same retina that
// are free to drift apart, and the symptom of that is a visual cortex wired to
// a picture of the world that nothing is sending it.
struct VisionCell {
  float u, v;      // centre, normalised to the frame
  float pitch;     // cell spacing at this eccentricity, likewise
};
VisionCell vision_cell(const DnaVision& v, uint32_t cell);

// A module's neurons split into `groups` contiguous, near-equal slices. This is
// the channel map every transducer uses — mel channel c, or retinal feature f,
// is whichever neurons currently fall in the c-th slice — and now also what
// lets a structured projection ask which retinal cell a source neuron carries.
//
// The two must stay exact inverses of each other: slice_of() is the unique g
// with slice_begin(g) <= index < slice_begin(g+1). A rounding disagreement here
// is a brain wired to the neighbouring cell, which is a difference no test
// looks at directly.
inline uint32_t slice_begin(uint32_t count, uint32_t groups, uint32_t g) {
  return uint32_t(uint64_t(count) * g / groups);
}
inline uint32_t slice_of(uint32_t count, uint32_t groups, uint32_t index) {
  if (count == 0 || groups == 0) return 0;
  // ceil((index+1) * groups / count) - 1
  const uint64_t n = (uint64_t(index) + 1) * groups;
  const uint32_t g = uint32_t((n + count - 1) / count) - 1;
  return g < groups ? g : groups - 1;
}

enum class DnaStatus {
  kOk = 0,
  kTooSmall,
  kBadMagic,
  kBadVersion,
  kBadCounts,
  kSizeMismatch,
  kBadModule,
  kBadProjection,
  kBadRole,
  kBadAudio,
  kBadVision,
  kBadPlasticity,
  kBadGrowth,
};

const char* dna_status_string(DnaStatus status);

// A non-owning view over a validated blob.
class Dna {
 public:
  DnaStatus load(const void* blob, size_t size);

  const DnaHeader& header() const { return *header_; }
  uint32_t module_count() const { return header_->module_count; }
  uint32_t projection_count() const { return header_->projection_count; }
  const DnaModule& module(uint32_t i) const { return modules_[i]; }
  const DnaProjection& projection(uint32_t i) const { return projections_[i]; }

  // Index of the module carrying a role, or -1. Roles are unique: the loader
  // rejects a genome with two auditory modules rather than picking one.
  int32_t module_with_role(ModuleRole role) const;

  // Total neurons at birth, and the ceiling the arena must be sized for.
  uint32_t total_neurons_at_birth() const;
  uint32_t total_neurons_max() const;

  bool valid() const { return header_ != nullptr; }

 private:
  const DnaHeader* header_ = nullptr;
  const DnaModule* modules_ = nullptr;
  const DnaProjection* projections_ = nullptr;
};

}  // namespace aibaby

#endif  // AIBABY_DNA_H
