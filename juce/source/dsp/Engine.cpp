#include "Engine.h"
#include "LfoShape.h"
#include <algorithm>
#include <cmath>
#include <functional>

namespace fable {

static constexpr double PI = 3.14159265358979323846;
static constexpr double LN2 = 0.6931471805599453;
static const double DC_R = 0.9998; // DC-blocker pole at the 48 kHz reference (Finding 9: prepare() maps it to sr)

static constexpr size_t slot(int index) noexcept { return (size_t)index; }
template <typename T>
static bool exactlyEqual(T a, T b) noexcept { return std::equal_to<T>{}(a, b); }
template <typename T>
static bool exactlyZero(T value) noexcept { return std::fpclassify(value) == FP_ZERO; }

// Defensive denormal & non-finite flush for recursive DSP state (SVF, formant,
// comb, DC blocker, pink noise). Delegates to fable::flushDenormal from DriveOs.h.
static inline double flushState(double x) noexcept {
    return std::isfinite(x) ? flushDenormal(x) : 0.0;
}

// Precomputed 2048-point sine table (+1 guard sample) for the sine sub-oscillator:
// linear interpolation gives -119 dB THD while avoiding per-sample std::sin().
static constexpr int kSubSineSize = 2048;
static const double* subSineTable() noexcept {
    static const std::array<double, kSubSineSize + 1> tbl = [] {
        std::array<double, kSubSineSize + 1> a{};
        for (int i = 0; i < kSubSineSize; ++i)
            a[(size_t)i] = std::sin(2.0 * PI * (double)i / (double)kSubSineSize);
        a[kSubSineSize] = 0.0;
        return a;
    }();
    return tbl.data();
}
static inline double subSineRead(const double* tbl, double ph) noexcept {
    const double p = ph * (double)kSubSineSize;
    const int i0 = (int)p;
    const int idx = i0 & (kSubSineSize - 1);
    const double frac = p - (double)i0;
    return tbl[idx] + frac * (tbl[idx + 1] - tbl[idx]);
}

// Finding 6: chunk-invariant smoothers. Legacy applied a fixed coef per render
// chunk (0.35 wavetable pos, 0.5 cutoff, per 128 samples at 48 kHz), so the
// smoothing time varied with sample rate and transport-split chunk sizes.
// tau = T/(48000*ln(1/(1-c))) reproduces the legacy response exactly at the
// reference cadence; coef = 1-exp(-n/(tau*sr)) makes it rate/split-invariant.
static const double POS_TAU = 128.0 / (48000.0 * 0.4307829160924542); // 0.35 per 128
static const double CUT_TAU = 128.0 / (48000.0 * LN2);                // 0.5 per 128
static inline double smoothCoef(int n, double tauSr) { return 1 - std::exp(-(double)n / tauSr); }

// Oscillator phase normally advances by less than one table length per sample,
// but defensive wrapping keeps a malformed/modulated parameter snapshot from
// turning the table index into an out-of-bounds read on the audio thread.
static inline double wrapOscPhase(double phase, int size) {
    if (!std::isfinite(phase)) return 0.0;
    if (phase < 0.0 || phase >= size) {
        phase = std::fmod(phase, (double)size);
        if (phase < 0.0) phase += size;
    }
    return phase;
}

// Finding 10: 4-point cubic Hermite (Catmull-Rom) table read. Indices are
// pre-wrapped by the caller (branchless & mask), off selects the frame/mip.
static inline double rdH(const float* d, int off, int im1, int i0, int i1, int i2, double f) {
    const double ym1 = d[off + im1], y0 = d[off + i0], y1 = d[off + i1], y2 = d[off + i2];
    const double c1 = 0.5 * (y1 - ym1);
    const double c2 = ym1 - 2.5 * y0 + 2.0 * y1 - 0.5 * y2;
    const double c3 = 0.5 * (y2 - ym1) + 1.5 * (y0 - y1);
    return ((c3 * f + c2) * f + c1) * f + y0;
}

// Vowel formants (A-E-I-O-U) for the VOWEL filter morph.
static const double VOWELS[5][3] = {
    {730, 1090, 2440}, {530, 1840, 2480}, {390, 1990, 2550}, {570, 840, 2410}, {440, 1020, 2240}};
static const double F_AMPS[3] = {1, 0.55, 0.32};

// Numerically stable ln(cosh(z)) — antiderivative of tanh, used by the ADAA saturator.
static inline double lcosh(double z) {
    double a = std::abs(z);
    return a + std::log1p(std::exp(-2 * a)) - LN2;
}

// The drive input is clamped to kDriveOsInputLimit (DriveOs.h) to keep ADAA
// arithmetic finite for malformed automation or an unstable upstream graph.
static constexpr double ADAA_FADE_WIDTH = 0.1;

// Voice-steal fade length to -80 dB (finding J6). 4 ms: shorter fades leave a
// step on low, dense material (pads, sines) that a 1 ms attack does not; the
// added latency of the stolen note is about this long.
static constexpr double STEAL_FADE_SEC = 0.004;
// Declick slew on the amp env (s). Rounds the corners of a fast attack,
// release or steal fade without audibly softening the transient.
static constexpr double AMP_SLEW_SEC = 0.0003;
// Velocity gain slew (s). A mono retrigger with a new velocity steps the
// gain of a sounding voice; 4 ms removes that click. A note from silence
// (or after a steal fade) starts at its own gain.
static constexpr double VEL_SLEW_SEC = 0.004;

// ---------------- Env ----------------
void Env::set(double a, double d, double sus, double r, double sr) noexcept {
    s = sus;
    // sr is part of the key: hosts can re-prepare at a new sample rate, and the
    // coefficients below bake it in (the web worklet's sr is immutable).
    if (!exactlyEqual(a, a_) || !exactlyEqual(d, d_)
        || !exactlyEqual(r, r_) || !exactlyEqual(sr, sr_)) {
        a_ = a; d_ = d; r_ = r; sr_ = sr;
        ca = 1 - std::exp(-1 / (std::max(0.0008, a) * sr));
        // Finding J6: steal fade as a time constant, not a fixed per-sample
        // step. STEAL_FADE_SEC to -80 dB (ln(1e-4) = -9.2103) at any rate.
        cs = 1 - std::exp(-9.210340371976184 / (STEAL_FADE_SEC * sr));
        cd = 1 - std::exp(-1 / (std::max(0.002, d / 4.5) * sr));
        cr = 1 - std::exp(-1 / (std::max(0.002, r / 4.5) * sr));
    }
}
// CURVE segment shapes (worklet envCurveExp/envRise/envFall): c = 0.5 is
// linear (p == 1.0 fast path skips std::pow per sample) and the exponent
// doubles every 12 % away from it.
static inline double envCurveExp(double c) noexcept {
    return exactlyEqual(c, 0.5) ? 1.0 : std::pow(2.0, std::abs(c - 0.5) * 100.0 / 12.0);
}
static inline double envRise(double x, double c, double p) noexcept {
    if (exactlyEqual(p, 1.0)) return x;
    return c <= 0.5 ? std::pow(x, p) : 1.0 - std::pow(1.0 - x, p);
}
static inline double envFall(double x, double c, double p) noexcept {
    if (exactlyEqual(p, 1.0)) return 1.0 - x;
    return c >= 0.5 ? std::pow(1.0 - x, p) : 1.0 - std::pow(x, p);
}

void Env::setModel(int model, double a, double d, double r, double hold, double ac, double dc, double rc, double sr) noexcept {
    model_ = model;
    if (!model_) return;
    ia = 1 / std::max(1.0, a * sr); id = 1 / std::max(1.0, d * sr);
    ir = 1 / std::max(1.0, r * sr); hold_ = hold; ih = 1 / std::max(1.0, hold * sr);
    if (!exactlyEqual(ac, ac_)) { ac_ = ac; pa = envCurveExp(ac); }
    if (!exactlyEqual(dc, dc_)) { dc_ = dc; pd = envCurveExp(dc); }
    if (!exactlyEqual(rc, rc_)) { rc_ = rc; pr = envCurveExp(rc); }
}
// CURVE states: 1 attack, 6 hold, 2 decay, 3 sustain, 4 release, 5 steal fade.
double Env::processCurve() noexcept {
    switch (state) {
        case 1:
            x += iaSoft > 0 ? iaSoft : ia;
            if (x >= 1) { level = 1; x = 0; iaSoft = 0; state = hold_ > 0 ? 6 : 2; }
            else level = from + (1 - from) * envRise(x, ac_, pa);
            break;
        case 6:
            x += ih; level = 1;
            if (x >= 1) { x = 0; state = 2; }
            break;
        case 2:
            x += id;
            if (x >= 1) { level = s; state = 3; }
            else level = s + (1 - s) * envFall(x, dc_, pd);
            break;
        case 3: level = s; break;
        case 4:
            x += ir;
            if (x >= 1) { level = 0; state = 0; }
            else level = from * envFall(x, rc_, pr);
            break;
        case 5:
            level -= level * cs;
            if (level < 1e-4) { level = 0; state = 0; }
            break;
    }
    return level;
}
double Env::process() noexcept {
    if (model_) return processCurve();
    switch (state) {
        case 1:
            level += (1.45 - level) * (caSoft > 0 ? caSoft : ca);
            if (level >= 1) { level = 1; caSoft = 0; state = 2; }
            break;
        case 2:
            level += (s - level) * cd;
            if (level - s < 0.0005) state = 3;
            break;
        case 3: level = s; break;
        case 4:
            level -= level * cr;
            if (level < 1e-4) { level = 0; state = 0; }
            break;
        case 5:
            // steal fade: STEAL_FADE_SEC to silence, then the voice is free
            // for its pending note (sample-rate invariant, finding J6)
            level -= level * cs;
            if (level < 1e-4) { level = 0; state = 0; }
            break;
    }
    return level;
}

// ---------------- Lfo ----------------
double Lfo::valueOff(int shape, double off, const float* shapeBlock) const noexcept {
    double p = phase + off;
    p -= std::floor(p);
    switch (shape) {
        case 0: return std::sin(2 * PI * p);
        case 1: return 1 - 4 * std::abs(p - 0.5);
        case 2: return 1 - 2 * p;
        case 3: return p < 0.5 ? 1 : -1;
        case LFO_CUSTOM:
            return lfoShapeValue(shapeBlock + LFOX_POINTS,
                                 std::max(0, std::min(LFO_MAX_POINTS, (int)shapeBlock[LFOX_COUNT])), p);
        default: return hold;
    }
}
// A one-shot LFO stops just before the end of its cycle and holds that value.
static constexpr double LFO_ONESHOT_END = 1 - 1e-9;
void Lfo::advance(double rate, int n, double sr, bool oneshot) noexcept {
    elapsed += n;
    // NaN guard (mirrors the web LFO): a non-finite rate must not latch a sticky
    // NaN phase that would never recover.
    double d = (rate * n) / sr;
    if (oneshot) { if (std::isfinite(d)) phase = std::min(LFO_ONESHOT_END, phase + d); return; }
    if (std::isfinite(d)) phase += d;
    if (phase >= 1) { phase -= std::floor(phase); hold = rng->next() * 2 - 1; }
}

// ---------------- FilterCore / FilterState ----------------
void FilterCore::reset() noexcept {
    for (auto& x : svf) x = 0;
    for (auto& x : fmt) x = 0;
    combW = 0;
    cutSm = 0; cutLogSm = -1.0;
    osL.reset(); osR.reset();
    driveMix = driveMixTarget = 0;
    cutPrev = -1; k1Prev = -1.0; k2Prev = -1.0;
    combLenPrev = -1;
    for (auto& f : fmtFreqPrev) f = -1.0;
    fmtKPrev = -1.0;
}
void FilterState::prepare(int combCapacity) {
    int cap = COMB_MIN_CAPACITY;
    const int need = std::max(COMB_MIN_CAPACITY, combCapacity);
    while (cap < need) cap <<= 1;
    combL.assign((size_t)cap, 0.0f);
    combR.assign((size_t)cap, 0.0f);
    combMask = (uint32_t)(cap - 1);
    reset();
}
void FilterState::reset() noexcept {
    c.reset(); old.reset();
    std::fill(combL.begin(), combL.end(), 0.0f);
    std::fill(combR.begin(), combR.end(), 0.0f);
}

// ---------------- Voice ----------------
void Voice::noteOn(int n, double v, double startPitch, long a, Rng& rng, Rng& modRng, bool randA, bool randB) noexcept {
    note = n; vel = v; gate = true; sustained = false; age = a; pitch = startPitch;
    velGain = 0.25 + 0.75 * v * v; velSm = -1;
    ampEnv.trigger(); modEnv.trigger(); modEnv2.trigger();
    lfo1.rng = &rng; lfo2.rng = &rng;
    lfo1.reset(); lfo2.reset();
    lfo3.rng = &modRng; lfo4.rng = &modRng;
    lfo3.reset(); lfo4.reset();
    rand = modRng.next();
    // Start phase is in SAMPLES (0..SIZE): scale the random draw to a full
    // cycle so unison voices (and osc A vs B) decorrelate at note start.
    for (int i = 0; i < MAXUNI; i++) {
        oA.phases[i] = randA ? rng.next() * SIZE : 0.0;
        oB.phases[i] = randB ? rng.next() * SIZE : 0.0;
    }
    oA.mph = oB.mph = 0; oA.pCinc = oB.pCinc = -1;
    oA.pModOff0 = oB.pModOff0 = -1;
    oA.warpSel = oB.warpSel = -1;
    oA.posSm = -1; oB.posSm = -1;
    oA.havePrev = false; oB.havePrev = false;
    oA.tableOwner.reset(); oB.tableOwner.reset();
    oldA.tableOwner.reset(); oldB.tableOwner.reset();
    oA.data = oB.data = oldA.data = oldB.data = nullptr;
    subPhase = 0; subIncPrev = -1; subOnSm = -1.0; noiseOnSm = -1.0; ampFacPrev = -1;
    f1.reset(); f2.reset();
    dcxL = dcxR = dcyL = dcyR = 0;
    // A fresh note has nothing to crossfade from (finding J2).
    fHave = false; fXfRemain = 0; aXfRemain = 0; bXfRemain = 0; subXfRemain = 0;
    subShapePrev = -1; subShapeOld = -1;
    oA.tableIdx = -1; oB.tableIdx = -1; oA.wasOn = false; oB.wasOn = false;
}

// ---------------- Engine ----------------
// prepare() contract (Finding 11): establishes a clean state for the new
// sample rate — every active voice is killed and all recursive per-voice state
// (filters, DC blockers, pink noise, smoothers, ramps) is cleared, and the
// fixed 48 kHz-reference per-sample coefficients are remapped to sr (Finding 9).
static const std::array<uint8_t, NUM_PARAMS>& paramRampKind();

void Engine::prepare(double sampleRate) {
    clearAutomation();
    subSquareTable();   // build the sub-square table off the audio thread
    subSineTable();     // build the sub-sine table off the audio thread
    (void)paramRampKind(); // pre-warm static ramp table off audio thread (RTSan)
    autoPlayer_.prepare();
    if (!sequenceAuto_) sequenceAuto_=std::make_unique<AutoBank>();
    sequenceAutoRunning_=false;
    sr_ = std::max(1.0, sampleRate);
    // A comb at the documented 20 Hz minimum needs sr / 20 samples plus 4-point
    // Hermite headroom; round up to a power of two so reads wrap via bitmask.
    int cap = COMB_MIN_CAPACITY;
    const int minNeeded = (int)std::ceil(sr_ / 20.0) + 4;
    while (cap < minNeeded) cap <<= 1;
    combCapacity_ = cap;
    // Same analog pole at any rate: p' = p^(48k/sr); one-pole input gains are
    // rescaled to keep the low-frequency gain, and pinkOutScale_ compensates the
    // 1/sr white-noise PSD scaling so the in-band pink spectrum and RMS match
    // the 48 kHz reference (b[5]'s pole is negative — its DC gain is g/(1+p)).
    const double r = 48000.0 / sr_;
    dcR_ = std::pow(DC_R, r);
    slewK_ = 1.0 - std::exp(-1.0 / (AMP_SLEW_SEC * sr_));
    velK_ = 1.0 - std::exp(-1.0 / (VEL_SLEW_SEC * sr_));
    onRampStep_ = 1.0 / std::max(1.0, 0.003 * sr_);
    static const double PP[6] = {0.99886, 0.99332, 0.969, 0.8665, 0.55, 0.7616};
    static const double PG[6] = {0.0555179, 0.0750759, 0.153852, 0.3104856, 0.5329522, 0.016898};
    for (int i = 0; i < 6; i++) {
        pinkP_[i] = std::pow(PP[i], r);
        pinkG_[i] = i == 5 ? PG[5] * (1 + pinkP_[5]) / (1 + PP[5])
                           : PG[i] * (1 - pinkP_[i]) / (1 - PP[i]);
    }
    pinkOutScale_ = 0.11 * std::sqrt(std::min(4.0, sr_ / 48000.0));
    // Re-seed RNGs deterministically so re-prepare produces identical renders.
    rng_.s = 0x9e3779b9u;
    modRng_.s = 0x85ebca6bu;
    for (auto& v : voices_) {
        v.kill();
        v.f1.prepare(combCapacity_); v.f2.prepare(combCapacity_);
        v.dcxL = v.dcxR = v.dcyL = v.dcyR = 0;
        for (auto& x : v.pb) x = 0;
        v.subPhase = 0; v.subIncPrev = -1; v.subOnSm = -1.0; v.noiseOnSm = -1.0; v.ampFacPrev = -1;
        v.oA.posSm = -1; v.oB.posSm = -1;
        v.oA.havePrev = false; v.oB.havePrev = false;
        v.oA.pModOff0 = v.oB.pModOff0 = -1;
        v.oA.tableOwner.reset(); v.oB.tableOwner.reset();
        v.oldA.tableOwner.reset(); v.oldB.tableOwner.reset();
        v.oA.data = v.oB.data = v.oldA.data = v.oldB.data = nullptr;
        v.lfo1.rng = &rng_; v.lfo2.rng = &rng_;
        v.lfo3.rng = &modRng_; v.lfo4.rng = &modRng_;
    }
    gLfo1_.rng = &rng_; gLfo2_.rng = &rng_;
    gLfo1_.reset(); gLfo2_.reset();
    gLfo3_.rng = &modRng_; gLfo4_.rng = &modRng_;
    gLfo3_.reset(); gLfo4_.reset();
    for (int i = 0; i < 4; i++) { lfoShapePrev_[i] = -1; lfoXfRemain_[i] = 0; lfoXfLen_[i] = 0; }
    sustain_ = false; heldN_ = 0; bend_ = 0; lastPitch_ = 60; clock_ = 0;
    seqOffCount_ = 0; seqOnCount_ = 0; seqLastNote_ = -1; stepEventCount_ = 0;
    // No automation ramp across a re-prepare. Which array is the source of
    // truth depends on the path in use: paramTargets() for a host-automated
    // plugin, params()/setParams() for a preset load or the offline harness.
    if (smoothParams_) p_ = ps_ = pt_;
    else               pt_ = ps_ = p_;
    rampTarget_ = pt_;
    rampLen_ = rampPos_ = 0;
    collectRetiredTables();         // message thread: reclaim anything pending
}

// Non-destructive reset: clear all sounding voices, filters, delay tails and
// re-seed RNGs deterministically without touching sample rate, allocations,
// loaded wavetables, parameters, or sequencer content.
void Engine::reset() noexcept {
    rng_.s = 0x9e3779b9u;
    modRng_.s = 0x85ebca6bu;
    for (auto& v : voices_) {
        v.kill();
        v.f1.reset(); v.f2.reset();
        v.dcxL = v.dcxR = v.dcyL = v.dcyR = 0;
        for (auto& x : v.pb) x = 0;
        v.subPhase = 0; v.subIncPrev = -1; v.subOnSm = -1.0; v.noiseOnSm = -1.0; v.ampFacPrev = -1;
        v.fHave = false; v.fXfRemain = 0; v.aXfRemain = 0; v.bXfRemain = 0; v.subXfRemain = 0;
        v.subShapePrev = -1; v.subShapeOld = -1;
        v.oA.posSm = -1; v.oB.posSm = -1;
        v.oA.havePrev = false; v.oB.havePrev = false;
        v.oA.pCinc = v.oB.pCinc = -1; v.oA.pModOff0 = v.oB.pModOff0 = -1;
        v.oA.tableIdx = -1; v.oB.tableIdx = -1; v.oA.wasOn = false; v.oB.wasOn = false;
        v.oA.warpSel = v.oB.warpSel = -1;
        v.oA.data = v.oB.data = v.oldA.data = v.oldB.data = nullptr;
        v.lfo1.rng = &rng_; v.lfo2.rng = &rng_;
        v.lfo3.rng = &modRng_; v.lfo4.rng = &modRng_;
    }
    gLfo1_.rng = &rng_; gLfo2_.rng = &rng_;
    gLfo1_.reset(); gLfo2_.reset();
    gLfo3_.rng = &modRng_; gLfo4_.rng = &modRng_;
    gLfo3_.reset(); gLfo4_.reset();
    for (int i = 0; i < 4; i++) { lfoShapePrev_[i] = -1; lfoXfRemain_[i] = 0; lfoXfLen_[i] = 0; }
    sustain_ = false; heldN_ = 0; bend_ = 0; lastPitch_ = 60; clock_ = 0;
    seqOffCount_ = 0; seqOnCount_ = 0; seqLastNote_ = -1; stepEventCount_ = 0;
    fxMod_.fill(0.0);
    for (double& g : gRate_) g = 1.0;
    vizCut[0] = vizCut[1] = -1; vizA = vizB = -1; vizActive = 0; vizModAny = false;
    std::fill(vizMod, vizMod + NUM_MOD_DESTS, 0.0);
    if (smoothParams_) p_ = ps_ = pt_;
    else               pt_ = ps_ = p_;
    rampTarget_ = pt_;
    rampLen_ = rampPos_ = 0;
}

double Engine::lfoHz(int base) const noexcept {
    if (!exactlyZero(p_[slot(base + LFO_SYNC)]))
        return (bpm_ / 60.0) * lfoDivFactor((int)p_[slot(base + LFO_SYNCRATE)]);
    return p_[slot(base + LFO_RATE)];
}

// Update a free-running global LFO once per block. When synced AND the host is
// playing, the phase is derived from the transport position so a synced cycle
// starts on the downbeat; subsequent rate edits preserve phase. When
// unsynced — or synced but stopped — it free-runs at its Hz so movement
// continues. (Retrig LFOs are per-voice / note-aligned and skip this.)
void Engine::updateGlobalLfo(Lfo& g, int base, double ppqChunk, int n, double rateMul) noexcept {
    if (!exactlyZero(p_[slot(base + LFO_SYNC)]) && playing_) {
        double ph = g.clock.phase(ppqChunk, lfoDivFactor((int)p_[slot(base + LFO_SYNCRATE)]));
        if (ph < g.phase) g.hold = g.rng->next() * 2 - 1; // grid wrap -> new S&H value
        g.phase = ph;
    } else {
        g.clock.reset();
        g.advance(lfoHz(base) * rateMul, n, sr_);
    }
}

// Message thread. Findings 2 + J3: build a complete immutable set, publish a
// raw pointer to it (a plain atomic store — genuinely lock-free, unlike the
// hashed spinlock behind std::atomic_load on a shared_ptr), then retire the
// previous set for reclamation HERE rather than letting the audio thread drop
// the last reference and free inside the render callback.
void Engine::setTables(std::vector<TablePtr> tables) {
    auto next = std::make_unique<TableSet>();
    next->reserve(tables.size());
    for (auto& t : tables) {
        EngineTable e;
        if (t) {
            e.frames = t->frames; e.mips = t->mips; e.size = t->size; e.mask = t->size - 1;
            e.data = t->data.data();
            e.src = std::move(t);
        }
        next->push_back(std::make_shared<const EngineTable>(std::move(e)));
    }
    auto prev = std::move(live_);
    live_ = std::unique_ptr<const TableSet>(next.release());
    // Sequentially consistent: the epoch must be sampled AFTER the publish is
    // globally visible, or a render that starts in between could load the old
    // pointer and still be tagged with an already-passed epoch.
    tablesPub_.store(live_.get(), std::memory_order_seq_cst);
    if (prev)
        retired_.push_back({std::move(prev), renderEpoch_.load(std::memory_order_seq_cst)});
    collectRetiredTables();
}

// Message thread. A retired set is safe to free once the render epoch has moved
// PAST the value sampled at retirement: renders are strictly sequential on the
// audio thread, so a higher epoch proves the render that could still hold the
// pointer has returned. Oscillator pins must also drain before reclamation.
// Nothing here ever runs on the audio thread.
void Engine::collectRetiredTables() {
    const uint64_t e = renderEpoch_.load(std::memory_order_seq_cst);
    // rendering_ is raised BEFORE the audio thread loads the published pointer,
    // so observing it low means any render that could hold an old pointer has
    // already returned — the reclamation path for a stopped or bypassed plugin,
    // where the epoch never advances again.
    const bool idle = !rendering_.load(std::memory_order_seq_cst);
    retired_.erase(std::remove_if(retired_.begin(), retired_.end(),
                                  [e, idle](const RetiredSet& r) {
                                      if (!idle && e <= r.epoch) return false;
                                      // Oscillator caches outlive render(). A set
                                      // can be freed only after all live/frozen
                                      // oscillators have released its entries.
                                      return std::all_of(r.set->begin(), r.set->end(),
                                          [](const auto& t) { return t.use_count() == 1; });
                                  }),
                   retired_.end());
}

// Host automation is a target stream, not a render-buffer clock. A prior
// implementation armed a new ramp of `render()` samples on every call, so the
// same target reached its destination sooner when a host fragmented a buffer.
// Arm only when the target changes and advance against the sample clock. The
// existing intra-chunk ramps interpolate the resulting values per sample.
//
// 0 = snap, 1 = linear, 2 = geometric (equal ratio per sample).
static const std::array<uint8_t, NUM_PARAMS>& paramRampKind() {
    static const std::array<uint8_t, NUM_PARAMS> kind = [] {
        std::array<uint8_t, NUM_PARAMS> a{};
        const auto& info = paramInfo();
        for (int i = 0; i < NUM_PARAMS; i++) {
            const ParamInfo& d = info[(size_t)i];
            // The sequencer clock is timing, not tone: gliding BPM or swing
            // would drag the grid instead of removing a zipper.
            const bool clock = i == SEQ_BPM || i == SEQ_SWING || i == SEQ_GATE || i == SEQ_ROOT;
            // Hidden params are editor data (drawn LFO points): an edit can move
            // a point to another slot, and a glide between slots is not a shape.
            if (d.kind != Kind::Float || d.curve == Curve::Int || clock || d.hidden) a[(size_t)i] = 0;
            else a[(size_t)i] = d.curve == Curve::Log ? 2 : 1;
        }
        return a;
    }();
    return kind;
}

void Engine::beginParamRamp() noexcept {
    if (!smoothParams_) return;
    if (pt_ == rampTarget_) return;
    ps_ = p_;                                  // where this target change starts
    rampTarget_ = pt_;
    rampPos_ = 0;
    rampLen_ = std::max(1, (int)(PARAM_RAMP_MAX_SEC * sr_));
}

void Engine::smoothParams(int n) noexcept {
    if (!smoothParams_) return;
    const auto& kind = paramRampKind();
    if (rampPos_ < rampLen_)
        rampPos_ += std::min(n, rampLen_ - rampPos_);
    const double f = rampLen_ <= 0 ? 1.0 : std::min(1.0, (double)rampPos_ / (double)rampLen_);
    for (int i = 0; i < NUM_PARAMS; i++) {
        const float t = rampTarget_[(size_t)i];
        const float s0 = ps_[(size_t)i];
        if (exactlyEqual(s0, t)) { p_[(size_t)i] = t; continue; }   // nothing moving
        const uint8_t k = kind[(size_t)i];
        if (k == 0 || f >= 1.0 || !std::isfinite((double)t) || !std::isfinite((double)s0)) {
            p_[(size_t)i] = t;
            continue;
        }
        p_[(size_t)i] = (k == 2 && s0 > 0.0f && t > 0.0f)
                          ? (float)((double)s0 * std::pow((double)t / (double)s0, f))
                          : (float)((double)s0 + ((double)t - (double)s0) * f);
    }
}

void Engine::advanceParamSmoothingForTesting(int n) {
    beginParamRamp();
    smoothParams(n);
}

void Engine::heldRemove(int n) noexcept {
    int w = 0;
    for (int i = 0; i < heldN_; ++i) if (held_[(size_t)i] != n) held_[(size_t)w++] = held_[(size_t)i];
    heldN_ = w;
}

// Track held keys in either mode so a mono <-> poly flip strands no key.
void Engine::noteOn(int n, double vel) noexcept {
    heldRemove(n);
    if (heldN_ == (int)held_.size()) heldRemove(held_[0]);
    held_[(size_t)heldN_++] = n;
    if (p_[MASTER_MONO] > 0.5f) monoNoteOn(n, vel);
    else polyNoteOn(n, vel);
}

void Engine::monoNoteOn(int n, double vel) noexcept {
    // The newest gated voice carries the mono line; release any others (they
    // can only exist right after a poly -> mono flip).
    Voice* voice = nullptr;
    for (auto& v : voices_) {
        if (!v.gate) continue;
        if (!voice) { voice = &v; continue; }
        if (v.age > voice->age) { voice->noteOff(); voice = &v; } else v.noteOff();
    }
    if (voice) {
        voice->sustained = false;
        // Legato retunes only (renderVoice glides pitch toward note).
        if (p_[MASTER_LEGATO] > 0.5f) voice->note = n;
        else voice->retrigger(n, vel, modRng_);
        lastPitch_ = n;
        return;
    }
    polyNoteOn(n, vel); // from silence: a normal trigger
}

void Engine::monoNoteOff(int n) noexcept {
    for (auto& v : voices_) {
        if (v.hasPending && v.pendNote == n) v.hasPending = false;
        if (v.gate && v.note == n) {
            if (heldN_ > 0) { // fall back to the held note
                const int back = held_[(size_t)heldN_ - 1];
                v.sustained = false;
                if (p_[MASTER_LEGATO] > 0.5f) v.note = back; else v.retrigger(back, v.vel, modRng_);
                lastPitch_ = back;
            } else if (sustain_) {
                v.sustained = true;
            } else v.noteOff();
        }
    }
}

void Engine::polyNoteOn(int n, double vel) noexcept {
    Voice* voice = nullptr;
    for (auto& v : voices_) if (v.gate && v.note == n) { voice = &v; break; }
    // Same note already queued behind a steal fade: replace it in place.
    if (!voice) for (auto& v : voices_) if (v.hasPending && v.pendNote == n) { voice = &v; break; }
    if (!voice) for (auto& v : voices_) if (!v.active() && !v.hasPending) { voice = &v; break; }
    if (!voice) {
        // Steal order: released, then gated (lowest age each). A voice with a
        // note already pending is taken only when every voice is pending, so a
        // burst of notes never overwrites its own queued notes.
        Voice* rel = nullptr; Voice* gated = nullptr; Voice* pend = nullptr;
        for (auto& v : voices_) {
            if (v.hasPending) { if (!pend || v.pendAge < pend->pendAge) pend = &v; }
            else if (v.gate) { if (!gated || v.age < gated->age) gated = &v; }
            else if (!rel || v.age < rel->age) rel = &v;
        }
        voice = rel ? rel : gated ? gated : pend;
    }
    double glide = p_[MASTER_GLIDE];
    double start = glide > 0.001 ? lastPitch_ : n;
    lastPitch_ = n;
    if (voice->hasPending || (voice->active() && std::max(voice->ampEnv.level, voice->ampSm) > 1e-3)) {
        // Steal / same-note retrigger of an audible voice: hard-resetting phases
        // and filter state under a hot envelope clicks. Fade out instead (Env
        // state 5) and start the note once the voice reaches silence.
        voice->pendNote = n; voice->pendVel = vel; voice->pendStart = start;
        voice->hasPending = true;
        voice->pendAge = clock_++;
        voice->gate = false;
        voice->sustained = false;
        voice->ampEnv.state = 5;
    } else {
        voice->noteOn(n, vel, start, clock_++, rng_, modRng_,
                      phaseRand(OSCA_WARP, OSCA_BASE), phaseRand(OSCB_WARP, OSCB_BASE));
    }
}

void Engine::noteOff(int n) noexcept {
    heldRemove(n);
    if (p_[MASTER_MONO] > 0.5f) { monoNoteOff(n); return; }
    for (auto& v : voices_) {
        // A note released before its steal fade finished must not start at all.
        if (v.hasPending && v.pendNote == n) v.hasPending = false;
        if (v.gate && v.note == n) {
            if (sustain_) v.sustained = true;
            else v.noteOff();
        }
    }
}

void Engine::sustainPedal(bool down) noexcept {
    if (down == sustain_) return;
    sustain_ = down;
    if (!down) {
        for (auto& v : voices_) {
            if (v.sustained) {
                v.sustained = false;
                if (v.gate) v.noteOff();
            }
        }
    }
}

void Engine::allNotesOff() noexcept {
    heldN_ = 0;
    sustain_ = false;
    for (auto& v : voices_) {
        v.hasPending = false;
        v.sustained = false;
        if (v.gate) v.noteOff();
    }
}

// ---------------- note sequencer (worklet.js seqRead/seqGateOff/seqFire) ----------------

void Engine::seqPlay() noexcept {
    if (hostClipMode_) return;     // hosted clip owns the transport
    if (seqHostPlaying_) return;   // host owns the transport while rolling
    seqGateOff();                  // restarting must not orphan an old gate
    seqPlaying_ = true;
    seqStep_ = -1;
    seqChainPos_ = 0;
    seqToNext_ = 0;
    seqSongPos_ = 0;
    polyK_ = 0;
}

// ---------------- melodic POLY (worklet.js) ----------------

double Engine::polyDuration(const SequenceRhythm& r, double bpm) const noexcept {
    return 60.0 / std::max(60.0, std::min(200.0, bpm > 0 ? bpm : 120.0)) * sr_
         * (r.fit ? (double)r.cycleBeats / r.steps : .25);
}

double Engine::polyFrame(const SequenceRhythm& r, long k, double dur, double swing) noexcept {
    return (double)k * dur + (!r.fit && (k & 1) ? std::min(1.0, std::max(0.0, swing)) * SEQ_SWING_MAX * dur : 0.0);
}

// polyPhase(..., Math.ceil): the first boundary at or after `elapsed`.
long Engine::polyPhaseCeil(const SequenceRhythm& r, double elapsed, double dur, double swing) noexcept {
    long k = std::max(0L, (long)std::floor(elapsed / dur));
    if (polyFrame(r, k, dur, swing) > elapsed + 1e-6) k = std::max(0L, k - 1);
    return polyFrame(r, k, dur, swing) >= elapsed - 1e-6 ? k : k + 1;
}

void Engine::setSequenceRhythm(const SequenceRhythm& r) noexcept {
    if (hostClipMode_ || !validSequenceRhythm(r)) return;
    const SequenceRhythm old = seqRhythm_;
    seqRhythm_ = r;
    const bool rephase = old.enabled != r.enabled
        || (r.enabled && (old.fit != r.fit || old.cycleBeats != r.cycleBeats || (r.fit && old.steps != r.steps)));
    if (!rephase) return;
    seqGateOff();
    seqHostSynced_ = false;                    // the host lock re-derives its next boundary
    const double bpm = seqEffectiveBpm();
    const double sw = std::min(1.0, std::max(0.0, (double)p_[SEQ_SWING]));
    if (r.enabled) {
        const double dur = polyDuration(r, bpm);
        polyK_ = polyPhaseCeil(r, seqSongPos_, dur, sw);
        seqToNext_ = polyFrame(r, polyK_, dur, sw) - seqSongPos_;
    } else {
        SequenceRhythm grid; grid.fit = false;
        const double dur = polyDuration(grid, bpm);
        const long k = polyPhaseCeil(grid, seqSongPos_, dur, sw);
        seqStep_ = (int)(k % SEQ_STEPS) - 1;
        seqChainPos_ = (int)((k / SEQ_STEPS) % (long)seqChainLen_);
        seqToNext_ = polyFrame(grid, k, dur, sw) - seqSongPos_;
    }
}

// polyEmit: the source cell of bar one gates for its own duration.
void Engine::polyEmit(long k, double dur) noexcept {
    const SeqReadStep st = readSeqStep(seqPats_.data(), 0, polySource(seqRhythm_, k));
    if (!st.on || !seqEnabled_) return;
    int root = (int)p_[SEQ_ROOT];
    if (root == 0) root = 48;
    // Scale position: the step's sixteenth on the straight grid (worklet polyEmit).
    const double beats = seqRhythm_.fit ? (double)seqRhythm_.cycleBeats / seqRhythm_.steps : .25;
    const int n = scaleNote(seqScale_, (long)std::floor((double)k * beats * 4 + .1), root + st.semi);
    noteOn(n, st.acc ? SEQ_ACCENT_VEL : SEQ_PLAIN_VEL);
    seqScheduleOff(n, st.duration * dur);
}

void Engine::polyFire(double bpm) noexcept {
    const long k = polyK_++;
    const double dur = polyDuration(seqRhythm_, bpm);
    polyEmit(k, dur);
    seqStep_ = polySource(seqRhythm_, k);
    seqChainPos_ = 0;                          // POLY plays bar one
    const double sw = std::min(1.0, std::max(0.0, (double)p_[SEQ_SWING]));
    seqToNext_ += polyFrame(seqRhythm_, k + 1, dur, sw) - polyFrame(seqRhythm_, k, dur, sw);
    pushStepEvent(seqStep_, 0);
}

void Engine::seqStop() noexcept {
    seqPlaying_ = false;
    seqStep_ = -1;
    seqGateOff();                    // worklet 'stop' gates off every sounding note
}

void Engine::setSeqPatterns(const uint8_t* data, int n) noexcept {
    if (data && n == (int)seqPats_.size())
        std::copy(data, data + n, seqPats_.begin());
}

void Engine::setSeqChain(const int* list, int n) noexcept {
    if (!list || n <= 0) return;
    seqChainLen_ = std::max(1, std::min(SEQ_NPATTERNS, n));
    for (int i = 0; i < seqChainLen_; ++i)
        seqChain_[(size_t)i] = std::max(0, std::min(SEQ_NPATTERNS - 1, list[i]));
    seqChainPos_ = std::min(seqChainPos_, seqChainLen_ - 1);
}

void Engine::setBpmOverride(double bpm) noexcept {
    bpmOverride_ = bpm > 0 ? bpm : 0;
}

double Engine::seqEffectiveBpm() const noexcept {
    if (bpmOverride_ > 0) return bpmOverride_;
    double pbpm = !exactlyZero(p_[SEQ_BPM]) ? (double)p_[SEQ_BPM] : 120.0;
    return std::min(200.0, std::max(60.0, pbpm));
}

// worklet seqRead (noteseq.ts getStep folded to a semitone offset + duration)
Engine::SeqReadStep Engine::readSeqStep(const uint8_t* pats, int pat, int s) {
    const int o = (pat * SEQ_STEPS + s) * SEQ_STEP_STRIDE;
    const uint8_t flags = pats[o];
    SeqReadStep st;
    st.on   = (flags & 1) != 0;
    st.acc  = (flags & 2) != 0;
    st.duration = std::max(1, std::min(SEQ_MAX_NOTE_STEPS, (int)((flags >> 2) & 0x3f)));
    st.semi = std::min(11, (int)pats[o + 1]) + 12 * (std::min(2, (int)pats[o + 2]) - 1);
    return st;
}

// Gate off every sounding sequencer note (worklet seqGateOff): used on
// stop, clip swap and clip stop. Drains the per-note off queue.
void Engine::seqGateOff() noexcept {
    for (int i = 0; i < seqOffCount_; ++i) noteOff(seqOff_[i].note);
    seqOffCount_ = 0;
    seqOnCount_ = 0;
    seqLastNote_ = -1;
}

// Per-note off queue (worklet seqScheduleOff). A retriggered pitch supersedes
// any pending off for it (one voice per note), so overlapping DIFFERENT notes
// ring concurrently while a repeated pitch takes the new duration.
void Engine::seqScheduleOff(int note, double remaining) noexcept {
    int w = 0;                       // de-dup by note value (swap-remove)
    for (int i = 0; i < seqOffCount_; ++i)
        if (seqOff_[i].note != note) seqOff_[w++] = seqOff_[i];
    seqOffCount_ = w;
    if (seqOffCount_ < kSeqOffCap) {
        seqOff_[seqOffCount_].note = note;
        seqOff_[seqOffCount_].remaining = remaining;
        ++seqOffCount_;
    } else {
        // Cap exceeded (>> realistic overlap): drop the oldest to make room.
        for (int i = 1; i < kSeqOffCap; ++i) seqOff_[i - 1] = seqOff_[i];
        seqOff_[kSeqOffCap - 1].note = note;
        seqOff_[kSeqOffCap - 1].remaining = remaining;
    }
    seqLastNote_ = note;
}

// Smallest pending-off remaining (-1 when nothing is scheduled). The render
// loop splits a block at this sample so each off lands on its exact frame.
double Engine::seqEarliestOff() const noexcept {
    double m = -1.0;
    for (int i = 0; i < seqOffCount_; ++i)
        if (m < 0.0 || seqOff_[i].remaining < m) m = seqOff_[i].remaining;
    return m;
}

// Shared step-fire body (worklet seqFire). noteOn then schedule this note's
// own gate-off at st.duration 16th-steps — no seqGateOff first, so a note can
// overlap the next step's note when its duration extends past it.
void Engine::setArp(const ArpPattern& a) noexcept {
    if (hostClipMode_) return;
    const bool changed = a.enabled != arp_.enabled;
    if (changed || (a.enabled && !arpHasNotes(a))) seqGateOff();
    if (changed) { seqStep_ = -1; seqChainPos_ = 0; seqToNext_ = 0; }
    if (changed || a.rate != arp_.rate) seqHostSynced_ = false;
    arp_ = a;
}
void Engine::arpFire(const ArpPattern& a, int s, double interval) noexcept {
    s %= std::max(1, a.length);
    if (a.comp) {
        // Comp (worklet compFire): a tied step keeps sounding; any other step
        // ends the old voicing and strikes its own, gated on its run's last step.
        const int len = a.lens[(size_t)s];
        if (len == 0) return;
        seqGateOff();
        const double vel = a.accents[(size_t)(s % 16)] ? SEQ_ACCENT_VEL : SEQ_PLAIN_VEL, off = (len - 1 + a.gate) * interval;
        // Strummed notes enter one by one in stack order, all releasing together;
        // the whole strum spans at most half of the sounding time.
        const int count = a.stackCount[(size_t)s];
        const double gap = count > 1 ? std::min(a.strum * sr_ / 1000.0, off * .5 / (count - 1)) : 0.0;
        for (int i = 0; i < count; ++i) {
            const int note = a.stack[(size_t)s][(size_t)i];
            if (i && gap > 0 && seqOnCount_ < kSeqOnCap) seqOn_[seqOnCount_++] = {note, vel, i * gap, off - i * gap};
            else { noteOn(note, vel); seqScheduleOff(note, off); }
        }
        return;
    }
    seqGateOff();
    const int note = a.notes[(size_t)s], r = s % 16;
    if (a.hits[(size_t)r] && note >= 0) {
        noteOn(note, a.accents[(size_t)r] ? SEQ_ACCENT_VEL : SEQ_PLAIN_VEL);
        seqScheduleOff(note, interval * a.gate);
    }
}
void Engine::seqFireAt(int s, int pat, int /*patNext*/, double dur) noexcept {
    const SeqReadStep st = readSeqStep(seqPats_.data(), pat, s);
    if (st.on && seqEnabled_) {
        int root = (int)p_[SEQ_ROOT];
        if (root == 0) root = 48;
        const int n = scaleNote(seqScale_, (long)seqChainPos_ * SEQ_STEPS + s, root + st.semi);
        const double vel = st.acc ? SEQ_ACCENT_VEL : SEQ_PLAIN_VEL;
        noteOn(n, vel);
        seqScheduleOff(n, st.duration * dur);
    }
    seqStep_ = s;
}

// Hosted twin of seqFireAt (docs/sq4-clips.md §6): each on-lane gates for its
// OWN duration (worklet clipFire), so a chord's voices release independently.
// Only the byte source differs — the clip layout (flags, note, oct+1 per
// lane) is byte-identical to a seq pattern, so readSeqStep() reads it with
// the clip's bar standing in for `pat`.
void Engine::clipFireAt(int abs) noexcept {
    if (clipHost_.arp().enabled) { arpFire(clipHost_.arp(), abs, clipHost_.stepInterval(abs)); return; }
    const uint8_t* clip = clipHost_.clipData();
    const int bar = abs / SEQ_STEPS;
    const int s   = abs % SEQ_STEPS;
    std::array<SeqReadStep, SQ_WT_POLY_LANES> chord {};
    bool any = false;
    for (int lane = 0; lane < SQ_WT_POLY_LANES; ++lane) {
        const int o = sqWtNoteIdx(bar, s, lane);
        chord[(size_t)lane] = readSeqStep(clip + o, 0, 0);
        any = any || chord[(size_t)lane].on;
    }
    if (any) {
        int root = (int)p_[SEQ_ROOT];
        if (root == 0) root = 48;
        const double bpm = std::max(60.0, std::min(200.0, bpm_));
        // Melodic POLY fires with the source step as `abs`; notes scale by its step length.
        const double dur = clipHost_.polyActive() ? clipHost_.polyDuration() : sqSamplesPerStep(bpm, sr_);
        // Mono: the melody lives in the first active lane (worklet clipFire).
        const bool mono = p_[MASTER_MONO] > 0.5f;
        for (const auto& st : chord) if (st.on) {
            const int n = clipHost_.scaleNote(root + st.semi);
            noteOn(n, st.acc ? SEQ_ACCENT_VEL : SEQ_PLAIN_VEL);
            seqScheduleOff(n, st.duration * dur);
            if (mono) break;
        }
    }
}

// worklet seqFire — internal clock: real-sample step durations, swing delays
// odd 16ths by swing * SEQ_SWING_MAX of a step.
void Engine::seqFire() noexcept {
    const double bpm = seqEffectiveBpm();
    if (arp_.enabled) {
        const int s = (seqStep_ + 1) % arp_.length;
        const double interval = 60.0 / bpm * arp_.rate * sr_ * (1 + (s % 2 ? -1 : 1) * std::clamp((double)p_[SEQ_SWING], 0.0, 1.0) * SEQ_SWING_MAX);
        arpFire(arp_, s, interval); seqStep_ = s; seqChainPos_ = 0; seqToNext_ += interval;
        pushStepEvent(s, 0);
        return;
    }
    if (seqRhythm_.enabled) { polyFire(bpm); return; }
    const double dur = (60.0 / bpm / 4.0) * sr_;
    const double swing = std::min(1.0, std::max(0.0, (double)p_[SEQ_SWING]));
    if (seqStep_ + 1 >= SEQ_STEPS) {               // bar wrap advances the chain
        seqStep_ = -1;
        seqChainPos_ = (seqChainPos_ + 1) % seqChainLen_;
    }
    const int s = seqStep_ + 1;
    const int pat = seqChain_[(size_t)seqChainPos_];
    const int patNext = seqChain_[(size_t)((seqChainPos_ + 1) % seqChainLen_)];
    seqFireAt(s, pat, patNext, dur);
    pushStepEvent(s, pat);
    const double offNow = (s % 2 == 1) ? swing * SEQ_SWING_MAX * dur : 0.0;
    const int sNext = (s + 1) % SEQ_STEPS;
    const double offNext = (sNext % 2 == 1) ? swing * SEQ_SWING_MAX * dur : 0.0;
    // Finding B7: accumulate, never reassign. renderBlock splits the run at
    // ceil(seqToNext_), so what is left here is the negative fractional
    // residue of the step just played; dropping it made every step
    // ceil(dur) samples (~0.01 % slow, ~35 ms over five minutes).
    seqToNext_ += dur - offNow + offNext;
}

// ---------------- host transport lock (BassEngine scheme) ----------------

void Engine::setSeqHostTransport(double ppq, double bpm, bool playing) noexcept {
    if (!std::isfinite(ppq)) ppq = 0;
    if (!(std::isfinite(bpm) && bpm > 1.0)) bpm = 120;
    if (playing && !seqHostPlaying_) {
        seqPlaying_ = false;           // host takes over; internal transport yields
        seqStep_ = -1;
        seqHostSynced_ = false;
        seqGateOff();
    }
    if (playing && seqHostSynced_ && std::fabs(ppq - seqHostEndPpq_) > 1e-4)
        seqHostSynced_ = false;        // loop / relocate -> resync from ppq
    if (!playing && seqHostPlaying_) { // host stopped
        seqStep_ = -1;
        seqGateOff();
    }
    seqHostPlaying_ = playing;
    seqHostPpq_ = ppq;
    seqHostBpm_ = bpm;
}

double Engine::seqHostStepPpq(long k) const noexcept {
    const double swing = std::min(1.0, std::max(0.0, (double)p_[SEQ_SWING]));
    if (polyOn()) {                            // POLY on the host clock: same boundaries, in beats
        const double beats = seqRhythm_.fit ? (double)seqRhythm_.cycleBeats / seqRhythm_.steps : .25;
        return (double)k * beats + (!seqRhythm_.fit && (k & 1) ? swing * SEQ_SWING_MAX * beats : 0.0);
    }
    const double rate = arp_.enabled ? arp_.rate : .25;
    return (double)k * rate + ((k & 1) ? swing * SEQ_SWING_MAX * rate : 0.0);
}

void Engine::seqHostResync() noexcept {
    const double unit = polyOn() ? (seqRhythm_.fit ? (double)seqRhythm_.cycleBeats / seqRhythm_.steps : .25)
                      : arp_.enabled ? arp_.rate : .25;
    long k = (long)std::floor(seqHostPpq_ / unit) - 1;
    if (k < 0) k = 0;
    while (seqHostStepPpq(k) < seqHostPpq_ - 1e-9) k++;
    seqHostNextK_ = k;
    seqHostSynced_ = true;
}

void Engine::seqFireHostStep(long k) noexcept {
    const int  s   = (int)(k % SEQ_STEPS);
    if (arp_.enabled) {
        const int as = (int)(k % arp_.length);
        arpFire(arp_, as, (seqHostStepPpq(k + 1) - seqHostStepPpq(k)) * 60.0 / seqHostBpm_ * sr_);
        seqStep_ = as; seqChainPos_ = 0; return;
    }
    if (polyOn()) {
        polyEmit(k, polyDuration(seqRhythm_, seqHostBpm_));
        seqStep_ = polySource(seqRhythm_, k); seqChainPos_ = 0; return;
    }
    const long bar = k / SEQ_STEPS;
    seqChainPos_ = (int)(bar % (long)seqChainLen_);
    const int pat = seqChain_[(size_t)seqChainPos_];
    const int patNext = seqChain_[(size_t)((bar + 1) % (long)seqChainLen_)];
    const double dur = (60.0 / seqHostBpm_ / 4.0) * sr_;
    seqFireAt(s, pat, patNext, dur);
}

// Configure one oscillator's per-block render state. Returns true if audible.
// Reads the modulated snapshot pm for the per-param dests (pos/level/pan/detune/
// spread); pitch and the pan global offset stay as direct additive terms.
// Hard sync: crossfade length at the reset (samples), the mip headroom that
// keeps the crossfade's sidebands below Nyquist, and the slave pitch ceiling
// in cycles per sample. FM depth at full amount is in carrier cycles. The mip
// factor cap is 4 octaves of table band-limit. Mirrors worklet.js.
static constexpr double SYNC_FADE = 4, SYNC_HEADROOM = 1.5, SYNC_MAX_CPS = 0.25;
static constexpr double FM_MAX_CYCLES = 2, SYNCWIN_GAIN = 1.63, WARP_MIP_MAX = 16;

// Oscillator start phase: random, except for a single-voice FM/AM/RM carrier.
// That one starts at phase 0 with its modulator, so every note has the same
// carrier/modulator phase relation and therefore the same timbre.
bool Engine::phaseRand(int wbase, int base) const noexcept {
    return !((int)p_[slot(wbase)] >= WARP_FM && (int)p_[slot(base + OSC_UNISON)] <= 1);
}

// `wbase` is the oscillator's warp block and `obase` the other oscillator.
// `wantMod` keeps a silent oscillator's table state alive, because the other
// oscillator reads it as an FM/AM/RM modulator (o.modOk).
bool Engine::setupOsc(OscState& o, int base, int wbase, int obase, Voice& v, const double* pm,
                      double mPitch, double mPan, int n, bool wantMod) noexcept {
    o.modOk = false;
    if (!wantMod) { o.pCinc = -1; o.pModOff0 = -1; }
    if (p_[slot(base + OSC_ON)] < 0.5) return false;
    int ti = (int)p_[slot(base + OSC_TABLE)];
    if (ti < 0 || ti >= (int)curTables_->size()) return false;
    const EngineTable& table = *(*curTables_)[(size_t)ti];
    if (!table.data) return false; // empty slot

    double basePitch = v.pitch + bend_ + p_[slot(base + OSC_OCT)] * 12
                     + p_[slot(base + OSC_SEMI)] + p_[slot(base + OSC_FINE)] / 100.0
                     + mPitch * 12;
    double freq = 440 * std::pow(2.0, (basePitch - 69) / 12);
    if (!(freq > 0 && freq <= sr_ * 0.45)) return false; // inverted: NaN-safe

    double level = std::min(1.2, std::max(0.0, pm[base + OSC_LEVEL]));
    level *= level;
    const bool audible = level >= 1e-5; // false for NaN too
    if (!audible && !wantMod) return false;

    // Warp: map the amount to the mode's parameter `w` and to `wf`, the
    // fastest read speed relative to the oscillator (for the mip choice).
    int mode = (int)p_[slot(wbase)];
    double w = 0, wf = 1;
    double amt = pm[wbase + 1];
    amt = std::isfinite(amt) ? std::min(1.0, std::max(0.0, amt)) : 0.0;
    switch (mode) {
        case WARP_SYNC: case WARP_SYNCWIN:
            // Slave ratio 1..16, held below sr/4 so the slave itself cannot fold.
            w = std::min(std::pow(2.0, amt * 4), std::max(1.0, SYNC_MAX_CPS / (freq / sr_)));
            // Hard sync keeps half an octave of headroom for the reset crossfade.
            wf = mode == WARP_SYNC ? w * SYNC_HEADROOM : w;
            break;
        case WARP_BEND: case WARP_ASYM: w = std::pow(2.0, (amt - 0.5) * 6); wf = w > 1 ? w : 1 / w; break;
        case WARP_PWM: w = 1 - 0.9 * amt; wf = 1 / w; break;            // width of the squeezed cycle
        case WARP_MIRROR: w = 0.5 + 0.4 * amt; wf = 1 / (1 - w); break; // turn point
        case WARP_QUANT: w = std::pow(2.0, 1 + 7 * (1 - amt)); break;   // steps per cycle, 256..2
        case WARP_FM: case WARP_AM: case WARP_RM: {
            // The modulator is the other oscillator; without it the warp is off.
            const int oti = (int)p_[slot(obase + OSC_TABLE)];
            if (p_[slot(obase + OSC_ON)] < 0.5 || oti < 0 || oti >= (int)curTables_->size()
                || !(*curTables_)[(size_t)oti]->data) { mode = 0; break; }
            if (mode == WARP_FM) {
                w = amt * amt * FM_MAX_CYCLES;
                // Peak deviation of a sine modulator: 2*pi*w*fm, relative to the carrier.
                const double semis = (p_[slot(obase + OSC_OCT)] - p_[slot(base + OSC_OCT)]) * 12
                    + p_[slot(obase + OSC_SEMI)] - p_[slot(base + OSC_SEMI)]
                    + (p_[slot(obase + OSC_FINE)] - p_[slot(base + OSC_FINE)]) / 100.0;
                wf = 1 + 2 * PI * w * std::pow(2.0, semis / 12);
            } else { w = amt; wf = 1 + std::min(1.0, amt * 4); }
            break;
        }
        default: mode = 0;
    }
    if (!(wf <= WARP_MIP_MAX)) wf = WARP_MIP_MAX; // NaN-safe
    // The chunk ramps from the previous parameter, so cover the faster of the two.
    const double wfMip = o.havePrev && o.pWarp == mode ? std::max(wf, o.pWf) : wf;
    o.warp = mode; o.warpW = w; o.wf = wf;

    int uni = std::max(1, std::min(MAXUNI, (int)p_[slot(base + OSC_UNISON)]));
    // DETUNE is a linear 0..1 parameter. Unlike the UI-controlled base
    // value, its modulation snapshot can exceed that range when routes stack.
    // Keeping it bounded also keeps oscillator increments within the table
    // reader's expected range.
    double det = pm[base + OSC_DETUNE];
    if (!std::isfinite(det)) det = 0.0;
    else det = std::max(0.0, std::min(1.0, det));
    double spr = pm[base + OSC_SPREAD];
    double blend = std::min(1.0, std::max(0.0, pm[base + OSC_BLEND]));
    double basePan = std::max(-1.0, std::min(1.0, pm[base + OSC_PAN] + mPan));

    double pos = std::min(1.0, std::max(0.0, pm[base + OSC_POS]));
    if (o.posSm < 0) o.posSm = pos;
    o.posSm += (pos - o.posSm) * smoothCoef(n, POS_TAU * sr_);
    double posF = o.posSm * (table.frames - 1);
    int f0 = (int)posF;
    int f1 = std::min(table.frames - 1, f0 + 1);
    o.ft = posF - f0;

    double cps = freq / sr_;
    // |det|: the widest unison ratio is 2^(|det|*50/1200) regardless of sign
    // (mirrors the web engine's mip-headroom fix).
    double maxRatio = std::pow(2.0, (std::abs(det) * 50) / 1200);

    const double W = 0.07;
    double mipF = std::log2((cps * maxRatio * wfMip * 1024) / 0.475);
    int mip = 0; double mipBlend = 0;
    if (mipF > 0) {
        mip = std::min(table.mips - 1, (int)std::ceil(mipF));
        double over = mipF - (mip - 1);
        if (over < W) mipBlend = 1 - over / W;
    }
    int fineMip = mip > 0 ? mip - 1 : 0;

    o.off0  = (f0 * table.mips + mip) * table.size;
    o.off1  = (f1 * table.mips + mip) * table.size;
    o.off0b = (f0 * table.mips + fineMip) * table.size;
    o.off1b = (f1 * table.mips + fineMip) * table.size;
    o.mipBlend = mipBlend;
    o.data = table.data;
    o.tableOwner = (*curTables_)[(size_t)ti];
    o.mask = table.mask;
    o.size = table.size;
    o.uni = uni;
    if (o.cacheUni != uni || !exactlyEqual(o.cacheDet, det) || !exactlyEqual(o.cacheSpr, spr)
        || !exactlyEqual(o.cacheBlend, blend) || !exactlyEqual(o.cachePan, basePan)) {
        double sumW2 = 0;
        for (int u = 0; u < uni; u++) {
            double sprd = uni > 1 ? (double)u / (uni - 1) * 2 - 1 : 0;
            double cents = sprd * det * 50;
            double ratio = std::pow(2.0, cents / 1200);
            o.ratios[u] = ratio;
            // BLEND: outer (most-detuned) voices fade relative to the center.
            // blend==1 -> weight==1 for all voices -> sumW2==uni -> gain identical
            // to the legacy /sqrt(uni) path (preset back-compat).
            double weight = 1 - (1 - blend) * std::fabs(sprd);
            sumW2 += weight * weight;
            double pan = std::max(-1.0, std::min(1.0, sprd * spr + basePan));
            double a = ((pan + 1) * PI) / 4;
            o.gl[u] = (float)(std::cos(a) * weight);
            o.gr[u] = (float)(std::sin(a) * weight);
        }
        o.sumW2 = sumW2;
        o.cacheUni = uni;
        o.cacheDet = det;
        o.cacheSpr = spr;
        o.cacheBlend = blend;
        o.cachePan = basePan;
    }
    for (int u = 0; u < uni; u++) o.incs[u] = cps * o.ratios[u] * table.size;
    // Guard sumW2==0 (uni=2, blend=0: both voices at |sprd|=1 -> weight 0).
    // Predicate matches the web's `sumW2 || 1` exactly (swaps to 1 only at 0),
    // so the two engines stay in lockstep at low blend.
    o.gain = (level * 0.32) / std::sqrt(o.sumW2 > 0.0 ? o.sumW2 : 1.0);
    o.cinc = cps * table.size;
    o.modOk = true;
    return audible;
}

// Render the oscillator's modulator signal for the other oscillator's FM/AM/RM
// warp: one undetuned, unwarped voice of its current table frame, with per-sample
// morph ramp and mip crossfade.
void Engine::renderMod(OscState& o, float* out, int n) noexcept {
    const float* data = o.data; const int mask = o.mask, size = o.size;
    if (!data || size <= 0 || n <= 0) { std::fill(out, out + std::max(0, n), 0.0f); return; }
    const int off0 = o.off0, off1 = o.off1;
    const double invN = 1.0 / n;
    const double ft1 = o.ft;
    const double ft0 = (o.pModOff0 == off0) ? o.pModFt : ft1;
    const double dFt = (ft1 - ft0) * invN;
    const double blend = o.mipBlend;
    const bool fine = blend >= 0.001;
    const int off0b = o.off0b, off1b = o.off1b;
    const double inc1 = (std::isfinite(o.cinc) && o.cinc >= 0.0 && o.cinc < size) ? o.cinc : 0.0;
    const double inc0 = (o.pCinc > 0.0 && std::isfinite(o.pCinc) && o.pCinc < size) ? o.pCinc : inc1;
    const double dInc = (inc1 - inc0) * invN;
    double ph = wrapOscPhase(o.mph, size);
    if (!fine) {
        for (int i = 0; i < n; i++) {
            const int idx = (int)ph & mask;
            const double frac = ph - idx;
            const int im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
            const double s0 = rdH(data, off0, im1, idx, i2, i3, frac);
            out[i] = (float)(s0 + (ft0 + dFt * i) * (rdH(data, off1, im1, idx, i2, i3, frac) - s0));
            ph += inc0 + dInc * i;
            if (ph >= size) ph -= size;
        }
    } else {
        for (int i = 0; i < n; i++) {
            const int idx = (int)ph & mask;
            const double frac = ph - idx;
            const int im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
            const double ftN = ft0 + dFt * i;
            const double sc0 = rdH(data, off0, im1, idx, i2, i3, frac);
            const double sc = sc0 + ftN * (rdH(data, off1, im1, idx, i2, i3, frac) - sc0);
            const double sf0 = rdH(data, off0b, im1, idx, i2, i3, frac);
            const double sf = sf0 + ftN * (rdH(data, off1b, im1, idx, i2, i3, frac) - sf0);
            out[i] = (float)(sc + blend * (sf - sc));
            ph += inc0 + dInc * i;
            if (ph >= size) ph -= size;
        }
    }
    o.mph = wrapOscPhase(ph, size);
    o.pCinc = inc1;
    o.pModFt = ft1;
    o.pModOff0 = off0;
}

// One interpolated read of the oscillator's current frame pair at `ph`
// samples, with the mip crossfade. For the few reads outside the main loops.
static inline double readFrame(const OscState& o, double ph, double ft) noexcept {
    const float* data = o.data; const int mask = o.mask;
    const int ii = (int)ph, idx = ii & mask; const double f = ph - ii;
    const int im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
    const double c0 = rdH(data, o.off0, im1, idx, i2, i3, f);
    double s = c0 + ft * (rdH(data, o.off1, im1, idx, i2, i3, f) - c0);
    if (o.mipBlend >= 0.001) {
        const double f0 = rdH(data, o.off0b, im1, idx, i2, i3, f);
        s += o.mipBlend * (f0 + ft * (rdH(data, o.off1b, im1, idx, i2, i3, f) - f0) - s);
    }
    return s;
}

// Warped oscillator read. `pn` is the oscillator phase in cycles; each mode
// maps it to the read phase `q` (SYNC..QUANTIZE, FM) or to a gain (SYNC WIN,
// AM, RM). The map parameter ramps across the chunk like the increments do.
// `mod` is the other oscillator's signal for FM/AM/RM. Mirrors renderOscWarp
// in worklet.js.
void Engine::renderOscWarp(OscState& o, float* tmpL, float* tmpR, int n, const float* mod) noexcept {
    static const float kNoMod[128] = {0};
    if (!mod) mod = kNoMod;
    const float* data = o.data; const int mask = o.mask, size = o.size;
    if (!data || size <= 0 || n <= 0) return;
    const double invN = 1.0 / n, invSize = 1.0 / size;
    const bool rp = o.havePrev && o.pUni == o.uni;
    const double ft1 = o.ft;
    const double ft0 = (rp && o.pOff0 == o.off0) ? o.pFt : ft1;
    const double dFt = (ft1 - ft0) * invN;
    const double g = o.gain;
    const int off0 = o.off0, off1 = o.off1, off0b = o.off0b, off1b = o.off1b;
    const double blend = o.mipBlend; const bool fine = blend >= 0.001;
    const int mode = o.warp;
    const double w1 = o.warpW;
    const double w0 = (rp && o.pWarp == mode) ? o.pWarpW : w1;
    const double dW = (w1 - w0) * invN;
    for (int u = 0; u < o.uni; u++) {
        double ph = wrapOscPhase(o.phases[u], size);
        const double inc1 = (std::isfinite(o.incs[u]) && o.incs[u] >= 0.0 && o.incs[u] < size) ? o.incs[u] : 0.0;
        const double inc0 = (rp && std::isfinite(o.pIncs[u]) && o.pIncs[u] >= 0.0 && o.pIncs[u] < size) ? o.pIncs[u] : inc1;
        const double dInc = (inc1 - inc0) * invN;
        const double gl1 = o.gl[u] * g, gr1 = o.gr[u] * g;
        const double gl0 = rp ? (double)o.pGl[u] : gl1, gr0 = rp ? (double)o.pGr[u] : gr1;
        const double dGl = (gl1 - gl0) * invN, dGr = (gr1 - gr0) * invN;
        for (int i = 0; i < n; i++) {
            const double w = w0 + dW * i;
            const double inc = inc0 + dInc * i;
            const double pn = ph * invSize;
            double q = pn, amp = 1, edge = 0, xq = 0;
            switch (mode) {
                case WARP_SYNC: {
                    q = pn * w;
                    // Reset zone: SYNC_FADE samples centred on the master wrap,
                    // where the outgoing and the incoming slave crossfade. `xq`
                    // is the other slave's phase (the next one before the wrap,
                    // the previous one after it) and `edge` its share. The next
                    // slave starts before table phase 0, so a table's own step
                    // at phase 0 keeps its band-limited shape. At ratio 1 both
                    // slaves are the same.
                    const double h = std::min(0.25, SYNC_FADE * 0.5 * inc * invSize);
                    if (pn > 1 - h) { xq = q - w; edge = 0.5 - 0.5 * std::cos(PI * (pn - 1 + h) / (2 * h)); }
                    else if (pn < h) { xq = q + w; edge = 0.5 + 0.5 * std::cos(PI * (pn + h) / (2 * h)); }
                    break;
                }
                case WARP_SYNCWIN: q = pn * w; amp = SYNCWIN_GAIN * (0.5 - 0.5 * std::cos(2 * PI * pn)); break;
                case WARP_BEND:
                    // Each half-cycle runs through x/(x + w(1-x)): w > 1 pulls the
                    // waveform to the centre, w < 1 pushes it to the cycle edges.
                    if (pn < 0.5) { const double x = 2 * pn; q = (0.5 * x) / (x + w * (1 - x)); }
                    else { const double x = 2 - 2 * pn; q = 1 - (0.5 * x) / (x + w * (1 - x)); }
                    break;
                case WARP_ASYM: q = pn / (pn + w * (1 - pn)); break;
                case WARP_PWM: {
                    // C1 circle-continuous quadratic fillet at pn = w and pn = 0/1
                    // with half-width proportional to inc / size (eliminates harsh
                    // high-pitch foldback while remaining exact at neutral w == 1).
                    if (w >= 1.0 - 1e-9) { q = pn; break; }
                    const double h = std::min(1.5 * inc * invSize, 0.5 * std::min(w, 1.0 - w));
                    if (h <= 1e-12) { q = pn < w ? pn / w : 1.0; break; }
                    const double inv4hw = 1.0 / (4.0 * h * w);
                    if (pn < h) { const double t = pn + h; q = t * t * inv4hw; }
                    else if (pn <= w - h) { q = pn / w; }
                    else if (pn < w + h) { const double t = (w + h) - pn; q = 1.0 - t * t * inv4hw; }
                    else if (pn <= 1.0 - h) { q = 1.0; }
                    else { const double t = pn - (1.0 - h); q = t * t * inv4hw; }
                    break;
                }
                case WARP_MIRROR: {
                    // C1 circle-continuous quadratic fillet at pn = w and pn = 0/1
                    // with half-width proportional to inc / size.
                    const double h = std::min(1.5 * inc * invSize, 0.5 * std::min(w, 1.0 - w));
                    if (h <= 1e-12) { q = pn < w ? pn / w : (1.0 - pn) / (1.0 - w); break; }
                    const double s1 = 1.0 / w, s2 = -1.0 / (1.0 - w), inv4h = 0.25 / h;
                    if (pn < h || pn > 1.0 - h) {
                        const double t = pn > 1.0 - h ? (pn - (1.0 - h)) : (pn + h);
                        q = -h * s2 + (s2 + (s1 - s2) * t * inv4h) * t;
                    } else if (pn <= w - h) {
                        q = pn * s1;
                    } else if (pn < w + h) {
                        const double t = pn - (w - h);
                        q = (w - h) * s1 + (s1 + (s2 - s1) * t * inv4h) * t;
                    } else {
                        q = (1.0 - pn) * (-s2);
                    }
                    break;
                }
                case WARP_QUANT: q = std::floor(pn * w) / w; break;
                case WARP_FM: q = pn + w * mod[i]; break;
                case WARP_AM: amp = 1 - 0.5 * w + 0.5 * w * mod[i]; break;
                default: amp = 1 - w + w * mod[i]; // WARP_RM
            }
            const double rph = (q - std::floor(q)) * size;
            const int ii = (int)rph, idx = ii & mask; const double frac = rph - ii;
            const int im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
            const double ftN = ft0 + dFt * i;
            const double sc0 = rdH(data, off0, im1, idx, i2, i3, frac);
            double s = sc0 + ftN * (rdH(data, off1, im1, idx, i2, i3, frac) - sc0);
            if (fine) {
                const double sf0 = rdH(data, off0b, im1, idx, i2, i3, frac);
                s += blend * (sf0 + ftN * (rdH(data, off1b, im1, idx, i2, i3, frac) - sf0) - s);
            }
            if (edge > 0) s += (readFrame(o, (xq - std::floor(xq)) * size, ftN) - s) * edge;
            s *= amp;
            tmpL[i] += (float)(s * (gl0 + dGl * i));
            tmpR[i] += (float)(s * (gr0 + dGr * i));
            ph += inc;
            if (ph >= size) ph -= size;
        }
        o.phases[u] = wrapOscPhase(ph, size);
        o.pIncs[u] = inc1;
        o.pGl[u] = (float)gl1; o.pGr[u] = (float)gr1;
    }
    o.pFt = ft1; o.pOff0 = o.off0; o.pUni = o.uni;
    o.pWarp = mode; o.pWarpW = w1; o.pWf = o.wf;
    o.havePrev = true;
}

// Finding 7: phase increments, morph fraction and pan/level gain products ramp
// from the previous chunk's targets to this chunk's across n samples, so
// block-rate modulation (LFO->pitch, glide, POS, pan, level) has no staircase.
// The ramp is suppressed on the first chunk after note-on, on a unison-count
// change, and (for the morph fraction) when the frame pair switched — ft is a
// fraction WITHIN a pair, so ramping it across a pair change would sweep the
// wrong way. Table reads are cubic Hermite (Finding 10).
void Engine::renderOsc(OscState& o, float* tmpL, float* tmpR, int n, const float* mod) noexcept {
    if (o.warp) { renderOscWarp(o, tmpL, tmpR, n, mod); return; }
    const float* data = o.data; int mask = o.mask, size = o.size;
    if (!data || size <= 0 || n <= 0) return;
    const double invN = 1.0 / n;
    const bool rp = o.havePrev && o.pUni == o.uni;
    const double ft1 = o.ft;
    const double ft0 = (rp && o.pOff0 == o.off0) ? o.pFt : ft1;
    const double dFt = (ft1 - ft0) * invN;
    const double g = o.gain;
    int off0 = o.off0, off1 = o.off1;
    double blend = o.mipBlend;
    for (int u = 0; u < o.uni; u++) {
        double ph = wrapOscPhase(o.phases[u], size);
        const double inc1 = (std::isfinite(o.incs[u]) && o.incs[u] >= 0.0 && o.incs[u] < size) ? o.incs[u] : 0.0;
        const double inc0 = (rp && std::isfinite(o.pIncs[u]) && o.pIncs[u] >= 0.0 && o.pIncs[u] < size) ? o.pIncs[u] : inc1;
        const double dInc = (inc1 - inc0) * invN;
        const double gl1 = o.gl[u] * g, gr1 = o.gr[u] * g;
        const double gl0 = rp ? (double)o.pGl[u] : gl1, gr0 = rp ? (double)o.pGr[u] : gr1;
        const double dGl = (gl1 - gl0) * invN, dGr = (gr1 - gr0) * invN;
        if (blend < 0.001) {
            for (int i = 0; i < n; i++) {
                int idx = (int)ph & mask;
                double frac = ph - idx;
                int im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
                double s0 = rdH(data, off0, im1, idx, i2, i3, frac);
                double s1 = rdH(data, off1, im1, idx, i2, i3, frac);
                double s = s0 + (ft0 + dFt * i) * (s1 - s0);
                tmpL[i] += (float)(s * (gl0 + dGl * i));
                tmpR[i] += (float)(s * (gr0 + dGr * i));
                ph += inc0 + dInc * i;
                if (ph >= size) ph -= size;
            }
        } else {
            const int off0b = o.off0b, off1b = o.off1b;
            for (int i = 0; i < n; i++) {
                int idx = (int)ph & mask;
                double frac = ph - idx;
                int im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
                double ftN = ft0 + dFt * i;
                double sc0 = rdH(data, off0, im1, idx, i2, i3, frac);
                double sc1 = rdH(data, off1, im1, idx, i2, i3, frac);
                double sc = sc0 + ftN * (sc1 - sc0);
                double sf0 = rdH(data, off0b, im1, idx, i2, i3, frac);
                double sf1 = rdH(data, off1b, im1, idx, i2, i3, frac);
                double sf = sf0 + ftN * (sf1 - sf0);
                double s = sc + blend * (sf - sc);
                tmpL[i] += (float)(s * (gl0 + dGl * i));
                tmpR[i] += (float)(s * (gr0 + dGr * i));
                ph += inc0 + dInc * i;
                if (ph >= size) ph -= size;
            }
        }
        o.phases[u] = wrapOscPhase(ph, size);
        o.pIncs[u] = inc1;
        o.pGl[u] = (float)gl1; o.pGr[u] = (float)gr1;
    }
    o.pFt = ft1; o.pOff0 = o.off0; o.pUni = o.uni;
    o.pWarp = 0; o.pWf = 1;
    o.havePrev = true;
}

void Engine::setupFilter(FilterCore& fs, int base, Voice& v, double e2, double mCut, const double* pm, int n) noexcept {
    int ftype = (int)p_[slot(base + FLT_TYPE)];
    fs.ftype = ftype;
    const double requestedDrive = pm[base + FLT_DRIVE];
    fs.drive = std::isfinite(requestedDrive) ? std::clamp(requestedDrive, 0.0, 1.0) : 0.0;
    fs.driveMixTarget = std::clamp(fs.drive / ADAA_FADE_WIDTH, 0.0, 1.0);

    // The cutoff Log route is kept OUT of pm and passed as mCut here so the whole
    // exponent stays in a single std::pow — bit-identical to the legacy
    // p[CUTOFF] * 2^(env*4*e2 + key*(note-60)/12 + x*5). env/key are still read from
    // pm so THEY remain modulatable; the base cutoff is read straight from p_.
    double fc = p_[slot(base + FLT_CUTOFF)] *
        std::pow(2.0, pm[base + FLT_ENV] * 4 * e2 + (pm[base + FLT_KEY] * (v.note - 60)) / 12.0 + mCut * 5.0);
    if (!std::isfinite(fc)) fc = 20.0;
    fc = std::min(sr_ * 0.45, std::max(20.0, fc));
    // Smooth cutoff perceptually in log2(Hz) space; keep fs.cutSm in Hz for vizCut.
    const double fcLog = std::log2(fc);
    if (fs.cutLogSm < 0.0) fs.cutLogSm = fcLog;
    fs.cutLogSm += (fcLog - fs.cutLogSm) * smoothCoef(n, CUT_TAU * sr_);
    const double cut = std::min(sr_ * 0.45, std::max(20.0, std::exp2(fs.cutLogSm)));
    fs.cutSm = cut;
    fs.cutTarget = cut;                // runFilter ramps cutPrev -> cutTarget
    double res = std::min(0.999, std::max(0.0, pm[base + FLT_RES]));

    if (ftype <= 4) {
        // SVF coefficients are recomputed per <=8-sample sub-block in
        // runFilter from the log2-ramped cutoff and ramped damping k1/k2.
        fs.twoPole = ftype == 1;
        if (fs.twoPole) {
            // Finding B3. LP24 used to cascade two stages with the SAME k, so
            // the peak at fc was (1/k)^2 — two coincident resonances, and with
            // k = 2 - 1.93*res bottoming out at 0.071 the filter reached only
            // Q ~= 14 and never rang. Now the resonance lives in stage 1 alone
            // and stage 2 stays critically damped:
            //   resT = res + 0.0035*res^4
            //   k1   = max(0.002, 0.5*(2 - 1.93*resT)^2),  k2 = 2
            // 1/(k1*k2) reproduces the old (1/k)^2 magnitude at fc to within
            // 0.03 dB up to res = 0.9 (so presets keep their timbre), while the
            // single resonant stage's Q climbs from 14 to ~470 at the top of
            // the knob — a filter that now sings instead of merely peaking.
            const double r2 = res * res;
            const double resT = res + 0.0035 * r2 * r2;
            const double kk = 2 - 1.93 * resT;
            fs.k1 = std::max(0.002, 0.5 * kk * kk);
            fs.k2 = 2.0;
        } else {
            fs.k1 = 2 - 1.93 * res;
            fs.k2 = fs.k1;
        }
    } else if (ftype == 5) {
        double len = sr_ / cut;
        // 4-point Hermite read needs len >= 2.0 (sr / (0.45 * sr) = 2.222) and
        // upper headroom of 3 samples so taps never hit the live write slot.
        len = std::min((double)combCapacity_ - 3.0, std::max(2.0, len));
        fs.combLen = len;
        fs.combFb = res * 0.97;
    } else {
        double norm = std::min(0.999, std::max(0.0, std::log(cut / 20) / std::log(1000.0)));
        double pos = norm * 4;
        int vi = std::min(3, (int)pos);
        double fr = pos - vi;
        double q = 2 + res * 22;
        fs.fmtK = 1.0 / q;
        for (int j = 0; j < 3; j++) {
            fs.fmtFreq[j] = std::min(sr_ * 0.45, std::max(20.0, VOWELS[vi][j] + (VOWELS[vi + 1][j] - VOWELS[vi][j]) * fr));
            fs.famp[j] = F_AMPS[j];
        }
    }
}

// One filter run. `c` carries the whole configuration (live core, or the frozen
// pre-switch copy during a J2 crossfade); the comb delay lines live in `fs` and
// are shared, so the frozen pass reads them with writeComb == false and only the
// live pass writes. Over a 3 ms fade that is inaudible and it keeps the 32 kB
// lines off the audio thread's copy path.
void Engine::runFilter(FilterState& fs, FilterCore& c, bool writeComb,
                       const float* inL, const float* inR, float* outL, float* outR, int n,
                       bool forceEngageOs) noexcept {
    const double drive = c.drive;
    const double mix0 = c.driveMix;
    const double mix1 = c.driveMixTarget;
    // The drive stage (2x oversampler, see DriveOs.h) is in the path only while
    // the saturator is active (or while a parallel sibling filter is driven so
    // both parallel branches keep identical phase response). At drive 0 with
    // the ramp settled and no parallel sibling driven it is a bit-exact copy.
    const bool satOn = mix0 > 0.0 || mix1 > 0.0;
    const bool engage = satOn || forceEngageOs;
    double dg = 1, dcomp = 1, kF = 1, FpL = 0, FpR = 0;
    if (satOn) {
        dg = 1 + drive * 7;
        dcomp = 1 / std::pow(dg, 0.55);
        kF = dcomp / dg;
        FpL = lcosh(dg * c.osL.xp); FpR = lcosh(dg * c.osR.xp);
    }
    const double tiny = 1.0e-5 / dg;
    auto sat = [&](double& Fp, double a, double xpv) {
        const double dx = a - xpv, Fa = lcosh(dg * a);
        const double r = std::abs(dx) <= tiny ? dcomp * std::tanh(dg * 0.5 * (a + xpv))
                                              : (kF * (Fa - Fp)) / dx;
        Fp = Fa;
        return r;
    };
    auto satL = [&](double a, double xpv) { return sat(FpL, a, xpv); };
    auto satR = [&](double a, double xpv) { return sat(FpR, a, xpv); };
    const double wStep = 1.0 / (kDriveOsRampSec * sr_);
    for (int i = 0; i < n; i++) {
        const double m = mix0 + (mix1 - mix0) * ((double)(i + 1) / n);
        outL[i] = (float)c.osL.run(inL[i], engage, satOn, m, wStep, satL);
        outR[i] = (float)c.osR.run(inR[i], engage, satOn, m, wStep, satR);
    }
    c.driveMix = mix1;

    int ftype = c.ftype;
    if (ftype <= 4) {
        // Cutoff ramps in log2(Hz) space and damping k1/k2 ramps linearly across
        // the chunk; SVF coefficients are recomputed every <=8 samples.
        const double k11 = c.k1, k21 = c.k2;
        const double k10 = c.k1Prev > 0.0 ? c.k1Prev : k11;
        const double k20 = c.k2Prev > 0.0 ? c.k2Prev : k21;
        const double c1c = c.cutTarget;
        const double logC1 = std::log2(std::max(20.0, c1c));
        const double logC0 = c.cutPrev > 0.0 ? std::log2(std::max(20.0, c.cutPrev)) : logC1;
        double* F = c.svf;
        for (int at = 0; at < n; at += 8) {
            const int m = std::min(8, n - at);
            const double frac = (double)(at + m) / (double)n;
            const double cut = std::min(sr_ * 0.45, std::max(20.0, std::exp2(logC0 + (logC1 - logC0) * frac)));
            const double k1 = k10 + (k11 - k10) * frac;
            const double k2 = k20 + (k21 - k20) * frac;
            const double gC = std::tan((PI * cut) / sr_);
            const double a1 = 1.0 / (1.0 + gC * (gC + k1));
            const double a2 = gC * a1, a3 = gC * a2;
            // Finding B3: LP24's second stage is critically damped, so it needs
            // its own coefficient set (k2 != k1); every other type has k2 == k1.
            const double b1 = 1.0 / (1.0 + gC * (gC + k2));
            const double b2 = gC * b1, b3 = gC * b2;
            auto runSvf = [&](float* buf, int o1, auto out) {
                double ic1 = F[o1], ic2 = F[o1 + 1];
                for (int i = at; i < at + m; i++) {
                    double x = buf[i];
                    double v3 = x - ic2;
                    double v1 = a1 * ic1 + a2 * v3;
                    double v2 = ic2 + a2 * ic1 + a3 * v3;
                    ic1 = 2 * v1 - ic1;
                    ic2 = 2 * v2 - ic2;
                    buf[i] = (float)out(x, v1, v2);
                }
                F[o1] = flushState(ic1); F[o1 + 1] = flushState(ic2);
            };
            auto outV2 = [](double, double, double v2) { return v2; };
            switch (ftype) {
                case 0:
                case 1:
                    for (int ch = 0; ch < 2; ch++) runSvf(ch == 0 ? outL : outR, ch * 2, outV2);
                    break;
                case 2:
                    for (int ch = 0; ch < 2; ch++)
                        runSvf(ch == 0 ? outL : outR, ch * 2, [&](double, double v1, double) { return k1 * v1; });
                    break;
                case 3:
                    for (int ch = 0; ch < 2; ch++)
                        runSvf(ch == 0 ? outL : outR, ch * 2, [&](double x, double v1, double v2) { return x - k1 * v1 - v2; });
                    break;
                default:
                    for (int ch = 0; ch < 2; ch++)
                        runSvf(ch == 0 ? outL : outR, ch * 2, [&](double x, double v1, double) { return x - k1 * v1; });
                    break;
            }
            if (c.twoPole) {
                auto runSvf2 = [&](float* buf, int o1) {
                    double ic1 = F[o1], ic2 = F[o1 + 1];
                    for (int i = at; i < at + m; i++) {
                        double x = buf[i];
                        double v3 = x - ic2;
                        double v1 = b1 * ic1 + b2 * v3;
                        double v2 = ic2 + b2 * ic1 + b3 * v3;
                        ic1 = 2 * v1 - ic1;
                        ic2 = 2 * v2 - ic2;
                        buf[i] = (float)v2;
                    }
                    F[o1] = flushState(ic1); F[o1 + 1] = flushState(ic2);
                };
                for (int ch = 0; ch < 2; ch++) runSvf2(ch == 0 ? outL : outR, 4 + ch * 2);
            }
        }
        c.cutPrev = c1c;
        c.k1Prev = k11;
        c.k2Prev = k21;
    } else if (ftype == 5) {
        // Comb delay length ramps across the chunk (Finding 7); power-of-two
        // buffer + unsigned bitmask wrapping with 4-point Cubic Hermite reads.
        const int combCapacity = (int)fs.combL.size();
        if (combCapacity < COMB_MIN_CAPACITY || (combCapacity & (combCapacity - 1)) != 0) return;
        const uint32_t mask = fs.combMask;
        const double maxLen = (double)combCapacity - 3.0;
        const double len1 = std::clamp(c.combLen, 2.0, maxLen);
        const double len0 = (c.combLenPrev > 0.0 && std::isfinite(c.combLenPrev))
            ? std::clamp(c.combLenPrev, 2.0, maxLen) : len1;
        const double dLen = (len1 - len0) / n;
        double fb = c.combFb, g0 = 1 - fb;
        float* cl = fs.combL.data(); float* cr = fs.combR.data();
        int w = (int)((uint32_t)c.combW & mask);
        for (int i = 0; i < n; i++) {
            const double len = std::clamp(len0 + dLen * (i + 1), 2.0, maxLen);
            const double rd = (double)w - len;
            const int iBase = (int)std::floor(rd);
            const double frac = rd - (double)iBase;
            const int im1 = (int)((uint32_t)(iBase - 1) & mask);
            const int i0  = (int)((uint32_t)(iBase)     & mask);
            const int i1  = (int)((uint32_t)(iBase + 1) & mask);
            const int i2  = (int)((uint32_t)(iBase + 2) & mask);
            const double dL = rdH(cl, 0, im1, i0, i1, i2, frac);
            const double dR = rdH(cr, 0, im1, i0, i1, i2, frac);
            const double yL = flushState(g0 * outL[i] + fb * dL);
            const double yR = flushState(g0 * outR[i] + fb * dR);
            if (writeComb) { cl[w] = (float)yL; cr[w] = (float)yR; }
            outL[i] = (float)yL; outR[i] = (float)yR;
            w = (int)(((uint32_t)w + 1u) & mask);
        }
        c.combW = w;
        c.combLenPrev = len1;
    } else {
        // VOWEL: 3 parallel Cytomic TPT ZDF-SVF 0-dB-peak bandpass formants,
        // updated every <=8 samples with smooth frequency/damping interpolation.
        const double* fa = c.famp;
        double* z = c.fmt;
        const double k1 = c.fmtK;
        const double k0 = c.fmtKPrev > 0.0 ? c.fmtKPrev : k1;
        double logF0[3], logF1[3];
        for (int j = 0; j < 3; j++) {
            logF1[j] = std::log2(std::max(20.0, c.fmtFreq[j]));
            logF0[j] = c.fmtFreqPrev[j] > 0.0 ? std::log2(std::max(20.0, c.fmtFreqPrev[j])) : logF1[j];
        }
        for (int at = 0; at < n; at += 8) {
            const int m = std::min(8, n - at);
            const double frac = (double)(at + m) / (double)n;
            const double k = k0 + (k1 - k0) * frac;
            double a1[3], a2[3], a3[3];
            for (int j = 0; j < 3; j++) {
                const double f0 = std::min(sr_ * 0.45, std::max(20.0, std::exp2(logF0[j] + (logF1[j] - logF0[j]) * frac)));
                const double g = std::tan((PI * f0) / sr_);
                a1[j] = 1.0 / (1.0 + g * (g + k));
                a2[j] = g * a1[j];
                a3[j] = g * a2[j];
            }
            for (int ch = 0; ch < 2; ch++) {
                float* buf = ch == 0 ? outL : outR;
                const int zb = ch * 6;
                double ic1_0 = z[zb + 0], ic2_0 = z[zb + 1];
                double ic1_1 = z[zb + 2], ic2_1 = z[zb + 3];
                double ic1_2 = z[zb + 4], ic2_2 = z[zb + 5];
                for (int i = at; i < at + m; i++) {
                    const double x = buf[i];
                    double v3 = x - ic2_0;
                    double v1 = a1[0] * ic1_0 + a2[0] * v3;
                    double v2 = ic2_0 + a2[0] * ic1_0 + a3[0] * v3;
                    ic1_0 = 2.0 * v1 - ic1_0; ic2_0 = 2.0 * v2 - ic2_0;
                    double acc = 0.04 * x + fa[0] * (k * v1);

                    v3 = x - ic2_1;
                    v1 = a1[1] * ic1_1 + a2[1] * v3;
                    v2 = ic2_1 + a2[1] * ic1_1 + a3[1] * v3;
                    ic1_1 = 2.0 * v1 - ic1_1; ic2_1 = 2.0 * v2 - ic2_1;
                    acc += fa[1] * (k * v1);

                    v3 = x - ic2_2;
                    v1 = a1[2] * ic1_2 + a2[2] * v3;
                    v2 = ic2_2 + a2[2] * ic1_2 + a3[2] * v3;
                    ic1_2 = 2.0 * v1 - ic1_2; ic2_2 = 2.0 * v2 - ic2_2;
                    acc += fa[2] * (k * v1);

                    buf[i] = (float)(acc * 0.8);
                }
                z[zb + 0] = flushState(ic1_0); z[zb + 1] = flushState(ic2_0);
                z[zb + 2] = flushState(ic1_1); z[zb + 3] = flushState(ic2_1);
                z[zb + 4] = flushState(ic1_2); z[zb + 5] = flushState(ic2_2);
            }
        }
        c.fmtKPrev = k1;
        for (int j = 0; j < 3; j++) c.fmtFreqPrev[j] = c.fmtFreq[j];
    }
}

// One pass of the voice filter section. Reads the oscillator mix (tmpL_/tmpR_,
// plus bL_/bR_ for SPLIT) and never writes it, so the frozen pre-switch pass of
// a J2 crossfade can run over the same input. Hands back the scratch pair that
// holds the result (which may be the oscillator mix itself when both filters
// are off — the caller must not write it before the second pass has run).
void Engine::runFilterSection(Voice& v, FilterCore& c1, FilterCore& c2,
                              int route, bool f1on, bool f2on, bool writeComb,
                              float* s1L, float* s1R, float* s2L, float* s2R,
                              float*& oL, float*& oR, int n) noexcept {
    if (route == 2) {                                   // SPLIT: oscA -> F1, oscB -> F2
        if (f1on) runFilter(v.f1, c1, writeComb, tmpL_, tmpR_, s1L, s1R, n);
        if (f2on) runFilter(v.f2, c2, writeComb, bL_,   bR_,   s2L, s2R, n);
        const float* aL = f1on ? s1L : tmpL_; const float* aR = f1on ? s1R : tmpR_;
        const float* bLs = f2on ? s2L : bL_;  const float* bRs = f2on ? s2R : bR_;
        for (int i = 0; i < n; i++) { s1L[i] = aL[i] + bLs[i]; s1R[i] = aR[i] + bRs[i]; }
        oL = s1L; oR = s1R;
    } else if (route == 1) {                            // PARALLEL
        // Align parallel branches when one filter has DriveOs2 active (~3 samples
        // polyphase allpass delay) and the other does not, avoiding comb notching.
        const bool parEngageOs = f1on && f2on
            && (c1.driveMix > 0.0 || c1.driveMixTarget > 0.0
                || c2.driveMix > 0.0 || c2.driveMixTarget > 0.0);
        if (f1on) runFilter(v.f1, c1, writeComb, tmpL_, tmpR_, s1L, s1R, n, parEngageOs);
        if (f2on) runFilter(v.f2, c2, writeComb, tmpL_, tmpR_, s2L, s2R, n, parEngageOs);
        if (f1on && f2on) {
            for (int i = 0; i < n; i++) { s1L[i] += s2L[i]; s1R[i] += s2R[i]; }
            oL = s1L; oR = s1R;
        } else if (f1on) { oL = s1L; oR = s1R; }
        else if (f2on)   { oL = s2L; oR = s2R; }
        else             { oL = tmpL_; oR = tmpR_; }
    } else {                                            // SERIAL
        float* cL = tmpL_; float* cR = tmpR_;
        if (f1on) { runFilter(v.f1, c1, writeComb, cL, cR, s1L, s1R, n); cL = s1L; cR = s1R; }
        if (f2on) { runFilter(v.f2, c2, writeComb, cL, cR, s2L, s2R, n); cL = s2L; cR = s2R; }
        oL = cL; oR = cR;
    }
}

// LFO value with the shape-switch crossfade folded in (finding J2). The LFO is
// read once per chunk, so mixing the old and new shape by the fade position at
// the chunk end turns a shape change into a short glide rather than a jump.
double Engine::lfoShapeValue(int idx, const Lfo& l, int base) const noexcept {
    const int shape = (int)p_[slot(base + LFO_SHAPE)];
    const double off = p_[slot(base + LFO_PHASE)];
    const float* block = p_.data() + lfoxBase(idx + 1);
    const double vNew = l.valueOff(shape, off, block);
    if (lfoXfRemain_[idx] <= 0 || lfoShapePrev_[idx] < 0) return vNew;
    const double vOld = l.valueOff(lfoShapePrev_[idx], off, block);
    const double t = 1.0 - (double)lfoXfRemain_[idx] / (double)lfoXfLen_[idx];
    return vOld + (vNew - vOld) * t;
}

// One route's source value after polarity and response curve; `aux` receives
// the aux scale (the caller multiplies value, amount, aux).
double Engine::routeSource(int s, int src, const double* srcs, double& aux) const noexcept {
    const int pol = (int)p_[slot(MATPOL1 + s - 1)];
    const int auxSrc = (int)p_[slot(MATAUX1 + s - 1)];
    aux = auxSrc > 0 && auxSrc < NUM_MOD_SOURCES ? auxScale(srcs[auxSrc], auxSrc) : 1.0;
    return routeCurve(polarize(srcs[src], src, pol), p_[slot(MATCRV1 + s - 1)], routeBipolar(src, pol));
}

// Run the mod matrix on one set of source values. Globals (pitch/amp/pan)
// stay as direct offsets with their existing math; per-param dests sum into
// modAccum_[targetPid], which renderVoice folds into pm_ via the curve rules.
// Mirrors evalRoutes in worklet.js.
void Engine::evalRoutes(const double* srcs) noexcept {
    std::fill(modAccum_, modAccum_ + NUM_PARAMS, 0.0);
    double mPitch = 0, mAmp = 0, mPan = 0;
    modAnyRoute_ = false;
    bool anyAmt = false;
    // First the routes that modulate another route's amount ("MOD n AMT").
    // They use their own stored amount, so the slot order does not matter.
    for (int s = 1; s <= MOD_MATRIX_SIZE; s++) {
        const int b = matBase(s);
        const int target = dstRouteSlot((int)p_[slot(b + MAT_DST)]);
        const int src = (int)p_[slot(b + MAT_SRC)];
        if (!target || !src || src >= NUM_MOD_SOURCES) continue;
        if (!anyAmt) { std::fill(amtMod_, amtMod_ + MOD_MATRIX_SIZE, 0.0); anyAmt = true; }
        double ax = 1;
        const double sv = routeSource(s, src, srcs, ax);
        amtMod_[target - 1] += sv * p_[slot(b + MAT_AMT)] * ax;
    }
    for (int s = 1; s <= MOD_MATRIX_SIZE; s++) {
        int b = matBase(s);
        int src = (int)p_[slot(b + MAT_SRC)];
        int dst = (int)p_[slot(b + MAT_DST)];
        if (!src || !dst || src >= NUM_MOD_SOURCES || dstRouteSlot(dst)) continue;
        double amt = p_[slot(b + MAT_AMT)];
        // A full-depth route moves the amount over its whole range, like any Lin param.
        if (anyAmt && !exactlyZero(amtMod_[s - 1])) amt = std::max(-1.0, std::min(1.0, amt + amtMod_[s - 1] * 2));
        double ax = 1;
        const double sv = routeSource(s, src, srcs, ax);
        double x = sv * amt * ax;
        int target = dstTarget(dst);
        switch (target) {
            case DST_NONE:  break;
            case DST_PITCH: mPitch += x; break;
            case DST_AMP:   mAmp += x; break;
            case DST_PAN:   mPan += x; break;
            default:        modAccum_[target] += x; modAnyRoute_ = true; break;
        }
    }
    mPitch_ = mPitch; mAmp_ = mAmp; mPan_ = mPan;
}

// Destinations outside the voice: the FX controls and the rates of the
// free-running LFOs. With a voice they take the route sums of the viz voice,
// the same ones the knob dots show. With no voice the routes run on the last
// note's sources with the live macros, wheel, aftertouch and free-running
// LFOs, so a macro still moves a ringing tail. Mirrors updateGlobalMods in
// worklet.js.
static constexpr int kFxModPids[6] = {FXDRIVE_AMT, FXDRIVE_MIX, FXCHORUS_MIX, FXDELAY_FB, FXDELAY_MIX, FXREVERB_MIX};
static constexpr int kFxModDests[6] = {43, 44, 45, 46, 47, 48};
void Engine::updateGlobalMods(int act) noexcept {
    static const int lfoBase[4] = {LFO1_BASE, LFO2_BASE, LFO3_BASE, LFO4_BASE};
    bool any = false;
    for (int s = 1; s <= MOD_MATRIX_SIZE && !any; s++) {
        const int dst = (int)p_[slot(matBase(s) + MAT_DST)];
        any = (int)p_[slot(matBase(s) + MAT_SRC)] > 0 && dst >= 30 && dst <= 48 && !(dst >= 34 && dst <= 42);
    }
    if (!any) { fxMod_.fill(0.0); for (double& g : gRate_) g = 1; return; }
    if (!act) {
        double* srcs = vizSrcs_;
        srcs[9] = p_[slot(MACRO1)]; srcs[10] = p_[slot(MACRO2)]; srcs[11] = p_[slot(MACRO3)]; srcs[12] = p_[slot(MACRO4)];
        srcs[13] = p_[slot(PERF_MODWHEEL)]; srcs[14] = p_[slot(PERF_AFTERTOUCH)];
        const Lfo* globals[4] = {&gLfo1_, &gLfo2_, &gLfo3_, &gLfo4_};
        const int srcIndex[4] = {1, 2, 6, 7};
        for (int i = 0; i < 4; i++)
            if (exactlyZero(p_[slot(lfoBase[i] + LFO_RETRIG)]) && p_[slot(lfoxBase(i + 1) + LFOX_ONESHOT)] < 0.5f)
                srcs[srcIndex[i]] = lfoShapeValue(i, *globals[i], lfoBase[i]);
        evalRoutes(srcs);
    }
    for (size_t i = 0; i < 6; i++) fxMod_[i] = act ? vizMod[kFxModDests[i]] : modAccum_[kFxModPids[i]];
    for (int i = 0; i < 4; i++) {
        const double x = act ? vizMod[30 + i] : modAccum_[lfoBase[i] + LFO_RATE];
        gRate_[i] = exactlyZero(x) ? 1.0 : std::pow(2.0, x * 5.0);
    }
}

void Engine::renderVoice(Voice& v, float* L, float* R, int n) noexcept {
    double gl = p_[MASTER_GLIDE];
    if (gl > 0.001) {
        double c = 1 - std::exp(-(double)n / (gl * 0.3 * sr_ + 1));
        v.pitch += (v.note - v.pitch) * c;
    } else v.pitch = v.note;

    // A one-shot LFO starts with its note, so it is always per-voice.
    const bool os1 = p_[slot(lfoxBase(1) + LFOX_ONESHOT)] > 0.5f, os2 = p_[slot(lfoxBase(2) + LFOX_ONESHOT)] > 0.5f,
               os3 = p_[slot(lfoxBase(3) + LFOX_ONESHOT)] > 0.5f, os4 = p_[slot(lfoxBase(4) + LFOX_ONESHOT)] > 0.5f;
    bool   rt1 = os1 || !exactlyZero(p_[(size_t)paramIndex(LFO1_BASE, LFO_RETRIG)]),
           rt2 = os2 || !exactlyZero(p_[(size_t)paramIndex(LFO2_BASE, LFO_RETRIG)]);
    double l1 = lfoShapeValue(0, rt1 ? v.lfo1 : gLfo1_, LFO1_BASE)
                * v.lfo1.riseGain(p_[(size_t)paramIndex(LFO1_BASE, LFO_RISE)], sr_);
    double l2 = lfoShapeValue(1, rt2 ? v.lfo2 : gLfo2_, LFO2_BASE)
                * v.lfo2.riseGain(p_[(size_t)paramIndex(LFO2_BASE, LFO_RISE)], sr_);
    bool   rt3 = os3 || !exactlyZero(p_[(size_t)paramIndex(LFO3_BASE, LFO_RETRIG)]),
           rt4 = os4 || !exactlyZero(p_[(size_t)paramIndex(LFO4_BASE, LFO_RETRIG)]);
    double l3 = lfoShapeValue(2, rt3 ? v.lfo3 : gLfo3_, LFO3_BASE)
                * v.lfo3.riseGain(p_[(size_t)paramIndex(LFO3_BASE, LFO_RISE)], sr_);
    double l4 = lfoShapeValue(3, rt4 ? v.lfo4 : gLfo4_, LFO4_BASE)
                * v.lfo4.riseGain(p_[(size_t)paramIndex(LFO4_BASE, LFO_RISE)], sr_);
    double e2 = v.modEnv.level;
    const double voiceSrcs[NUM_MOD_SOURCES] = {0, l1, l2, e2, v.vel, (v.note - 60) / 24.0,
        l3, l4, v.modEnv2.level,
        p_[slot(MACRO1)], p_[slot(MACRO2)], p_[slot(MACRO3)], p_[slot(MACRO4)],
        p_[slot(PERF_MODWHEEL)], p_[slot(PERF_AFTERTOUCH)], v.rand};
    std::copy(voiceSrcs, voiceSrcs + NUM_MOD_SOURCES, srcs_);

    // Accumulate routes (evalRoutes): globals stay as direct offsets; per-param
    // dests sum into modAccum_ and are folded into the pm_ snapshot below.
    evalRoutes(srcs_);
    const double mPitch = mPitch_, mAmp = mAmp_, mPan = mPan_;
    double* modAccum = modAccum_;

    // Build the per-voice modulated snapshot: copy p_ then apply each targeted
    // param's curve rule. Lin Float: pm = p + x*(hi-lo) (reproduces POS/LEVEL/RES
    // width-1 exactly). Log Float: pm = p * 2^(x*D), D=5 (reproduces CUTOFF). Int/
    // Enum/Bool are never destinations, so they pass through untouched.
    std::copy(p_.begin(), p_.end(), pm_);
    const auto& info = paramInfo();
    for (int P = 0; P < NUM_PARAMS; P++) {
        double x = modAccum[P];
        if (exactlyZero(x)) continue;
        // The filter cutoff routes are NOT folded into pm_: they are applied as the
        // single-exponent mCut term inside setupFilter so the result is IEEE-bit-
        // identical to the legacy single pow. All other Log/Lin dests fold here.
        if (P == paramIndex(FILTER1_BASE, FLT_CUTOFF)
            || P == paramIndex(FILTER2_BASE, FLT_CUTOFF)) continue;
        const ParamInfo& d = info[(size_t)P];
        if (d.curve == Curve::Log)      pm_[P] = (double)p_[(size_t)P] * std::pow(2.0, x * 5.0);
        else if (d.curve == Curve::Lin) pm_[P] = (double)p_[(size_t)P] + x * ((double)d.max - (double)d.min);
    }

    // Envelope times follow their routes, inside the knob range. The read is
    // p_ itself for a time with no route.
    {
        Env* envs[3] = { &v.ampEnv, &v.modEnv, &v.modEnv2 };
        const int bases[3] = { ENV1_BASE, ENV2_BASE, ENV3_BASE };
        auto timeOf = [&](int id) {
            const ParamInfo& d = info[(size_t)id];
            return std::max((double)d.min, std::min((double)d.max, pm_[id]));
        };
        for (int k = 0; k < 3; ++k) {
            const int x = envxBase(k + 1);
            const double a = timeOf(bases[k]), d = timeOf(bases[k] + 1), r = timeOf(bases[k] + 3);
            envs[k]->set(a, d, p_[slot(bases[k] + 2)], r, sr_);
            envs[k]->setModel((int)p_[slot(x + ENVX_MODEL)], a, d, r,
                              p_[slot(x + ENVX_HOLD)], p_[slot(x + ENVX_AC)], p_[slot(x + ENVX_DC)], p_[slot(x + ENVX_RC)], sr_);
        }
    }

    int route = (int)p_[FILTER_ROUTE];
    bool split = route == 2;

    std::fill(tmpL_, tmpL_ + n, 0.0f);
    std::fill(tmpR_, tmpR_ + n, 0.0f);
    if (split) { std::fill(bL_, bL_ + n, 0.0f); std::fill(bR_, bR_ + n, 0.0f); }

    // Finding J2: a TABLE or ON change would swap the wavetable under a running
    // phase and jump the level. Freeze the whole OscState instead — it keeps
    // the old table's pointers, offsets and phases — and let it keep playing
    // for one short fade while the new one fades in.
    auto oscSwitch = [&](OscState& o, OscState& frozen, int& rem, int& len, int base, int wbase) {
        const int ti = (int)p_[slot(base + OSC_TABLE)];
        const bool on = p_[slot(base + OSC_ON)] >= 0.5;
        const int wsel = (int)p_[slot(wbase)]; // a warp mode change fades too
        const float* nextData = ti >= 0 && ti < (int)curTables_->size()
            ? (*curTables_)[(size_t)ti]->data : nullptr;
        if (o.tableIdx >= 0 && (ti != o.tableIdx || on != o.wasOn || wsel != o.warpSel
                               || (on && o.data != nextData))) {
            frozen = o;                           // keeps the old table pointers
            // A silent old side (the oscillator was off) still starts a fade:
            // the new one has to come UP from zero rather than switch on.
            if (!o.wasOn || !o.havePrev || !o.data) {
                frozen.data = nullptr;
                frozen.tableOwner.reset();
            }
            rem = len = xfSamples();
        }
        o.tableIdx = ti; o.wasOn = on; o.warpSel = wsel;
    };
    oscSwitch(v.oA, v.oldA, v.aXfRemain, v.aXfLen, OSCA_BASE, OSCA_WARP);
    oscSwitch(v.oB, v.oldB, v.bXfRemain, v.bXfLen, OSCB_BASE, OSCB_WARP);

    bool aOn = setupOsc(v.oA, OSCA_BASE, OSCA_WARP, OSCB_BASE, v, pm_, mPitch, mPan, n,
                        (int)p_[slot(OSCB_WARP)] >= WARP_FM);
    bool bOn = setupOsc(v.oB, OSCB_BASE, OSCB_WARP, OSCA_BASE, v, pm_, mPitch, mPan, n,
                        (int)p_[slot(OSCA_WARP)] >= WARP_FM);
    // FM/AM/RM: each carrier reads the other oscillator's modulator signal.
    // Both are rendered before either carrier, so mutual modulation is not a
    // feedback loop.
    const float* modA = nullptr; const float* modB = nullptr;
    if (aOn && v.oA.warp >= WARP_FM) {
        if (v.oB.modOk) { renderMod(v.oB, modForA_, n); modA = modForA_; } else v.oA.warp = 0;
    }
    if (bOn && v.oB.warp >= WARP_FM) {
        if (v.oA.modOk) { renderMod(v.oA, modForB_, n); modB = modForB_; } else v.oB.warp = 0;
    }

    // Both sides of an oscillator fade render into a scratch pair and are added
    // to the voice mix under their own equal-power ramp, so each keeps its own
    // continuous pan/level ramp (renderOsc interpolates from pGl/pGr) and the
    // fade only scales the result.
    auto fadeMix = [&](OscState& o, OscState& frozen, bool on, int& rem, int len,
                       float* dstL, float* dstR, const float* mod) {
        const double t0 = 1.0 - (double)rem / (double)len;
        const double t1 = std::min(1.0, 1.0 - (double)std::max(0, rem - n) / (double)len);
        auto addRamp = [&](double a0, double a1) {
            const double d = (a1 - a0) / n;
            for (int i = 0; i < n; i++) {
                const double g = a0 + d * i;
                dstL[i] += (float)(xL_[i] * g);
                dstR[i] += (float)(xR_[i] * g);
            }
        };
        if (on) {
            std::fill(xL_, xL_ + n, 0.0f); std::fill(xR_, xR_ + n, 0.0f);
            renderOsc(o, xL_, xR_, n, mod);
            addRamp(std::sin(t0 * PI * 0.5), std::sin(t1 * PI * 0.5));
        } else o.havePrev = false;
        if (frozen.data) {
            std::fill(xL_, xL_ + n, 0.0f); std::fill(xR_, xR_ + n, 0.0f);
            // The frozen side keeps its warp; without a modulator signal this
            // chunk, an FM/AM/RM side fades out unmodulated.
            if (frozen.warp >= WARP_FM && !mod) frozen.warp = 0;
            renderOsc(frozen, xL_, xR_, n, mod);
            addRamp(std::cos(t0 * PI * 0.5), std::cos(t1 * PI * 0.5));
        }
        rem = std::max(0, rem - n);
        if (rem == 0) { frozen.data = nullptr; frozen.tableOwner.reset(); }
    };

    if (v.aXfRemain > 0) fadeMix(v.oA, v.oldA, aOn, v.aXfRemain, v.aXfLen, tmpL_, tmpR_, modA);
    else if (aOn) renderOsc(v.oA, tmpL_, tmpR_, n, modA); else v.oA.havePrev = false;
    if (v.bXfRemain > 0)
        fadeMix(v.oB, v.oldB, bOn, v.bXfRemain, v.bXfLen, split ? bL_ : tmpL_, split ? bR_ : tmpR_, modB);
    else if (bOn) renderOsc(v.oB, split ? bL_ : tmpL_, split ? bR_ : tmpR_, n, modB);
    else v.oB.havePrev = false;
    if (!aOn) { v.oA.data = nullptr; v.oA.tableOwner.reset(); }
    if (!bOn) { v.oB.data = nullptr; v.oB.tableOwner.reset(); }

    // sub oscillator (3 ms click-free SUB_ON fade + LUT sine)
    {
        const double subOnTarget = p_[SUB_ON] > 0.5 ? 1.0 : 0.0;
        if (v.subOnSm < 0.0) v.subOnSm = subOnTarget;
        if (subOnTarget > 0.5 || v.subOnSm > 1e-6) {
            double lvl = pm_[SUB_LEVEL] * pm_[SUB_LEVEL] * 0.3;
            if (lvl > 1e-6) {
                double sf = 440 * std::pow(2.0, (v.pitch + bend_ + p_[SUB_OCT] * 12 + mPitch * 12 - 69) / 12.0);
                double inc1 = sf / sr_;
                if (inc1 > 0 && inc1 < 0.45) {
                    // Finding 7: ramp the sub increment across the chunk so glide /
                    // pitch modulation is staircase-free on the sub too.
                    double inc0 = (v.subIncPrev > 0 && v.subIncPrev < 0.45) ? v.subIncPrev : inc1;
                    double dInc = (inc1 - inc0) / n;
                    double ph = v.subPhase;
                    const int shape = (int)p_[SUB_SHAPE];
                    // Finding J2: SHAPE used to swap waveform mid-cycle. Render
                    // both shapes for one fade and mix them equal-power instead.
                    if (v.subShapePrev >= 0 && shape != v.subShapePrev) {
                        v.subShapeOld = v.subShapePrev;
                        v.subXfRemain = v.subXfLen = xfSamples();
                    }
                    v.subShapePrev = shape;
                    const int shapeOld = v.subShapeOld;
                    const bool fade = v.subXfRemain > 0 && shapeOld >= 0;
                    double gN = 1, gO = 0, dGN = 0, dGO = 0;
                    if (fade) {
                        const double t0 = 1.0 - (double)v.subXfRemain / (double)v.subXfLen;
                        const double t1 = std::min(1.0, 1.0 - (double)std::max(0, v.subXfRemain - n) / (double)v.subXfLen);
                        gN = std::sin(t0 * PI * 0.5); gO = std::cos(t0 * PI * 0.5);
                        dGN = (std::sin(t1 * PI * 0.5) - gN) / n;
                        dGO = (std::cos(t1 * PI * 0.5) - gO) / n;
                    }
                    // Band-limited square table read + precomputed 2048-point sine LUT.
                    const float* sqTbl = subSquareTable();
                    const double* sinTbl = subSineTable();
                    const SubSquareMip sqMip = subSquareMip(std::max(inc0, inc1));
                    auto sqr = [&](double ph_) { return subSquareRead(sqTbl, sqMip, ph_) * 0.7; };
                    double onG = v.subOnSm;
                    const double step = onRampStep_;
                    for (int i = 0; i < n; i++) {
                        if (onG < subOnTarget) onG = std::min(subOnTarget, onG + step);
                        else if (onG > subOnTarget) onG = std::max(subOnTarget, onG - step);
                        double inc = inc0 + dInc * i;
                        double s = shape == 1 ? sqr(ph) : subSineRead(sinTbl, ph);
                        if (fade) {
                            const double sOld = shapeOld == 1 ? sqr(ph) : subSineRead(sinTbl, ph);
                            s = s * (gN + dGN * i) + sOld * (gO + dGO * i);
                        }
                        float o = (float)(s * lvl * onG);
                        tmpL_[i] += o; tmpR_[i] += o;
                        ph += inc; if (ph >= 1.0) ph -= 1.0;
                    }
                    v.subOnSm = onG;
                    if (fade) v.subXfRemain = std::max(0, v.subXfRemain - n);
                    v.subPhase = ph;
                    v.subIncPrev = inc1;
                } else {
                    v.subIncPrev = -1;
                    v.subOnSm = subOnTarget;
                }
            } else {
                v.subOnSm = subOnTarget;
            }
        }
    }

    // noise (3 ms click-free NOISE_ON fade + calibrated Kellet pink noise)
    {
        const double noiseOnTarget = p_[NOISE_ON] > 0.5 ? 1.0 : 0.0;
        if (v.noiseOnSm < 0.0) v.noiseOnSm = noiseOnTarget;
        if (noiseOnTarget > 0.5 || v.noiseOnSm > 1e-6) {
            double lvl = pm_[NOISE_LEVEL] * pm_[NOISE_LEVEL] * 0.35;
            if (lvl > 1e-6) {
                double onG = v.noiseOnSm;
                const double step = onRampStep_;
                if ((int)p_[NOISE_TYPE] == 1) {
                    double* b = v.pb;
                    const double pinkScale = pinkOutScale_;
                    // Kellet pink filter with sr-mapped poles/gains and
                    // calibrated output scale (identical at 48 kHz).
                    for (int i = 0; i < n; i++) {
                        if (onG < noiseOnTarget) onG = std::min(noiseOnTarget, onG + step);
                        else if (onG > noiseOnTarget) onG = std::max(noiseOnTarget, onG - step);
                        double w = rng_.next() * 2 - 1;
                        b[0] = pinkP_[0] * b[0] + w * pinkG_[0];
                        b[1] = pinkP_[1] * b[1] + w * pinkG_[1];
                        b[2] = pinkP_[2] * b[2] + w * pinkG_[2];
                        b[3] = pinkP_[3] * b[3] + w * pinkG_[3];
                        b[4] = pinkP_[4] * b[4] + w * pinkG_[4];
                        b[5] = -pinkP_[5] * b[5] - w * pinkG_[5];
                        double pink = (b[0] + b[1] + b[2] + b[3] + b[4] + b[5] + b[6] + w * 0.5362) * pinkScale;
                        b[6] = w * 0.115926;
                        float o = (float)(pink * lvl * onG);
                        tmpL_[i] += o; tmpR_[i] += o;
                    }
                    for (int j = 0; j < 7; j++) b[j] = flushState(b[j]);
                } else {
                    for (int i = 0; i < n; i++) {
                        if (onG < noiseOnTarget) onG = std::min(noiseOnTarget, onG + step);
                        else if (onG > noiseOnTarget) onG = std::max(noiseOnTarget, onG - step);
                        float o = (float)((rng_.next() * 2 - 1) * lvl * onG);
                        tmpL_[i] += o; tmpR_[i] += o;
                    }
                }
                v.noiseOnSm = onG;
            } else {
                v.noiseOnSm = noiseOnTarget;
            }
        }
    }

    // ---- per-voice filters with routing ----
    bool f1on = p_[(size_t)paramIndex(FILTER1_BASE, FLT_ON)] > 0.5;
    bool f2on = p_[(size_t)paramIndex(FILTER2_BASE, FLT_ON)] > 0.5;
    const int ft1 = (int)p_[(size_t)paramIndex(FILTER1_BASE, FLT_TYPE)];
    const int ft2 = (int)p_[(size_t)paramIndex(FILTER2_BASE, FLT_TYPE)];
    // Finding J2: a filter TYPE, ROUTE or ON change re-plumbs the whole section
    // (a route change even swaps which scratch buffer is the output) and used to
    // land in one sample. Freeze both cores and the old topology, then render
    // the section twice for one 3 ms fade and mix the two equal-power. The
    // frozen pass runs with writeComb == false so it shares the comb lines.
    if (v.fHave && (route != v.fRoute || f1on != v.fOn1 || f2on != v.fOn2
                    || ft1 != v.f1.c.ftype || ft2 != v.f2.c.ftype)) {
        v.f1.old = v.f1.c; v.f2.old = v.f2.c;
        v.oRoute = v.fRoute; v.oOn1 = v.fOn1; v.oOn2 = v.fOn2;
        v.fXfRemain = v.fXfLen = xfSamples();
    }
    v.fRoute = route; v.fOn1 = f1on; v.fOn2 = f2on; v.fHave = true;

    if (f1on) setupFilter(v.f1.c, FILTER1_BASE, v, e2,
                          modAccum[(size_t)paramIndex(FILTER1_BASE, FLT_CUTOFF)], pm_, n);
    if (f2on) setupFilter(v.f2.c, FILTER2_BASE, v, e2,
                          modAccum[(size_t)paramIndex(FILTER2_BASE, FLT_CUTOFF)], pm_, n);

    float* oL; float* oR;
    if (v.fXfRemain > 0) {
        // Old first: it reads tmpL_/bL_, which the mix below may overwrite.
        float* pL; float* pR;
        runFilterSection(v, v.f1.old, v.f2.old, v.oRoute, v.oOn1, v.oOn2, false,
                         g1L_, g1R_, g2L_, g2R_, pL, pR, n);
        runFilterSection(v, v.f1.c, v.f2.c, route, f1on, f2on, true,
                         f1L_, f1R_, f2L_, f2R_, oL, oR, n);
        const double t0 = 1.0 - (double)v.fXfRemain / (double)v.fXfLen;
        const double t1 = std::min(1.0, 1.0 - (double)std::max(0, v.fXfRemain - n) / (double)v.fXfLen);
        const double gN0 = std::sin(t0 * PI * 0.5), gO0 = std::cos(t0 * PI * 0.5);
        const double dN = (std::sin(t1 * PI * 0.5) - gN0) / n;
        const double dO = (std::cos(t1 * PI * 0.5) - gO0) / n;
        // Both topologies silent (all filters off on each side): the two passes
        // alias the same buffer and mixing would just scale it by gN + gO.
        if (pL != oL) {
            for (int i = 0; i < n; i++) {
                const double gN = gN0 + dN * i, gO = gO0 + dO * i;
                oL[i] = (float)(oL[i] * gN + pL[i] * gO);
                oR[i] = (float)(oR[i] * gN + pR[i] * gO);
            }
        }
        v.fXfRemain = std::max(0, v.fXfRemain - n);
    } else {
        runFilterSection(v, v.f1.c, v.f2.c, route, f1on, f2on, true,
                         f1L_, f1R_, f2L_, f2R_, oL, oR, n);
    }

    // AMP-mod factor ramps from the previous chunk's value (Finding 7); the DC
    // blocker pole and amp/vel slew coefficients are cached in prepare().
    double ampFactor = std::min(2.0, std::max(0.0, 1 + mAmp));
    double af0 = v.ampFacPrev >= 0 ? v.ampFacPrev : ampFactor;
    double dAf = (ampFactor - af0) / n;
    const double slewK = slewK_;
    const double velK = velK_;
    if (v.velSm < 0) v.velSm = v.velGain;
    for (int i = 0; i < n; i++) {
        double sl = oL[i], sr = oR[i];
        double yL = sl - v.dcxL + dcR_ * v.dcyL;
        double yR = sr - v.dcxR + dcR_ * v.dcyR;
        v.dcxL = sl; v.dcyL = yL;
        v.dcxR = sr; v.dcyR = yR;
        v.ampSm += (v.ampEnv.process() - v.ampSm) * slewK;
        v.velSm += (v.velGain - v.velSm) * velK;
        double amp = v.ampSm * v.velSm * (af0 + dAf * i);
        L[i] += (float)(yL * amp);
        R[i] += (float)(yR * amp);
    }
    v.dcyL = flushState(v.dcyL);
    v.dcyR = flushState(v.dcyR);
    v.ampSm = flushState(v.ampSm);
    v.ampFacPrev = ampFactor;

    // LFO RATE routes scale the rate (free or synced) by 2^(x*D), like any Log param.
    auto rateMul = [&](int base) {
        const double x = modAccum_[base + LFO_RATE];
        return exactlyZero(x) ? 1.0 : std::pow(2.0, x * 5.0);
    };
    v.lfo1.advance(lfoHz(LFO1_BASE) * rateMul(LFO1_BASE), n, sr_, os1);
    v.lfo2.advance(lfoHz(LFO2_BASE) * rateMul(LFO2_BASE), n, sr_, os2);
    v.lfo3.advance(lfoHz(LFO3_BASE) * rateMul(LFO3_BASE), n, sr_, os3);
    v.lfo4.advance(lfoHz(LFO4_BASE) * rateMul(LFO4_BASE), n, sr_, os4);
    v.modEnv.processBlock(n);
    v.modEnv2.processBlock(n);
}

void Engine::renderBlock(float* L, float* R, int n, double ppqChunk) noexcept {
    std::fill(L, L + n, 0.0f);
    std::fill(R, R + n, 0.0f);

    // Update the global (free-run / transport-locked) LFOs before voices read them.
    // gRate_: the LFO RATE route of each free-running LFO (updateGlobalMods).
    updateGlobalLfo(gLfo1_, LFO1_BASE, ppqChunk, n, gRate_[0]);
    updateGlobalLfo(gLfo2_, LFO2_BASE, ppqChunk, n, gRate_[1]);
    updateGlobalLfo(gLfo3_, LFO3_BASE, ppqChunk, n, gRate_[2]);
    updateGlobalLfo(gLfo4_, LFO4_BASE, ppqChunk, n, gRate_[3]);

    // Finding J2: an LFO SHAPE change jumps the modulation value. Start a fade
    // so lfoShapeValue() glides from the old shape to the new one instead.
    static const int lfoBase[4] = {LFO1_BASE, LFO2_BASE, LFO3_BASE, LFO4_BASE};
    for (int i = 0; i < 4; i++) {
        if (lfoXfRemain_[i] > 0) continue;          // a fade owns lfoShapePrev_
        const int shape = (int)p_[slot(lfoBase[i] + LFO_SHAPE)];
        if (lfoShapePrev_[i] >= 0 && shape != lfoShapePrev_[i])
            lfoXfRemain_[i] = lfoXfLen_[i] = xfSamples();   // prev = the old shape
        else
            lfoShapePrev_[i] = shape;
    }

    int act = 0;
    bool vizSet = false;
    for (auto& v : voices_) {
        if (!v.active() && v.hasPending) {
            v.hasPending = false;
            v.noteOn(v.pendNote, v.pendVel, v.pendStart, clock_++, rng_, modRng_,
                     phaseRand(OSCA_WARP, OSCA_BASE), phaseRand(OSCB_WARP, OSCB_BASE));
        }
        if (!v.active()) {
            v.oA.tableOwner.reset(); v.oB.tableOwner.reset();
            v.oldA.tableOwner.reset(); v.oldB.tableOwner.reset();
            v.oA.data = v.oB.data = v.oldA.data = v.oldB.data = nullptr;
            continue;
        }
        renderVoice(v, L, R, n);
        // Prefer held voices for the POS viz, like the worklet's `if (v.gate ||
        // !viz)`: release tails must not yank the indicator off the held note.
        // The live-mod snapshot rides the same selection so the knob dots and
        // the wavetable highlight always describe the same voice.
        if (v.gate || !vizSet) { vizA = v.oA.posSm; vizB = v.oB.posSm; vizCut[0] = v.f1.c.cutSm; vizCut[1] = v.f2.c.cutSm; vizSet = true; snapshotVizMod(); }
        act++;
    }
    vizActive = act;
    updateGlobalMods(act);
    if (act == 0) { vizCut[0] = vizCut[1] = -1; vizA = -1; vizB = -1; vizModAny = false; } // idle -> hide indicators
    for (int i = 0; i < 4; i++) {
        if (lfoXfRemain_[i] <= 0) continue;
        lfoXfRemain_[i] = std::max(0, lfoXfRemain_[i] - n);
        if (lfoXfRemain_[i] == 0)                   // fade done: adopt the new shape
            lfoShapePrev_[i] = (int)p_[slot(lfoBase[i] + LFO_SHAPE)];
    }
}

// Copy the just-rendered voice's per-destination route sums (modAccum_, still
// valid right after its renderVoice) into the vizMod snapshot the processor
// publishes. Globals (PITCH/AMP/PAN, negative sentinels) have no owning knob.
void Engine::snapshotVizMod() noexcept {
    for (int d = 1; d < NUM_MOD_DESTS; d++) {
        const int t = dstTarget(d);
        vizMod[d] = t >= 0 ? modAccum_[t] : 0.0;
    }
    vizModAny = modAnyRoute_;
    std::copy(srcs_, srcs_ + NUM_MOD_SOURCES, vizSrcs_); // the sources of the same voice, for updateGlobalMods
}

void Engine::render(float* L, float* R, int n) noexcept {
    // Snapshot the published table set once for the whole call (Finding 2):
    // every raw pointer setupOsc caches stays valid for the block even if the
    // message thread publishes a new set mid-render, because that thread only
    // frees a retired set once this render has returned (finding J3).
    // Finding J3: bump the epoch BEFORE loading the published pointer so a
    // concurrent setTables either sees this render in flight (and defers the
    // free) or publishes before this load (and we take the new set).
    rendering_.store(true, std::memory_order_seq_cst);
    beginParamRamp();               // target-change ramp on the sample clock
    renderEpoch_.fetch_add(1, std::memory_order_seq_cst);
    curTables_ = tablesPub_.load(std::memory_order_seq_cst);
    // Sequencer clocking. The host-locked path derives absolute 16ths from the
    // playhead ppq (sample-accurate splits at each due step); the internal path
    // counts real samples so the clock never drifts (worklet parity). Chunks
    // are additionally cut at the pending gate-off so it lands on its sample.
    // Hosted clip mode owns the transport exclusively: it suppresses both the
    // host-transport-locked and internal-clock seq firing below so the
    // standalone sequencer and the hosted clip can never double-fire.
    const bool hostRun = seqHostPlaying_ && !hostClipMode_;
    double ppqPerSample = 0, samplesPerPpq = 0;
    if (hostRun) {
        ppqPerSample = seqHostBpm_ / 60.0 / sr_;
        samplesPerPpq = 1.0 / ppqPerSample;
        if (!seqHostSynced_) seqHostResync();
    }
    const double beatsPerSample = (bpm_ / 60.0) / sr_;
    // Virtual transport: while the internal sequencer plays without a host
    // transport, synced LFOs phase-lock to the sequencer clock — the web
    // build's transportBeats follows seq.bpm the same way.
    const double seqBeatsPerSample = (seqEffectiveBpm() / 60.0) / sr_;
    const bool internalRun = seqPlaying_ && !hostRun && !hostClipMode_;
    const bool hostPlayingFlag = playing_;
    // Synced LFOs treat the seq as transport; hosted (SQ-4) the conductor's
    // shared anchor is the transport, so they phase-lock there too.
    if (internalRun || hostClipMode_) playing_ = true;

    int off = 0;
    while (off < n) {
        int run = std::min(128, n - off);
        if (hostRun) {
            // Fire every step due at/before off; split the run at the next one.
            for (;;) {
                const long fireAt = (long)std::ceil(
                    (seqHostStepPpq(seqHostNextK_) - seqHostPpq_) * samplesPerPpq - 1e-9);
                if (fireAt <= off) { seqFireHostStep(seqHostNextK_++); continue; }
                if (fireAt - off < run) run = (int)(fireAt - off);
                break;
            }
        } else if (internalRun) {
            if (seqToNext_ <= 0) seqFire();
            run = std::min(run, std::max(1, (int)std::ceil(seqToNext_)));
        } else if (hostClipMode_) {
            // At most one fire per quantum (ClipHost contract); a Stop event
            // means the clip transport just gated the seq voice off (docs
            // §6 rule 3 — sequencer notes only, never panic(): live MIDI
            // notes must survive). onSwap ends the OUTGOING clip's sounding
            // note before the new clip's entry-step fire, in the same block
            // (docs §6 rule 4: old gate-off before new trigger).
            const size_t evBefore = clipHost_.events.size();
            clipHost_.tick(
                hostFrame_, run,
                [&](int abs) { clipFireAt(abs); },
                [&](bool wasPlaying) { autoPlayer_.swap(); if (wasPlaying) seqGateOff(); });
            for (size_t i = evBefore; i < clipHost_.events.size(); i++)
                if (clipHost_.events[i].t == HostEvent::T::Stop) seqGateOff();
        }
        if (hostClipMode_) tickAutomation();
        else {
            const bool running=hostRun || internalRun;
            if (running && !sequenceAutoRunning_) autoPlayer_.update(sequenceAuto_.get(),false);
            if (!running && sequenceAutoRunning_)
                autoPlayer_.stopPlaying([&](int id,float v){ writeAutomation(id,v); },autoFxDirty_);
            sequenceAutoRunning_=running;
            if (running) {
                const double bpm=seqEffectiveBpm();
                const double frame=hostRun ? (seqHostPpq_+off*ppqPerSample)*60/bpm*sr_ : seqSongPos_;
                autoPlayer_.tick(frame,0,bpm,sr_,p_,[&](int id,float v){ writeAutomation(id,v); },autoFxDirty_);
            }
        }
        // Split the run at the next pending note-off so each off lands on its
        // exact sample (worklet seqOffQueue countdown; native is sample-accurate).
        const double earliestOff = seqEarliestOff();
        if (earliestOff >= 0)
            run = std::min(run, std::max(1, (int)std::ceil(earliestOff)));
        for (int i = 0; i < seqOnCount_; ++i) run = std::min(run, std::max(1, (int)std::ceil(seqOn_[i].remaining)));

        // Hosted, hostFrame_ is this chunk's absolute start frame (advanced
        // per chunk below), and the anchor is beat zero — the same timebase
        // the web worklet derives its hosted ppq from.
        const double chunkPpq = hostRun    ? seqHostPpq_ + off * ppqPerSample
                              : internalRun ? seqSongPos_ * seqBeatsPerSample
                              : hostClipMode_ ? std::max(0.0, hostFrame_ - hostAnchor_) * beatsPerSample
                                            : ppq_ + off * beatsPerSample;
        smoothParams(run);              // finding J1: automation, per chunk
        renderBlock(L + off, R + off, run, chunkPpq);

        if (internalRun) {
            seqToNext_ -= run;
            seqSongPos_ += run;
        }
        if (hostClipMode_) hostFrame_ += run;
        // Drain the per-note off queue: decrement every pending off, fire
        // noteOff for those due, compact the survivors (no alloc).
        if (seqOffCount_ > 0) {
            int w = 0;
            for (int i = 0; i < seqOffCount_; ++i) {
                seqOff_[i].remaining -= run;
                if (seqOff_[i].remaining <= 0.0) noteOff(seqOff_[i].note);
                else seqOff_[w++] = seqOff_[i];
            }
            seqOffCount_ = w;
            seqLastNote_ = w > 0 ? seqOff_[w - 1].note : -1;
        }
        if (seqOnCount_ > 0) {
            int w = 0;
            for (int i = 0; i < seqOnCount_; ++i) {
                auto e = seqOn_[i];
                e.remaining -= run;
                if (e.remaining <= 0.0) { noteOn(e.note, e.vel); seqScheduleOff(e.note, e.off); }
                else seqOn_[w++] = e;
            }
            seqOnCount_ = w;
        }
        off += run;
    }
    playing_ = hostPlayingFlag;
    if (hostRun) {
        seqHostEndPpq_ = seqHostPpq_ + n * ppqPerSample;
        seqHostPpq_ = seqHostEndPpq_;
    }
    // A processor can split one host block at MIDI events or scratch limits.
    // The next render continues at this segment's end until the next host
    // position replaces it (including explicit seeks/loops).
    if (playing_) ppq_ += n * beatsPerSample;
    rendering_.store(false, std::memory_order_seq_cst);
}

} // namespace fable
