// Line-faithful port of src/drum/engine/worklet-drum.js (the lockstep
// reference). Section comments cite the source lines. Two deliberate
// deviations from the JS: Math.random() becomes the engine's seeded
// xorshift Rng (deterministic tests), and output goes to 5 stereo buses
// selected by each pad's OUT param instead of one worklet output.
#include "DrumEngine.h"
#include "OneShotSamples.gen.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fable {

// Keep the DSP portable across compilers: MSVC does not provide the
// non-standard M_PI/M_LN2 macros unless an opt-in compatibility define is set.
// (Re-applying 703ac99, which a later rewrite of this file dropped — it broke
// the v0.6 Windows release build.)
constexpr double kPi = 3.141592653589793238462643383279502884;
constexpr double kLn2 = 0.693147180559945309417232121458176568;

// js:23-26 — log-cosh for the ADAA drive antiderivative
static inline double lcosh(double z) {
    double a = std::fabs(z);
    return a + std::log1p(std::exp(-2.0 * a)) - kLn2;
}

static constexpr double DR_ADAA_FADE_WIDTH = 0.1;

static inline double clampd(double v, double lo, double hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline double drumFlushDenormal(double x) noexcept {
    return std::fabs(x) < 1.0e-30 ? 0.0 : x;
}

static bool sameRhythm(const DrumRhythm& a, const DrumRhythm& b) {
    if (a.v != b.v) return false;
    for (int i = 0; i < DR_RHYTHM_LANES; ++i) {
        const auto& x = a.lanes[(size_t)i];
        const auto& y = b.lanes[(size_t)i];
        if (x.enabled != y.enabled || x.sourceBar != y.sourceBar || x.steps != y.steps
            || x.rotation != y.rotation || x.mode != y.mode || x.cycleBeats != y.cycleBeats
            || x.micro != y.micro || x.delayMs != y.delayMs || x.stepDelayMs != y.stepDelayMs)
            return false;
    }
    return true;
}

// Finding 6: chunk-invariant smoothers (see Engine.cpp for the derivation).
// DR-1's pos smoothing legacy cadence was 0.35 per 16-sample sub-block; cutoff
// was 0.5 per 128-sample chunk, both at 48 kHz.
static const double DR_POS_TAU = 16.0 / (48000.0 * 0.4307829160924542);
static const double DR_CUT_TAU = 128.0 / (48000.0 * kLn2);
static inline double smoothCoef(int n, double tauSr) { return 1 - std::exp(-(double)n / tauSr); }

// Finding D3: decay-curve normalisation constants (see ampEnv).
static const double kExpEnd  = std::exp(-4.5);
static const double kExpNorm = 1.0 / (1.0 - kExpEnd);

// Finding D4: edge fade for the sample layer, in output seconds. Long enough
// to remove the click of a mid-sample START/END or the reverse stop, short
// enough to leave a transient attack intact.
static const double DR_SAMPLE_FADE = 0.0015;

// Crossfade time for a discrete switch — the filter type (FilterState::svfOld),
// the oscillator table/unison and the sample slot (Finding J2) all use it.
static const double DR_SWITCH_FADE = 0.003;

// Equal-power weight for a switch crossfade `i` samples into a run with `left`
// samples of fade still to go out of `len`. Returns cos for the outgoing side
// and sin for the incoming one, so the two always sum to unit power.
static inline void switchWeights(int left, int i, int len, double& wOut, double& wIn) {
    const double prog = clampd(1.0 - (double)(left - i) / (double)len, 0.0, 1.0);
    const double a = prog * kPi * 0.5;
    wOut = std::cos(a);
    wIn = std::sin(a);
}

// ---------------- Finding J1: host-automation smoothing ----------------
// The plan: which per-pad fields get a smoother, and which of those live in a
// genuinely logarithmic unit. TUNE/FINE/PENV AMT are semitones/cents and the
// compressor's THR/GAIN are dB, so a linear ramp there IS a log-domain ramp;
// only CUTOFF (Hz), RING FREQ (Hz) and DELAY TIME (s) need the geometric path.
// Everything absent from this list is a selector, a routing field or a
// sequencer field and passes straight through.
struct DrumSmoothPlan {
    int  n = 0;
    int  id[DR_NSMOOTH]{};
    bool logDomain[DR_NSMOOTH]{};
    int  slotOfField[DPAD_NFIELDS];   // -1 when the field is not smoothed
    int  slotOfGroupFx[DPAD_NFIELDS - DP_FXDRIVE_ON]; // -1 when not smoothed
    int  masterVolSlot = -1;
};

static const DrumSmoothPlan& drumSmoothPlan() noexcept {
    static const DrumSmoothPlan plan = [] {
        struct Entry { int field; bool log; };
        static const Entry fields[DR_NSMOOTH_FIELDS] = {
            {DP_OSCA_POS, false}, {DP_OSCA_TUNE, false}, {DP_OSCA_FINE, false},
            {DP_OSCA_DETUNE, false}, {DP_OSCA_LEVEL, false},
            {DP_OSCB_POS, false}, {DP_OSCB_TUNE, false}, {DP_OSCB_FINE, false},
            {DP_OSCB_DETUNE, false}, {DP_OSCB_LEVEL, false},
            {DP_NOISE_COLOR, false}, {DP_NOISE_LEVEL, false},
            {DP_RING_FREQ, true}, {DP_RING_MIX, false},
            {DP_PENV_AMT, false}, {DP_PENV_DEC, false},
            {DP_AENV_ATT, false}, {DP_AENV_HOLD, false}, {DP_AENV_DEC, false},
            {DP_AENV_CURVE, false},
            {DP_FLT_CUT, true}, {DP_FLT_RES, false}, {DP_FLT_DRIVE, false},
            {DP_MOD1_AMT, false}, {DP_MOD2_AMT, false},
            {DP_MOD3_AMT, false}, {DP_MOD4_AMT, false},
            {DP_MODENV_DEC, false},
            {DP_LVL, false}, {DP_PAN, false}, {DP_V2L, false}, {DP_V2M, false},
            {DP_FXDRIVE_AMT, false}, {DP_FXDRIVE_MIX, false},
            {DP_FXCOMP_THR, false}, {DP_FXCOMP_GAIN, false},
            {DP_FXCHORUS_RATE, false}, {DP_FXCHORUS_DEPTH, false}, {DP_FXCHORUS_MIX, false},
            {DP_FXDELAY_TIME, true}, {DP_FXDELAY_FB, false}, {DP_FXDELAY_MIX, false},
            {DP_FXREVERB_SIZE, false}, {DP_FXREVERB_MIX, false},
        };
        static const Entry groupFields[DR_NSMOOTH_GROUP_FX] = {
            {DP_FXDRIVE_AMT, false}, {DP_FXDRIVE_MIX, false}, {DP_FXDRIVE_TONE, false},
            {DP_FXCOMP_THR, false}, {DP_FXCOMP_GAIN, false},
            {DP_FXCOMP_ATT, false}, {DP_FXCOMP_REL, false}, {DP_FXCOMP_RATIO, false}, {DP_FXCOMP_SCHP, true},
            {DP_FXCHORUS_RATE, false}, {DP_FXCHORUS_DEPTH, false}, {DP_FXCHORUS_MIX, false},
            {DP_FXDELAY_TIME, true}, {DP_FXDELAY_FB, false}, {DP_FXDELAY_MIX, false},
            {DP_FXREVERB_SIZE, false}, {DP_FXREVERB_MIX, false},
            {DP_FXOTT_DEPTH, false}, {DP_FXOTT_TIME, false}, {DP_FXOTT_UP, false}, {DP_FXOTT_DOWN, false},
            {DP_FXEQ_LOW, false}, {DP_FXEQ_MID, false}, {DP_FXEQ_MFREQ, true}, {DP_FXEQ_HIGH, false},
            {DP_FXEQLFREQ, true}, {DP_FXEQM2FREQ, true}, {DP_FXEQHFREQ, true}, {DP_FXEQMID2, false},
            {DP_FXEQLQ, false}, {DP_FXEQMQ, false}, {DP_FXEQM2Q, false}, {DP_FXEQHQ, false},
        };
        DrumSmoothPlan pl;
        for (int f = 0; f < DPAD_NFIELDS; f++) pl.slotOfField[f] = -1;
        for (int k = 0; k < DR_NSMOOTH_FIELDS; k++) pl.slotOfField[fields[k].field] = k;
        for (int f = 0; f < DPAD_NFIELDS - DP_FXDRIVE_ON; f++) pl.slotOfGroupFx[f] = -1;
        // Pad-major order keeps a pad's smoothers adjacent in cache.
        for (int pad = 0; pad < DR_NPADS; pad++)
            for (int k = 0; k < DR_NSMOOTH_FIELDS; k++) {
                pl.id[pl.n] = dpid(pad, fields[k].field);
                pl.logDomain[pl.n] = fields[k].log;
                pl.n++;
            }
        pl.masterVolSlot = pl.n;
        pl.id[pl.n] = DG_MASTER_VOLUME;
        pl.logDomain[pl.n] = false;
        pl.n++;
        for (int k = 0; k < DR_NSMOOTH_GROUP_FX; k++) {
            pl.slotOfGroupFx[groupFields[k].field - DP_FXDRIVE_ON] = pl.n;
            pl.id[pl.n] = dgfx(groupFields[k].field);
            pl.logDomain[pl.n] = groupFields[k].log;
            pl.n++;
        }
        return pl;
    }();
    return plan;
}

void DrumEngine::snapSmoothers() noexcept {
    const auto& pl = drumSmoothPlan();
    ps_ = p_;
    for (int k = 0; k < pl.n; k++) {
        const float v = p_[(size_t)pl.id[k]];
        smCur_[k] = smFrom_[k] = smTarget_[k] = v;
    }
    rampLen_ = 1;
    rampPos_ = 1;
}

void DrumEngine::snapSmoother(int id) noexcept {
    if (id < 0 || id >= DR_NUM_PARAMS) return;
    const auto& pl = drumSmoothPlan();
    ps_[(size_t)id] = p_[(size_t)id];
    int k = -1;
    if (id == DG_MASTER_VOLUME) {
        k = pl.masterVolSlot;
    } else if (id < DR_NPADS * DPAD_NFIELDS) {
        const int slot = pl.slotOfField[id % DPAD_NFIELDS];
        if (slot >= 0) k = (id / DPAD_NFIELDS) * DR_NSMOOTH_FIELDS + slot;
    } else if (id >= DG_FX_BASE && id < DR_NUM_PARAMS) {
        k = pl.slotOfGroupFx[id - DG_FX_BASE];
    }
    if (k >= 0) {
        const float v = p_[(size_t)id];
        smCur_[k] = smFrom_[k] = smTarget_[k] = v;
    }
}

// Once per render() call: everything unsmoothed passes through as-is, and
// whenever any smoothed target changes, arm a fixed-time ramp (DR_PARAM_RAMP_SEC)
// independent of host block size or MIDI fragmentation.
void DrumEngine::beginBlockParams() noexcept {
    const auto& pl = drumSmoothPlan();
    ps_ = p_;
    bool changed = false;
    for (int k = 0; k < pl.n; k++) {
        const int id = pl.id[k];
        if (!autoPlayer_.isHeld(id) && !std::equal_to<float>{}(p_[(size_t)id], smTarget_[k]))
            changed = true;
        ps_[(size_t)id] = smCur_[k];
    }
    if (changed) {
        for (int k = 0; k < pl.n; k++) {
            smFrom_[k] = smCur_[k];
            smTarget_[k] = p_[(size_t)pl.id[k]];
        }
        rampLen_ = std::max(1, (int)std::lround(DR_PARAM_RAMP_SEC * sr_));
        rampPos_ = 0;
    }
}

// One <=128-sample chunk of the fixed-time ramp.
void DrumEngine::advanceSmoothers(int n) noexcept {
    const auto& pl = drumSmoothPlan();
    if (rampPos_ < rampLen_)
        rampPos_ = std::min(rampPos_ + n, rampLen_);
    const bool atEnd = rampPos_ >= rampLen_;
    const double u = rampLen_ > 0 ? (double)rampPos_ / (double)rampLen_ : 1.0;
    for (int k = 0; k < pl.n; k++) {
        const int id = pl.id[k];
        const float t = p_[(size_t)id];
        if (autoPlayer_.isHeld(id)) {
            smCur_[k] = smFrom_[k] = smTarget_[k] = ps_[(size_t)id] = t;
            continue;
        }
        const float f = smFrom_[k];
        if (std::equal_to<float>{}(t, f) && std::equal_to<float>{}(smCur_[k], t)) continue;     // idle: no work
        float c;
        if (atEnd || !std::isfinite((double)t) || !std::isfinite((double)f)) {
            c = t;
        } else if (pl.logDomain[k] && f > 1.0e-6f && t > 1.0e-6f) {
            const double lf = std::log((double)f);
            const double lt = std::log((double)t);
            c = (float)std::exp(lf + (lt - lf) * u);
        } else {
            c = (float)((double)f + ((double)t - (double)f) * u);
        }
        smCur_[k] = c;
        ps_[(size_t)id] = c;
    }
}

// Finding 10: cubic Hermite (Catmull-Rom) table read, indices pre-wrapped.
static inline double rdH(const float* d, int off, int im1, int i0, int i1, int i2, double f) {
    const double ym1 = d[off + im1], y0 = d[off + i0], y1 = d[off + i1], y2 = d[off + i2];
    const double c1 = 0.5 * (y1 - ym1);
    const double c2 = ym1 - 2.5 * y0 + 2.0 * y1 - 0.5 * y2;
    const double c3 = 0.5 * (y2 - ym1) + 1.5 * (y0 - y1);
    return ((c3 * f + c2) * f + c1) * f + y0;
}

// ---- PadVoice::trigger (js:61-69) — resets exactly the same state ----
void DrumEngine::PadVoice::trigger(double v, double rnd) noexcept {
    active = true; choking = false;
    vel = v; rand = rnd;
    t = 0; ampLevel = 0;
    oA.posSm = -1; oA.havePrev = false; oA.pData = nullptr;
    oAxLeft = 0;                                   // Finding J2
    oAOwner.reset(); oAxOwner.reset();
    oA.data = oAx.data = nullptr;
    oA.table = oAx.table = nullptr;
    oA.tableIdx = -1;
    oA.phaseNeedsInit = false;
    sample.pos = -1; sample.index = -1; sample.done = false;
    sample.pStep = 0; sample.havePrev = false;
    sample.xfIndex = -1; sample.xfLeft = 0; sample.xfDone = true;
    std::fill(std::begin(f.svf), std::end(f.svf), 0.0);
    f.cutSm = 0; f.cutLogSm = 0; f.cutLogTarget = 0; f.cutLogPrev = 0; f.haveCutPrev = false;
    f.k1Prev = -1;
    f.onPrev = false; f.hasOnPrev = false; f.onXfLeft = 0;
    f.osL.reset(); f.osR.reset(); f.adaaMix = 0;
    std::fill(std::begin(f.svfOld), std::end(f.svfOld), 0.0);
    f.pFtype = -1; f.xfLeft = 0;
    noiseY = 0; ringPhase = 0.25;
    dcxL = dcxR = dcyL = dcyR = 0;
    lgPrev = -1;
}

// prepare() contract (Finding 11): kill every pad voice so nothing computed at
// the old rate survives (a trigger resets all recursive pad state anyway), and
// remap the 48 kHz-reference DC pole to the new rate (Finding 9).
void DrumEngine::prepare(double sampleRate) {
    clearAutomation();
    autoPlayer_.prepare();
    if (!sequenceAuto_) sequenceAuto_ = std::make_unique<AutoBank>();
    sr_ = sampleRate;
    rng_ = Rng{};
    dcR_ = std::pow(DR_DC_R, 48000.0 / sr_);
    chokeCoef_ = 1.0 - std::exp(-1.0 / (DR_CHOKE_TAU * sr_));   // Finding D9
    snapSmoothers();                 // Finding J1: no stale ramp survives a re-prepare
    for (auto& row : fxSeen_) std::fill(std::begin(row), std::end(row), -1.0e30f);
    std::fill(groupFxSeen_.begin(), groupFxSeen_.end(), -1.0e30f);
    // Pad inserts use the shared per-bus reverbs_, so skip allocating unused
    // per-pad Freeverb buffers (~2.5-5 MB saved across 16 pads).
    for (auto& fx : padFx_) fx.prepare(sampleRate, false);
    for (auto& fx : groupFx_) fx.prepare(sampleRate, true);
    for (auto& rv : reverbs_) rv.prepare(sampleRate);
    for (auto& b : busOut_) b.prepare(sampleRate);
    for (auto& d : padKeyDlyL_) d.prepare(kDriveLatency + 4);
    for (auto& d : padKeyDlyR_) d.prepare(kDriveLatency + 4);
    // Finding D9: the one-shot bank is a function-local static that render()
    // used to touch first — its first-use construction would allocate on the
    // audio thread. Build it here instead.
    (void)drumSmoothPlan(); // pre-warm static smooth plan off audio thread (RTSan)
    (void)drumOneShots();
    // Finding D9: sequencer/clip timing state is computed in samples, so it
    // must not survive a rate change. samplesToNext_ = 0 refires the next step
    // immediately at the new rate; the host lock and the clip host resync.
    samplesToNext_ = 0;
    hostSynced_ = false;
    hostEndPpq_ = 0;
    hostFrame_ = 0;
    clipHost_.setTempo(effectiveBpm(), hostSwing_, sr_, anchorFrame_);
    panic();
}

void DrumEngine::reset() noexcept {
    panic();
    rng_ = Rng{};
    snapSmoothers();
    for (auto& fx : padFx_) fx.reset();
    for (auto& fx : groupFx_) fx.reset();
    for (auto& rv : reverbs_) rv.reset();
    for (auto& b : busOut_) b.reset();
    for (auto& d : padKeyDlyL_) d.reset();
    for (auto& d : padKeyDlyR_) d.reset();
    samplesToNext_ = 0;
    hostSynced_ = false;
    hostEndPpq_ = 0;
    stepEventCount_ = 0;
    polyEventCount_ = 0;
    triggerEventCount_ = 0;
}

void DrumEngine::releaseAll() noexcept {
    for (auto& v : voices_) v.choke();
    for (auto& v : tails_) v.choke();
    for (auto& v : fades_) v.choke();
}

void DrumEngine::panic() noexcept {
    for (auto& v : voices_) v.kill();
    for (auto& v : tails_) v.kill();
    for (auto& v : fades_) v.kill();
}

void DrumEngine::selectPad(int i) noexcept {
    sel_ = std::max(0, std::min(DR_NPADS - 1, i));
}

// Findings 2 + J3: lock-free publication with no audio-thread free. Build the
// complete immutable set, publish its raw address with one release store, park
// the outgoing set with the epoch at retire time, then reclaim whatever is old
// enough. The audio thread never blocks and never substitutes silence.
void DrumEngine::setTables(std::vector<TablePtr> tables) {
    auto next = std::make_shared<TableSet>();
    next->reserve(tables.size());
    for (auto& t : tables) {
        DrumTable e;
        if (t) {
            e.frames = t->frames; e.mips = t->mips; e.size = t->size; e.mask = t->size - 1;
            e.data = t->data.data();
            e.src = std::move(t);
        }
        next->push_back(std::make_shared<const DrumTable>(std::move(e)));
    }
    std::shared_ptr<const TableSet> pub = std::move(next);
    const TableSet* raw = pub.get();
    auto prev = std::move(live_);
    live_ = std::move(pub);
    tablesPtr_.store(raw, std::memory_order_seq_cst);
    // Two setTables calls inside one render used to overwrite each other's
    // retired_ slot and drop the older set on the audio thread. The list holds
    // every one of them until the epoch says nobody can be reading it.
    if (prev)
        retired_.push_back({std::move(prev),
                            renderEpoch_.load(std::memory_order_seq_cst)});
    drainRetiredTables();
}

// Message thread only. Quiescence ends snapshot access, but cached oscillator
// states can outlive any number of render calls. Both conditions must hold.
void DrumEngine::drainRetiredTables() {
    const uint32_t now = renderEpoch_.load(std::memory_order_seq_cst);
    retired_.erase(std::remove_if(retired_.begin(), retired_.end(),
        [now](const RetiredTables& r) {
            if ((now & 1u) != 0u && (uint32_t)(now - r.epoch) < kRetireEpochs)
                return false;
            return std::all_of(r.set->begin(), r.set->end(),
                [](const auto& t) { return t.use_count() == 1; });
        }), retired_.end());
}

// ---- trigger (js:126-143): choke group scan, velocity clamp, phase preset ----
void DrumEngine::trigger(int padI, float vel) noexcept {
    if (padI < 0 || padI >= DR_NPADS) return;
    int g = (int)param(dpid(padI, DP_CHOKE));
    if (g > 0) {
        for (int j = 0; j < DR_NPADS; j++)
            if (j != padI && (int)param(dpid(j, DP_CHOKE)) == g) {
                voices_[(size_t)j].choke();
                tails_[(size_t)j].choke();
                fades_[(size_t)j].choke();
            }
    }
    PadVoice& v = voices_[(size_t)padI];
    // Finding D2: move sounding voice to tail/fade slot so retriggers fade
    // smoothly over DR_CHOKE_TAU instead of cutting in one sample.
    if (v.active && v.ampLevel > 1e-4) {
        PadVoice& tl = tails_[(size_t)padI];
        PadVoice& fd = fades_[(size_t)padI];
        if (!tl.active || tl.ampLevel <= v.ampLevel) {
            tl = std::move(v);
            tl.choke();
        } else if (!fd.active || fd.ampLevel <= v.ampLevel) {
            fd = std::move(v);
            fd.choke();
        }
    }
    double vv = std::isfinite(vel) ? (double)vel : 1.0;
    v.trigger(clampd(vv, 0.0, 1.0), rng_.next() * 2.0 - 1.0);
    // Store normalised phase [0, 1); setupOsc resolves it against table->size
    // under the render epoch so non-2048 tables are addressed accurately.
    v.oA.phaseNorm = clampd(param(dpid(padI, DP_OSCA_PHASE)), 0.0, 1.0);
    v.oA.phaseNeedsInit = true;
    hits_ |= 1u << padI;
    pushTriggerEvent(padI, (float)clampd(vv, 0.0, 1.0));
}

// ---- sequencer control (worklet onMsg 'pats'/'chain'/'play'/'stop', js:110-120) ----
void DrumEngine::play() noexcept {
    if (hostPlaying_) return;          // host owns the transport while rolling
    playing_ = true; step_ = -1; chainPos_ = 0; samplesToNext_ = 0;
    lanePositions_.fill(0);
    rhythmFrame_ = 0;
    internalGridOrdinal_ = 0;
    rhythmMapFrame_ = 0;
    rhythmMapBeat_ = 0.0;
    rhythmHasNext_ = false;
    {
        rhythmScheduler_.setTempo(sr_, effectiveBpm(),
                                  clampd((double)param(DG_MASTER_SWING), 0.0, 1.0));
        rhythmScheduler_.reset(0.0);
        rhythmScheduler_.retime(0.0, 0);
    }
}

void DrumEngine::stop() noexcept {
    playing_ = false; step_ = -1;
    rhythmHasNext_ = false;
}

void DrumEngine::setPatterns(const uint8_t* data, int n) noexcept {
    if (data && n == (int)pats_.size())
        std::copy(data, data + n, pats_.begin());
}

void DrumEngine::setChain(const int* list, int n) noexcept {
    if (!list || n <= 0) return;                    // ignore empty (js:112)
    const int len = std::min(n, DR_NPATTERNS);
    chainLen_ = len;
    for (int i = 0; i < len; ++i)
        chain_[(size_t)i] = std::max(0, std::min(DR_NPATTERNS - 1, list[i]));
    chainPos_ = std::min(chainPos_, chainLen_ - 1);
    rhythmScheduler_.setChain(chain_.data(), chainLen_);
}

void DrumEngine::setDrumRhythm(const DrumRhythm* rhythm) noexcept {
    const DrumRhythm next = rhythm ? *rhythm : DrumRhythm{};
    if (!validateDrumRhythm(next)) return;
    if (hasRhythm_ == (rhythm != nullptr) && sameRhythm(rhythm_, next)) return;
    syncRhythmTempo();
    const double currentBeat = hostPlaying_ ? std::max(0.0, hostPpq_) : currentRhythmBeat();
    if (rhythmHasNext_) rhythmScheduler_.returnEvent(rhythmNext_);
    rhythmHasNext_ = false;
    rhythmScheduler_.setTempo(sr_, effectiveBpm(), clampd((double)param(DG_MASTER_SWING), 0.0, 1.0));
    rhythmScheduler_.updateRhythm(next, currentBeat, hostPlaying_ ? (std::uint64_t)std::max(0L, hostNextK_) : internalGridOrdinal_);
    rhythm_ = next;
    hasRhythm_ = rhythm != nullptr;
    rhythmScheduler_.retime(currentBeat, (std::int64_t)rhythmFrame_);
    rhythmMapBeat_ = currentBeat;
    rhythmMapFrame_ = rhythmFrame_;
}

void DrumEngine::setBpmOverride(double bpm) noexcept {
    bpmOverride_ = bpm > 0 ? bpm : 0;
}

double DrumEngine::effectiveBpm() const noexcept {
    double pbpm = std::fpclassify(p_[DG_SEQ_BPM]) != FP_ZERO ? (double)p_[DG_SEQ_BPM] : 126.0;
    return bpmOverride_ > 0 ? bpmOverride_ : clampd(pbpm, 60.0, 200.0);
}

double DrumEngine::currentRhythmBeat() const noexcept {
    if (!playing_) return rhythmMapBeat_;
    const double bpm = std::max(1.0, rhythmScheduler_.bpm());
    return rhythmMapBeat_ + (double)(rhythmFrame_ - rhythmMapFrame_)
        * bpm / (60.0 * sr_);
}

void DrumEngine::syncRhythmTempo() noexcept {
    const double bpm = hostPlaying_ ? hostBpm_ : effectiveBpm();
    const double swing = clampd((double)param(DG_MASTER_SWING), 0.0, 1.0);
    const double oldBpm = rhythmScheduler_.bpm();
    const double oldSwing = rhythmScheduler_.swing();
    if (std::fabs(oldBpm - bpm) < 1.0e-12
        && std::fabs(oldSwing - swing) < 1.0e-12) return;
    const double beat = hostPlaying_ ? std::max(0.0, hostPpq_) : currentRhythmBeat();

    // samplesToNext_ describes the same next ordinary-grid event as the POLY
    // scheduler. Recover that event's absolute ordinal under the old mapping,
    // then place it under the new mapping. This keeps mixed ordinary/POLY
    // lanes together even when the edit lands halfway through a swung step.
    if (!hostPlaying_ && playing_ && step_ >= 0) {
        const int nextStep = (step_ + 1) % DR_STEPS;
        const double oldOffset = (nextStep & 1)
            ? oldSwing * DR_SWING_MAX * 0.25 : 0.0;
        const double oldTargetBeat = beat + samplesToNext_ * oldBpm / (60.0 * sr_);
        const double cycleEstimate = (oldTargetBeat
            - (double)nextStep * 0.25 - oldOffset) / 4.0;
        const auto cycle = std::max<std::int64_t>(0, std::llround(cycleEstimate));
        const auto ordinal = cycle * DR_STEPS + nextStep;
        const double newOffset = (ordinal & 1)
            ? swing * DR_SWING_MAX * 0.25 : 0.0;
        const double newTargetBeat = (double)ordinal * 0.25 + newOffset;
        samplesToNext_ = std::max(0.0, (newTargetBeat - beat) * 60.0 / bpm * sr_);
    }

    rhythmScheduler_.retime(beat, (std::int64_t)rhythmFrame_);
    rhythmScheduler_.setTempo(sr_, bpm, swing);
    rhythmMapBeat_ = beat;
    rhythmMapFrame_ = rhythmFrame_;
    // nextEvent() advances its lane cursor before returning. A block-boundary
    // event can therefore remain cached here; dropping it would skip the hit.
    if (rhythmHasNext_ && !rhythmScheduler_.reschedule(rhythmNext_))
        rhythmHasNext_ = false;
}

void DrumEngine::emitSequencerHit(int pad, float velocity) noexcept {
    if (!queueHits_) {
        trigger(pad, velocity);
        return;
    }
    if (pad < 0 || pad >= DR_NPADS) return;
    auto& hit = queuedHits_[(size_t)pad];
    hit = std::max(hit, (std::uint8_t)(velocity >= DR_ACCENT_VEL ? 2 : 1));
}

void DrumEngine::flushSequencerHits() noexcept {
    for (int pad = 0; pad < DR_NPADS; ++pad) {
        const auto hit = queuedHits_[(size_t)pad];
        if (hit) trigger(pad, hit == 2 ? DR_ACCENT_VEL : DR_PLAIN_VEL);
    }
    queuedHits_.fill(0);
}

// ---- host transport lock ----
// The DAW owns the clock: steps derive from song position (ppq), so loops,
// jumps and mid-bar starts all land sample-accurately without local state.
void DrumEngine::setHostTransport(double ppq, double bpm, bool playing) noexcept {
    if (!std::isfinite(ppq)) ppq = 0;
    if (!(std::isfinite(bpm) && bpm > 1.0)) bpm = 120;
    if (playing && !hostPlaying_) {
        playing_ = false;              // host takes over; internal transport yields
        step_ = -1;
        hostSynced_ = false;
    }
    if (playing && hostSynced_ && std::fabs(ppq - hostEndPpq_) > 1e-4)
        hostSynced_ = false;           // loop / relocate -> resync from ppq
    if (!playing && hostPlaying_)
        step_ = -1;                    // host stopped
    hostPlaying_ = playing;
    hostPpq_ = ppq;
    hostBpm_ = bpm;
}

// Nominal song position of absolute 16th k, with the current swing. Swing
// shifts odd 16ths late by up to DR_SWING_MAX of a step (0.25 ppq), matching
// fireStep()'s `dur - offNow + offNext` timing in the ppq domain.
double DrumEngine::hostStepPpq(long k) const noexcept {
    double swing = clampd((double)p_[DG_MASTER_SWING], 0.0, 1.0);
    return (double)k * 0.25 + ((k & 1) ? swing * DR_SWING_MAX * 0.25 : 0.0);
}

// Smallest k >= 0 whose p(k) has not passed yet. k < 0 (pre-roll) never fires.
void DrumEngine::hostResync() noexcept {
    long k = (long)std::floor(hostPpq_ / 0.25) - 1;
    if (k < 0) k = 0;
    while (hostStepPpq(k) < hostPpq_ - 1e-9) k++;
    hostNextK_ = k;
    hostSynced_ = true;
    rhythmHasNext_ = false;
    if (hasPolyRhythm()) {
        rhythmScheduler_.setTempo(sr_, hostBpm_,
                                  clampd((double)param(DG_MASTER_SWING), 0.0, 1.0));
        rhythmScheduler_.reset(std::max(0.0, hostPpq_));
        rhythmScheduler_.retime(std::max(0.0, hostPpq_), (std::int64_t)rhythmFrame_);
        rhythmMapBeat_ = std::max(0.0, hostPpq_);
        rhythmMapFrame_ = rhythmFrame_;
    }
}

void DrumEngine::fireHostStep(long k) noexcept {
    int  s   = (int)(k % DR_STEPS);
    long bar = k / DR_STEPS;
    chainPos_ = (int)(bar % (long)chainLen_);
    int pat = chain_[(size_t)chainPos_];
    for (int i = 0; i < DR_NPADS; i++) {
        if (polyLaneEnabled(i)) continue;
        uint8_t val = pats_[(size_t)(pat * DR_NPADS * DR_STEPS + i * DR_STEPS + s)];
        if (val) emitSequencerHit(i, val == 2 ? DR_ACCENT_VEL : DR_PLAIN_VEL);
    }
    step_ = s;
}

bool DrumEngine::polyLaneEnabled(int pad) const noexcept {
    return pad >= 0 && pad < DR_NPADS && hasRhythm_
        && rhythm_.lanes[(size_t)pad].scheduled();
}

bool DrumEngine::hasPolyRhythm() const noexcept {
    if (!hasRhythm_) return false;
    for (const auto& lane : rhythm_.lanes)
        if (lane.scheduled()) return true;
    return false;
}

void DrumEngine::fireRhythmEvent(const DrumRhythmEvent& event) noexcept {
    if (event.lane >= 0 && event.lane < 16) lanePositions_[(size_t)event.lane] = event.sourceBar * 16 + event.sourceStep + 1;
    if (event.lane < 0 || event.lane >= DR_NPADS || !polyLaneEnabled(event.lane)) return;
    const int pat = std::max(0, std::min(DR_NPATTERNS - 1, event.sourceBar));
    const int step = std::max(0, std::min(DR_STEPS - 1, event.sourceStep));
    const uint8_t val = pats_[(size_t)(pat * DR_NPADS * DR_STEPS
                                      + event.lane * DR_STEPS + step)];
    pushPolyEvent(event.lane, event.eventOrdinal, val != 0, (double)event.sample);
    if (val) emitSequencerHit(event.lane, val == 2 ? DR_ACCENT_VEL : DR_PLAIN_VEL);
}

// Hosted twin of fireHostStep (docs/sq4-clips.md §6): byte source is the
// ClipHost's live clip instead of pats_/chain_. Each pad's val is
// independent (no tie/slide lookahead), so this is a straight per-pad scan.
void DrumEngine::hostTempo(double bpm, double swing, double anchorFrame) noexcept {
    const bool changed = bpm != effectiveBpm() || swing != hostSwing_ || anchorFrame != anchorFrame_;
    setBpmOverride(bpm); anchorFrame_ = anchorFrame; hostSwing_ = swing;
    clipHost_.setTempo(effectiveBpm(), swing, sr_, anchorFrame);
    if (changed && clipRhythmHasNext_) { clipRhythmScheduler_.returnEvent(clipRhythmNext_); clipRhythmHasNext_ = false; }
    clipRhythmScheduler_.setTempo(sr_, effectiveBpm(), swing);
    // Anchor may be fractional; retime at the current integer audio frame.
    clipRhythmScheduler_.retime(std::max(0.0, (hostFrame_ - anchorFrame_) * effectiveBpm() / (60.0 * sr_)), (int64_t)hostFrame_);
}
void DrumEngine::hostClip(const uint8_t* data, int bytes, int bars, double at, int tag, const DrumRhythm* rhythm, const AutoBank* automation) noexcept {
    autoPlayer_.schedule(automation);
    pendingClipRhythm_ = rhythm ? *rhythm : DrumRhythm{}; pendingClipHasRhythm_ = rhythm != nullptr;
    clipHost_.scheduleClip(data, (size_t)bytes, bars, at, tag);
}
void DrumEngine::hostClipUpdate(const uint8_t* data, int bytes, int bars, const DrumRhythm* rhythm, const AutoBank* automation, bool keepAutomation, bool keepRhythm) noexcept {
    const bool pending = clipHost_.hasPending();
    if (!keepAutomation) autoPlayer_.update(automation, pending);
    clipHost_.updateClip(data, (size_t)bytes, bars);
    if (!keepRhythm) {
        if (pending) { pendingClipRhythm_ = rhythm ? *rhythm : DrumRhythm{}; pendingClipHasRhythm_ = rhythm != nullptr; }
        else if (clipHost_.isPlaying()) {
            clipRhythm_ = rhythm ? *rhythm : DrumRhythm{}; clipHasRhythm_ = rhythm != nullptr;
            syncClipRhythm(false);
        }
    }
}
void DrumEngine::syncClipRhythm(bool launch) noexcept {
    if (clipRhythmHasNext_) clipRhythmScheduler_.returnEvent(clipRhythmNext_);
    clipRhythmHasNext_ = false;
    const double beat = std::max(0.0, (hostFrame_ - anchorFrame_) * effectiveBpm() / (60.0 * sr_));
    clipRhythmScheduler_.setTempo(sr_, effectiveBpm(), hostSwing_);
    int bars[16]; for (int i = 0; i < 16; ++i) bars[i] = i;
    clipRhythmScheduler_.setChain(bars, clipHost_.clipBars());
    if (launch) {
        lanePositions_.fill(0);
        clipRhythmScheduler_.setRhythm(clipRhythm_);
        // Preserve the launch grid's first hit: negative offsets at entry
        // cannot precede the launch and are dispatched on its first sample.
        clipRhythmScheduler_.reset(beat, true);
    } else clipRhythmScheduler_.updateRhythm(clipRhythm_, beat, (uint64_t)std::max(0.0, std::ceil(beat * 4 - 1e-9)));
    clipRhythmScheduler_.retime(beat, (int64_t)hostFrame_);
}
void DrumEngine::fireClipRhythm(const DrumRhythmEvent& event) noexcept {
    if (event.lane < 0 || event.lane >= 16 || event.sourceBar < 0 || event.sourceBar >= clipHost_.clipBars()) return;
    lanePositions_[(size_t)event.lane] = event.sourceBar * 16 + event.sourceStep + 1;
    const auto value = clipHost_.clipData()[(event.sourceBar * 16 + event.lane) * 16 + event.sourceStep];
    pushPolyEvent(event.lane, event.eventOrdinal, value != 0, (double)event.sample);
    if (value) emitSequencerHit(event.lane, value == 2 ? DR_ACCENT_VEL : DR_PLAIN_VEL);
}
int DrumEngine::renderClipTiming(double frame, int maxRun) noexcept {
    // One transport sample first, so a swap/stop is applied before lane hits.
    clipHost_.tick(frame, 1, [&](int abs) { clipFireAt(abs); }, [&](bool) {
        autoPlayer_.swap();
        clipRhythm_ = pendingClipRhythm_; clipHasRhythm_ = pendingClipHasRhythm_;
        syncClipRhythm(true);
    });
    int run = std::max(1, std::min(maxRun, (int)std::min((double)maxRun,
        std::ceil(clipHost_.nextBoundary(frame + 1) - frame - 1e-9))));
    if (clipHost_.isPlaying() && clipHasRhythm_) {
        for (;;) {
            if (!clipRhythmHasNext_) {
                const double endBeat = (frame + run - anchorFrame_) * effectiveBpm() / (60.0 * sr_);
                clipRhythmHasNext_ = clipRhythmScheduler_.nextEvent(endBeat - 1e-12, clipRhythmNext_);
            }
            if (!clipRhythmHasNext_) break;
            if (clipRhythmNext_.sample <= frame) {
                fireClipRhythm(clipRhythmNext_); clipRhythmHasNext_ = false; continue;
            }
            run = std::max(1, std::min(run, (int)(clipRhythmNext_.sample - frame))); break;
        }
    } else clipRhythmHasNext_ = false;
    clipHost_.elapse(run - 1);
    return run;
}

void DrumEngine::clipFireAt(int abs) noexcept {
    const uint8_t* clip = clipHost_.clipData();
    const int bar = abs / DR_STEPS, s = abs % DR_STEPS;
    for (int i = 0; i < DR_NPADS; i++) {
        if (clipHasRhythm_ && clipRhythm_.lanes[(size_t)i].scheduled()) continue;
        uint8_t val = clip[(size_t)(bar * DR_NPADS * DR_STEPS + i * DR_STEPS + s)];
        if (val) emitSequencerHit(i, val == 2 ? DR_ACCENT_VEL : DR_PLAIN_VEL);
    }
}

// ---- fireStep (js:493-518). The host-tempo override bypasses the 60..200 ----
// ---- param clamp — the sequencer follows whatever the DAW runs at.       ----
void DrumEngine::fireStep(double frame) noexcept {
    ++internalGridOrdinal_;
    double bpm = effectiveBpm();
    double dur = (60.0 / bpm / 4.0) * sr_;
    double swing = p_[DG_MASTER_SWING];
    if (step_ + 1 >= DR_STEPS) {                    // bar wrap advances the chain
        step_ = -1;
        chainPos_ = (chainPos_ + 1) % chainLen_;
    }
    int s = (step_ + 1) % DR_STEPS;
    int pat = chain_[(size_t)chainPos_];
    uint32_t mask = 0;
    for (int i = 0; i < DR_NPADS; i++) {
        if (polyLaneEnabled(i)) continue;
        uint8_t val = pats_[(size_t)(pat * DR_NPADS * DR_STEPS + i * DR_STEPS + s)];
        if (val) { mask |= 1u << i; emitSequencerHit(i, val == 2 ? DR_ACCENT_VEL : DR_PLAIN_VEL); }
    }
    step_ = s;
    pushStepEvent(s, pat, mask, frame);
    double offNow = (s % 2 == 1) ? swing * DR_SWING_MAX * dur : 0.0;
    int sNext = (s + 1) % DR_STEPS;
    double offNext = (sNext % 2 == 1) ? swing * DR_SWING_MAX * dur : 0.0;
    samplesToNext_ = dur - offNow + offNext;
}

// ---- padMod (js:145-169) ----
DrumEngine::Mod DrumEngine::padMod(int padI, const PadVoice& v) const noexcept {
    Mod m;
    double dec = std::max(0.002, (double)param(dpid(padI, DP_MODENV_DEC)) / 4.5);
    double env = std::exp(-(double)v.t / (dec * sr_));
    double srcs[4] = { 0.0, env, v.vel * param(dpid(padI, DP_V2M)), v.rand };
    for (int n = 0; n < 4; n++) {
        int src = (int)param(dpid(padI, DP_MOD1_SRC + n * 3));
        int dst = (int)param(dpid(padI, DP_MOD1_DST + n * 3));
        if (src < 1 || src > 3 || dst < 1 || dst > 9) continue;
        double x = srcs[src] * param(dpid(padI, DP_MOD1_AMT + n * 3));
        switch (dst) {
            case 1: m.posA  += x; break;
            case 2: m.posB  += x; break;
            case 3: m.level += x; break;
            case 4: m.cut   += x; break;
            case 5: m.pitch += x * 24; break;
            case 6: m.fineA += x * 200; break;
            case 7: m.fineB += x * 200; break;
            case 8: m.noise += x; break;
            case 9: m.res   += x; break;
        }
    }
    return m;
}

// ---- setupOsc (js:171-230). base = dpid(pad, DP_OSCA_TABLE or DP_OSCB_TABLE);
// the 8 osc fields are contiguous: table,pos,tune,fine,phase,unison,detune,level.
bool DrumEngine::setupOsc(OscState& o, int base, double pitchEnv,
                          double mPos, double mFine, double mPitch, int n) noexcept {
    int ti = (int)param(base);
    const DrumTable* table =
        (ti >= 0 && ti < (int)curTables_->size() && (*curTables_)[(size_t)ti]->data)
            ? (*curTables_)[(size_t)ti].get() : nullptr;
    if (!table) return false;

    double basePitch = DR_BASE_NOTE + param(base + 2)
                     + (param(base + 3) + mFine) / 100.0 + pitchEnv + mPitch;
    double freq = 440.0 * std::pow(2.0, (basePitch - 69.0) / 12.0);
    if (!(freq > 0 && freq <= sr_ * 0.45)) return false;

    double level = clampd(param(base + 7), 0.0, 1.2);
    level *= level;
    if (!(level >= 1e-5)) return false;

    int uni = std::max(1, std::min(DR_MAXUNI, (int)param(base + 5)));
    double det = param(base + 6);
    if (!std::isfinite(det)) det = 0.0;
    det = clampd(det, 0.0, 1.0);
    const double spr = 0.6;

    double pos = clampd(param(base + 1) + mPos, 0.0, 1.0);
    if (o.posSm < 0) o.posSm = pos;
    o.posSm += (pos - o.posSm) * smoothCoef(n, DR_POS_TAU * sr_);
    double posF = o.posSm * (table->frames - 1);
    int f0 = (int)posF;
    o.posF = posF;
    o.f0 = f0;

    if (o.phaseNeedsInit) {
        const double ph0 = std::fmod(o.phaseNorm * (double)table->size, (double)table->size);
        for (int u = 0; u < DR_MAXUNI; ++u) o.phases[u] = ph0;
        o.phaseNeedsInit = false;
    }

    double cps = freq / sr_;
    o.data = table->data;
    o.table = table;
    o.tableIdx = ti;
    o.frames = table->frames;
    o.mips = table->mips;
    o.mask = table->mask;
    o.size = table->size;
    o.uni = uni;

    for (int u = 0; u < uni; u++) {
        double sprd = uni > 1 ? ((double)u / (uni - 1)) * 2 - 1 : 0;
        double cents = sprd * det * 50;
        double ratio = std::pow(2.0, cents / 1200.0);
        o.incs[u] = cps * ratio * table->size;
        double pan = clampd(sprd * spr, -1.0, 1.0);
        double a = ((pan + 1) * kPi) / 4;
        o.gl[u] = (float)std::cos(a);
        o.gr[u] = (float)std::sin(a);
    }
    o.gain = (level * 0.32) / std::sqrt((double)uni);
    return true;
}

// ---- renderOsc (js:232-280) — Finding 7 + 10: increments / morph fraction /
// pan gains ramp from the previous sub-block's targets (staircase-free pitch
// env / mod sweeps), and table reads are cubic Hermite. Same scheme as
// Engine::renderOsc — see there for the ramp-validity rules. ----
void DrumEngine::renderOsc(OscState& o, float* tmpL, float* tmpR, int off, int n) noexcept {
    const float* data = o.data;
    const int mask = o.mask, size = o.size;
    const double invN = 1.0 / n;
    const bool rp = o.havePrev && o.pUni == o.uni && o.pData == data;
    const double ft1 = o.posF - o.f0;
    // Snap morph fraction when crossing a frame boundary (matches web) so an
    // upward crossing never extrapolates a negative ft0.
    const double ft0 = (rp && (int)std::floor(o.pPosF) == o.f0)
        ? clampd(o.pPosF - o.f0, 0.0, 1.0) : ft1;
    const double dFt = (ft1 - ft0) * invN;
    // Derive the mip from the actual linearly ramped increment, not a
    // logarithmic pitch target. Both tables remain below Nyquist throughout
    // this 0.07-octave fade (0.475 * 2^0.07 < 0.5), including rapid envelopes.
    // Precompute once for all unison voices; no allocations in this path.
    int coarse[128], fine[128];
    double blend[128];
    double maxInc0 = 0, maxInc1 = 0;
    for (int u = 0; u < o.uni; ++u) {
        maxInc0 = std::max(maxInc0, rp ? o.pIncs[u] : o.incs[u]);
        maxInc1 = std::max(maxInc1, o.incs[u]);
    }
    const int mipSamples = maxInc0 == maxInc1 ? 1 : n;
    for (int i = 0; i < mipSamples; ++i) {
        const double inc = maxInc0 + (maxInc1 - maxInc0) * (i * invN);
        const double mipF = std::log2(inc * 0.5 / 0.475);
        const int mip = mipF > 0 ? std::min(o.mips - 1, (int)std::ceil(mipF)) : 0;
        blend[i] = mip > 0 ? clampd(1 - (mipF - (mip - 1)) / 0.07, 0.0, 1.0) : 0;
        coarse[i] = mip * size;
        fine[i] = std::max(0, mip - 1) * size;
    }
    if (mipSamples == 1) {
        std::fill_n(coarse + 1, n - 1, coarse[0]);
        std::fill_n(fine + 1, n - 1, fine[0]);
        std::fill_n(blend + 1, n - 1, blend[0]);
    }
    const double g = o.gain;
    const int frame0 = o.f0 * o.mips * size;
    const int frame1 = std::min(o.frames - 1, o.f0 + 1) * o.mips * size;
    for (int u = 0; u < o.uni; u++) {
        double ph = o.phases[u];
        const double inc1 = o.incs[u];
        const double inc0 = rp ? o.pIncs[u] : inc1;
        const double dInc = (inc1 - inc0) * invN;
        const double gl1 = o.gl[u] * g, gr1 = o.gr[u] * g;
        const double gl0 = rp ? (double)o.pGl[u] : gl1, gr0 = rp ? (double)o.pGr[u] : gr1;
        const double dGl = (gl1 - gl0) * invN, dGr = (gr1 - gr0) * invN;
        for (int i = 0; i < n; i++) {
            int idx = (int)ph;
            double frac = ph - idx;
            int im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
            const double ft = ft0 + dFt * i;
            double sc0 = rdH(data, frame0 + coarse[i], im1, idx, i2, i3, frac);
            double sc1 = rdH(data, frame1 + coarse[i], im1, idx, i2, i3, frac);
            double s = sc0 + ft * (sc1 - sc0);
            if (blend[i] > 0) {
                double sf0 = rdH(data, frame0 + fine[i], im1, idx, i2, i3, frac);
                double sf1 = rdH(data, frame1 + fine[i], im1, idx, i2, i3, frac);
                s += blend[i] * (sf0 + ft * (sf1 - sf0) - s);
            }
            tmpL[off + i] += (float)(s * (gl0 + dGl * i));
            tmpR[off + i] += (float)(s * (gr0 + dGr * i));
            ph += inc0 + dInc * i;
            if (ph >= size) ph -= size;
        }
        o.phases[u] = ph;
        o.pIncs[u] = inc1;
        o.pGl[u] = (float)gl1; o.pGr[u] = (float)gr1;
    }
    o.pPosF = o.posF; o.pUni = o.uni; o.pData = data;
    o.havePrev = true;
}

// Finding J2: one sub-block of the OSC A layer. Selecting another table (or
// another unison count) swapped the read out from under the oscillator in a
// single sample — a step that can be as large as the waveform's own peak, the
// same class of click the filter-type crossfade already removed. On a switch
// the voice forks: `oAx` keeps running the OUTGOING configuration, including
// its table pointer and phases, and the two renders are mixed equal-power over
// DR_SWITCH_FADE. A second switch inside the fade simply restarts it from the
// current mix, exactly like the filter-type case.
void DrumEngine::renderOscLayer(PadVoice& v, int padI, double pitchEnv, const Mod& m,
                                float* tmpL, float* tmpR, int at, int count) noexcept {
    // OscState is POD (no shared_ptr): copying into `before` does zero atomic
    // refcount ops. Lifetime pins live on v.oAOwner / v.oAxOwner and only update
    // when the table pointer actually changes.
    const OscState before = v.oA;
    const bool aOn = setupOsc(v.oA, dpid(padI, DP_OSCA_TABLE), pitchEnv,
                              m.posA, m.fineA, m.pitch, count);
    if (aOn && before.havePrev && before.data != nullptr
        && (v.oA.data != before.data || v.oA.uni != before.uni)) {
        v.oAx = before;
        v.oAxOwner = (v.oA.table != before.table) ? std::move(v.oAOwner) : v.oAOwner;
        v.oAx.havePrev = false;      // frozen configuration: nothing to ramp from
        v.oAxLen = std::max(1, (int)(DR_SWITCH_FADE * sr_));
        v.oAxLeft = v.oAxLen;
        v.oA.havePrev = false;       // and the incoming one has no valid previous target
    }
    if (aOn && v.oAOwner.get() != v.oA.table && v.oA.tableIdx >= 0
        && v.oA.tableIdx < (int)curTables_->size()) {
        v.oAOwner = (*curTables_)[(size_t)v.oA.tableIdx];
    }

    if (v.oAxLeft <= 0) {
        if (aOn) renderOsc(v.oA, tmpL, tmpR, at, count);
        else {
            v.oA.havePrev = false;
            v.oA.data = nullptr; v.oA.table = nullptr;
            if (v.oAOwner) v.oAOwner.reset();
        }
        return;
    }

    std::fill(xL_, xL_ + count, 0.0f); std::fill(xR_, xR_ + count, 0.0f);
    std::fill(yL_, yL_ + count, 0.0f); std::fill(yR_, yR_ + count, 0.0f);
    renderOsc(v.oAx, xL_, xR_, 0, count);
    if (aOn) renderOsc(v.oA, yL_, yR_, 0, count);
    else {
        v.oA.havePrev = false;
        v.oA.data = nullptr; v.oA.table = nullptr;
        if (v.oAOwner) v.oAOwner.reset();
    }
    for (int i = 0; i < count; i++) {
        double wOut, wIn;
        switchWeights(v.oAxLeft, i, v.oAxLen, wOut, wIn);
        tmpL[at + i] += (float)(wOut * xL_[i] + wIn * yL_[i]);
        tmpR[at + i] += (float)(wOut * xR_[i] + wIn * yR_[i]);
    }
    v.oAxLeft = std::max(0, v.oAxLeft - count);
    if (v.oAxLeft == 0) {
        v.oAx.data = nullptr; v.oAx.table = nullptr;
        if (v.oAxOwner) v.oAxOwner.reset();
    }
}

// Finding K1: band-limited decimation for the sample layer. Above 1 source
// sample per output sample the read is a Kaiser-windowed sinc low-pass whose
// width and cutoff scale with the read rate, so it removes what a pitched-up
// one-shot would otherwise fold back below Nyquist. The prototype is unit
// scale (-6 dB at 0.47 cycles per OUTPUT sample, transition 0.37..0.57, about
// 70 dB of stopband), stretched by `ast` source samples per output sample and
// read from a fixed table with linear interpolation. The table is built at
// load time, so the audio thread neither allocates nor calls sin/exp.
// src/drum/engine/worklet-drum.js builds the same prototype.
static const int    DR_SINC_RES   = 256;     // table points per output sample
static const int    DR_SINC_HALF  = 11;      // prototype half width, output samples
static const double DR_SINC_CUT   = 0.47;    // cycles per output sample at -6 dB
static const double DR_SINC_BETA  = 7.0;
static const double DR_SINC_MAXAST = 24.0;   // covers >4.5 octaves pitch-up without aliasing
static const double DR_SINC_BLEND = 1.05;    // ast where the Hermite read is fully replaced

struct DrSincTable {
    double t[DR_SINC_HALF * DR_SINC_RES + 2];
    DrSincTable() {
        auto i0 = [](double x) {
            double sum = 1, term = 1;
            for (int k = 1; k < 60; ++k) {
                term *= (x / (2 * k)) * (x / (2 * k));
                sum += term;
                if (term < 1e-18 * sum) break;
            }
            return sum;
        };
        const double norm = i0(DR_SINC_BETA);
        const int n = DR_SINC_HALF * DR_SINC_RES + 2;
        for (int i = 0; i < n; ++i) {
            const double x = (double)i / DR_SINC_RES;
            const double a = 2.0 * DR_SINC_CUT * x;
            const double sinc = a == 0 ? 1.0 : std::sin(kPi * a) / (kPi * a);
            const double r = x / DR_SINC_HALF;
            const double w = r >= 1.0 ? 0.0 : i0(DR_SINC_BETA * std::sqrt(1.0 - r * r)) / norm;
            t[i] = 2.0 * DR_SINC_CUT * sinc * w;
        }
    }
};
static const DrSincTable kDrSinc;

// One instance of the sample layer: a slot and region frozen at call time, so
// the same read path serves both sides of the Finding J2 crossfade.
struct DrumSampleRun {
    const int16_t* d = nullptr;
    int    last = 0;
    double lo = 0, hi = 0;
    bool   reverse = false;
    double gain = 0;
    double step0 = 0, dStep = 0;
    bool   fadeInEdge = false;
    double half = 0;
    double sr = 48000;
};

// Render `n` samples of one instance. `xfLen > 0` applies the equal-power
// switch weight: `fadeOut` for the outgoing slot, its complement for the
// incoming one. Advances `pos` and sets `done` when the region runs out.
static void runSampleLayer(const DrumSampleRun& c, double& pos, bool& done,
                           float* tmpL, float* tmpR, int off, int n,
                           int xfLeft, int xfLen, bool fadeOut) {
    const int16_t* d = c.d;
    const int last = c.last;
    // Hermite read with clamped edges (the source is a one-shot, not a loop).
    auto rd = [d, last](double p) -> double {
        const int i1c = (int)std::floor(p);
        const double f = p - i1c;
        const int i1 = std::max(0, std::min(last, i1c));
        const int i0 = std::max(0, std::min(last, i1c - 1));
        const int i2 = std::max(0, std::min(last, i1c + 1));
        const int i3 = std::max(0, std::min(last, i1c + 2));
        const double ym1 = d[i0], y0 = d[i1], y1 = d[i2], y2 = d[i3];
        const double c1 = 0.5 * (y1 - ym1);
        const double c2 = ym1 - 2.5 * y0 + 2.0 * y1 - 0.5 * y2;
        const double c3 = 0.5 * (y2 - ym1) + 1.5 * (y0 - y1);
        return ((c3 * f + c2) * f + c1) * f + y0;
    };

    for (int i = 0; i < n; ++i) {
        if ((!c.reverse && pos >= c.hi) || (c.reverse && pos <= c.lo)) {
            done = true;
            break;
        }
        const double st = c.step0 + c.dStep * i;
        const double ast = std::fabs(st);
        const double fadeSrc = std::min(std::max(ast, 1.0) * DR_SAMPLE_FADE * c.sr,
                                        std::max(c.half, 1.0));
        const double dIn  = c.reverse ? c.hi - pos : pos - c.lo;
        const double dOut = c.reverse ? pos - c.lo : c.hi - pos;
        double fade = clampd(dOut / fadeSrc, 0.0, 1.0);
        if (c.fadeInEdge) fade = std::min(fade, clampd(dIn / fadeSrc, 0.0, 1.0));
        if (xfLen > 0) {
            double wOut, wIn;
            switchWeights(xfLeft, i, xfLen, wOut, wIn);
            fade *= fadeOut ? wOut : wIn;
        }

        double value;
        if (ast > 1.0) {
            // Band-limited read (Finding K1). Blended in over the first 5% above
            // 1 source sample per output sample so a pitch envelope crossing it
            // does not switch readers; below that nothing can fold below 16 kHz.
            const double sc = std::min(ast, DR_SINC_MAXAST);
            const double inv = DR_SINC_RES / sc;
            const double reach = DR_SINC_HALF * sc;
            const int k0 = (int)std::ceil(pos - reach), k1 = (int)std::floor(pos + reach);
            double acc = 0, wsum = 0;
            constexpr int kMaxIdx = DR_SINC_HALF * DR_SINC_RES;
            for (int k = k0; k <= k1; ++k) {
                const double u = std::fabs((double)k - pos) * inv;
                const int ti = std::min(kMaxIdx, (int)u);
                const double* tp = kDrSinc.t + ti;
                const double w = tp[0] + (u - ti) * (tp[1] - tp[0]);
                acc += w * d[k < 0 ? 0 : (k > last ? last : k)];
                wsum += w;
            }
            const double kern = std::fabs(wsum) > 1e-12 ? acc / wsum : rd(pos);
            const double mix = std::min((ast - 1.0) / (DR_SINC_BLEND - 1.0), 1.0);
            value = mix >= 1.0 ? kern : rd(pos) + (kern - rd(pos)) * mix;
        } else {
            value = rd(pos);
        }
        const float out = (float)(value * c.gain * fade);
        tmpL[off + i] += out;
        tmpR[off + i] += out;
        pos += st;
    }
}

// Raw PCM16 one-shot player. The legacy oscB parameter slots now select and
// shape this layer, preserving saved automation and all later flat ids.
//
// Finding D4: cubic Hermite reads instead of linear, a band-limited sinc read
// (Finding K1) whenever the read rate exceeds 1 source sample per output
// sample, DR_SAMPLE_FADE edge fades on an interior
// START/END and on the reverse stop, and the read rate ramped per sample the
// way renderOsc ramps its increments (it used to be held for 16 samples, so the
// pitch envelope staircased on this layer only).
//
// Finding J2 splits the read loop into runSampleLayer above so the same path
// can serve both sides of a sample-slot crossfade.
void DrumEngine::renderSample(SampleState& state, int padI, double pitchEnv,
                              double modStart, double modFine, double modPitch,
                              float* tmpL, float* tmpR, int off, int n) const noexcept {
    const auto& bank = drumOneShots();
    if (bank.empty()) return;
    if (state.done && state.xfLeft <= 0) return;
    const int index = std::max(0, std::min((int)bank.size() - 1,
        (int)param(dpid(padI, DP_OSCB_TABLE))));

    const double start = clampd(param(dpid(padI, DP_OSCB_POS)) + modStart, 0.0, 0.999);
    const double end = std::max(start + 1.0 / bank[(size_t)index].length,
        clampd(param(dpid(padI, DP_OSCB_DETUNE)), 0.0, 1.0));
    const bool reverse = param(dpid(padI, DP_OSCB_PHASE)) >= 0.5f;

    // Finding J2: the slot changed under a playing one-shot. Fork before the
    // reset below moves `pos` back to START: the old slot keeps reading from
    // where it is and fades out while the new one fades in.
    if (state.index >= 0 && state.index != index && state.pos >= 0 && !state.done) {
        state.xfIndex = state.index;
        state.xfPos = state.pos;
        state.xfDone = false;
        state.xfLen = std::max(1, (int)(DR_SWITCH_FADE * sr_));
        state.xfLeft = state.xfLen;
    }
    if (state.pos < 0 || state.index != index) {
        state.index = index;
        state.pos = (reverse ? end : start) * (bank[(size_t)index].length - 1);
        state.havePrev = false;
    }

    const double semis = param(dpid(padI, DP_OSCB_TUNE))
        + (param(dpid(padI, DP_OSCB_FINE)) + modFine) / 100.0
        + pitchEnv + modPitch;
    const double level = clampd(param(dpid(padI, DP_OSCB_LEVEL)), 0.0, 1.2);
    const double pitchRatio = std::pow(2.0, semis / 12.0) * (reverse ? -1.0 : 1.0);

    // Build one frozen instance for a slot at the current region/tune settings.
    auto makeRun = [&](int slot, double step0, double dStep) {
        const auto& sample = bank[(size_t)slot];
        DrumSampleRun c;
        c.d = sample.data;
        c.last = sample.length - 1;
        c.lo = start * c.last;
        c.hi = end * c.last;
        c.reverse = reverse;
        c.gain = level * level * 0.75 / 32768.0;
        c.step0 = step0;
        c.dStep = dStep;
        // Edge fades, expressed in source samples so the fade lasts the same
        // output time at any transposition. A region that starts at the
        // sample's own beginning keeps its transient: only an interior edge is
        // faded in.
        c.half = 0.5 * (c.hi - c.lo);
        c.fadeInEdge = reverse ? (c.hi < c.last - 1e-9) : (c.lo > 1e-9);
        c.sr = sr_;
        return c;
    };

    // The outgoing slot first: it must run even after the incoming one is done.
    // xfLen == 0 means "no weighting": the common path skips the sin/cos.
    const int xfLeft = state.xfLeft, xfLen = state.xfLeft > 0 ? state.xfLen : 0;
    if (xfLeft > 0 && state.xfIndex >= 0 && !state.xfDone) {
        const auto& old = bank[(size_t)state.xfIndex];
        if (old.data != nullptr && old.length >= 2) {
            const double st = ((double)old.sampleRate / sr_) * pitchRatio;
            runSampleLayer(makeRun(state.xfIndex, st, 0.0), state.xfPos, state.xfDone,
                           tmpL, tmpR, off, n, xfLeft, xfLen, true);
        } else {
            state.xfDone = true;
        }
    }
    if (xfLeft > 0) state.xfLeft = std::max(0, xfLeft - n);

    if (state.done) return;
    const auto& sample = bank[(size_t)index];
    if (sample.data == nullptr || sample.length < 2) return;
    const double step1 = ((double)sample.sampleRate / sr_) * pitchRatio;
    const double step0 = state.havePrev ? state.pStep : step1;
    const double dStep = n > 0 ? (step1 - step0) / n : 0.0;
    runSampleLayer(makeRun(index, step0, dStep), state.pos, state.done,
                   tmpL, tmpR, off, n, xfLeft, xfLen, false);
    state.pStep = step1;
    state.havePrev = true;
}

// ---- setupFilter (js:282-301): Cytomic SVF; cutoff smoothed in log2(Hz)
// (perceptually uniform sweeps) and k1 ramped smoothly in runFilter. ----
void DrumEngine::setupFilter(FilterState& fs, int padI, double mCut, double mRes, int n) noexcept {
    int ftype = (int)param(dpid(padI, DP_FLT_TYPE));
    fs.ftype = ftype;
    double fc = param(dpid(padI, DP_FLT_CUT)) * std::pow(2.0, mCut * DR_MOD_LOG_D);
    if (!std::isfinite(fc)) fc = 20;
    fc = clampd(fc, 20.0, sr_ * 0.45);
    const double logFc = std::log2(fc);
    if (fs.cutSm <= 0) fs.cutLogSm = logFc;
    else fs.cutLogSm += (logFc - fs.cutLogSm) * smoothCoef(n, DR_CUT_TAU * sr_);
    fs.cutSm = std::exp2(fs.cutLogSm);
    fs.cutLogTarget = fs.cutLogSm;
    double res = clampd(param(dpid(padI, DP_FLT_RES)) + mRes, 0.0, 0.999);
    vizCut[(size_t)padI] = (float)fs.cutSm;
    vizRes[(size_t)padI] = (float)res;

    fs.twoPole = ftype == 1;
    fs.k1 = 2 - 1.93 * res;           // a1..a3 recomputed per sub-block in runFilter
}

// ---- runFilter (js:303-367): ADAA lcosh drive, SVF, LP24 second pass ----
void DrumEngine::runFilter(FilterState& fs, const float* inL, const float* inR,
                           float* outL, float* outR, double drive, int n) const noexcept {
    const double adaaTarget = clampd(drive / DR_ADAA_FADE_WIDTH, 0.0, 1.0);
    const double adaaStart = fs.adaaMix;
    // The drive stage (2x oversampler, see DriveOs.h) is in the path only while
    // the saturator is active. At drive 0 with the ramp settled it is a bit-exact
    // copy, so the drive-off sound is untouched.
    const bool active = adaaTarget > 0 || adaaStart > 1e-6;
    double dg = 1, dcomp = 1, kF = 1, FpL = 0, FpR = 0;
    if (active) {
        dg = 1 + drive * 7;
        dcomp = 1 / std::pow(dg, 0.55);
        kF = dcomp / dg;
        FpL = kF * lcosh(dg * fs.osL.xp); FpR = kF * lcosh(dg * fs.osR.xp);
    }
    auto sat = [&](double& Fp, double a, double xpv) {
        const double dx = a - xpv, F = kF * lcosh(dg * a);
        const double r = dx > 1e-5 || dx < -1e-5 ? (F - Fp) / dx
                                                 : dcomp * std::tanh(dg * 0.5 * (a + xpv));
        Fp = F;
        return r;
    };
    auto satL = [&](double a, double xpv) { return sat(FpL, a, xpv); };
    auto satR = [&](double a, double xpv) { return sat(FpR, a, xpv); };
    const double wStep = 1.0 / (kDriveOsRampSec * sr_);
    for (int i = 0; i < n; i++) {
        const double mix = adaaStart + (adaaTarget - adaaStart) * ((double)(i + 1) / std::max(1, n));
        outL[i] = (float)fs.osL.run(inL[i], active, active, mix, wStep, satL);
        outR[i] = (float)fs.osR.run(inR[i], active, active, mix, wStep, satR);
    }
    fs.adaaMix = active ? adaaTarget : 0;

    // Finding 7: cutoff ramps in log2(Hz) space and k1 ramps linearly across
    // <=32-sample sub-blocks.
    const int ftype = fs.ftype;
    const double k1End = fs.k1;
    const double k1Start = fs.k1Prev > 0 ? fs.k1Prev : k1End;
    const double lc1 = fs.cutLogTarget;
    const double lc0 = fs.haveCutPrev ? fs.cutLogPrev : lc1;

    auto stage = [](float* buf, double* F, int o1, int at, int m,
                    double a1, double a2, double a3, auto sel) {
        double ic1 = F[o1], ic2 = F[o1 + 1];
        for (int i = at; i < at + m; i++) {
            const double x = buf[i];
            const double v3 = x - ic2;
            const double v1 = a1 * ic1 + a2 * v3;
            const double v2 = ic2 + a2 * ic1 + a3 * v3;
            ic1 = drumFlushDenormal(2 * v1 - ic1);
            ic2 = drumFlushDenormal(2 * v2 - ic2);
            buf[i] = (float)sel(x, v1, v2);
        }
        F[o1] = ic1; F[o1 + 1] = ic2;
    };
    const auto selLp = [](double, double, double v2) { return v2; };

    // One full pass over the chunk for one filter type, on its own state.
    auto runSvf = [&](float* bufL, float* bufR, double* F, int type, bool two) {
        for (int at = 0; at < n; at += 32) {
            const int m = std::min(32, n - at);
            const double u = (double)(at + m) / n;
            const double cut = std::exp2(lc0 + (lc1 - lc0) * u);
            const double k1 = k1Start + (k1End - k1Start) * u;
            const double gC = std::tan((kPi * cut) / sr_);
            const double a1 = 1 / (1 + gC * (gC + k1));
            const double a2 = gC * a1, a3 = gC * a2;
            const auto selBp = [k1](double, double v1, double) { return k1 * v1; };
            // DRUM_FILTER_TYPES: 0=LP12, 1=LP24, 2=BP12, 3=HP12, 4=NOTCH.
            const auto selHp = [k1](double x, double v1, double v2) { return x - k1 * v1 - v2; };
            const auto selNo = [k1](double x, double v1, double) { return x - k1 * v1; };
            for (int ch = 0; ch < 2; ch++) {
                float* buf = ch == 0 ? bufL : bufR;
                const int o1 = ch * 2;
                switch (type) {
                    case 0: case 1: stage(buf, F, o1, at, m, a1, a2, a3, selLp); break;
                    case 2:         stage(buf, F, o1, at, m, a1, a2, a3, selBp); break;
                    case 3:         stage(buf, F, o1, at, m, a1, a2, a3, selHp); break;
                    default:        stage(buf, F, o1, at, m, a1, a2, a3, selNo); break;
                }
            }
            if (two) {
                // Critically damped second stage (k2 = 2.0): delivers true 24 dB/oct
                // rolloff while keeping peak resonance bounded instead of stacking
                // two resonant peaks (+46 dB at res=0.999).
                constexpr double k2 = 2.0;
                const double a1_2 = 1 / (1 + gC * (gC + k2));
                const double a2_2 = gC * a1_2, a3_2 = gC * a2_2;
                for (int ch = 0; ch < 2; ch++)
                    stage(ch == 0 ? bufL : bufR, F, 4 + ch * 2, at, m, a1_2, a2_2, a3_2, selLp);
            }
        }
    };

    // Discrete-switch equal-power crossfade. A type change forks the state:
    // the outgoing type keeps running on svfOld while the incoming one takes
    // over svf, and the two are mixed equal-power over DR_SWITCH_FADE.
    if (fs.pFtype >= 0 && (fs.pFtype != ftype || fs.pTwoPole != fs.twoPole)) {
        std::copy(std::begin(fs.svf), std::end(fs.svf), std::begin(fs.svfOld));
        if (fs.twoPole && !fs.pTwoPole) {
            // Clear stale stage-2 state when entering LP24.
            fs.svf[4] = fs.svf[5] = fs.svf[6] = fs.svf[7] = 0.0;
        }
        fs.xfType = fs.pFtype;
        fs.xfTwoPole = fs.pTwoPole;
        fs.xfLen = std::max(1, (int)(DR_SWITCH_FADE * sr_));
        fs.xfLeft = fs.xfLen;
    }
    fs.pFtype = ftype;
    fs.pTwoPole = fs.twoPole;

    if (fs.xfLeft > 0) {
        // renderPad's scratch buffers are 128 samples, so n never exceeds that.
        float oldL[128], oldR[128];
        const int m = n;
        std::copy(outL, outL + m, oldL);
        std::copy(outR, outR + m, oldR);
        runSvf(oldL, oldR, fs.svfOld, fs.xfType, fs.xfTwoPole);
        runSvf(outL, outR, fs.svf, ftype, fs.twoPole);
        for (int i = 0; i < m; i++) {
            double wOut, wIn;
            switchWeights(fs.xfLeft, i, fs.xfLen, wOut, wIn);
            outL[i] = (float)(wOut * oldL[i] + wIn * outL[i]);
            outR[i] = (float)(wOut * oldR[i] + wIn * outR[i]);
        }
        fs.xfLeft = std::max(0, fs.xfLeft - m);
    } else {
        runSvf(outL, outR, fs.svf, ftype, fs.twoPole);
    }
    fs.cutLogPrev = lc1;
    fs.haveCutPrev = true;
    fs.k1Prev = k1End;
}

// ---- renderPad (js:385-454) ----
void DrumEngine::renderPad(PadVoice& v, int padI, float* L, float* R, int off, int n) noexcept {
    Mod m = padMod(padI, v);
    float* tmpL = tmpL_;
    float* tmpR = tmpR_;
    std::fill(tmpL, tmpL + n, 0.0f);
    std::fill(tmpR, tmpR + n, 0.0f);

    // oscillators, re-evaluated every 16-sample subblock with the pitch env
    double pDec = std::max(0.002, (double)param(dpid(padI, DP_PENV_DEC)));
    double pAmt = param(dpid(padI, DP_PENV_AMT));
    for (int at = 0; at < n; at += 16) {
        int count = std::min(16, n - at);
        double pe = pAmt * std::exp(-4.5 * (double)(v.t + at) / (pDec * sr_));
        renderOscLayer(v, padI, pe, m, tmpL, tmpR, at, count);
        renderSample(v.sample, padI, pe, m.posB, m.fineB, m.pitch,
                     tmpL, tmpR, at, count);
    }

    // noise: white -> one-pole tilt, level squared x 0.35
    double noiseLevel = clampd(param(dpid(padI, DP_NOISE_LEVEL)) + m.noise, 0.0, 1.0);
    double noiseGain = noiseLevel * noiseLevel * 0.35;
    if (noiseGain > 1e-6) {
        double color = clampd(param(dpid(padI, DP_NOISE_COLOR)), -1.0, 1.0);
        // Finding 9: the tilt coefficient is specified at 48 kHz; map the pole
        // so the noise color is identical at any rate (exact at 48 kHz).
        double a48 = 0.02 + (color + 1) * 0.49;
        double a = 1 - std::pow(1 - a48, 48000.0 / sr_);
        double y = v.noiseY;
        for (int i = 0; i < n; i++) {
            double w = rng_.next() * 2.0 - 1.0;
            y = drumFlushDenormal(y + (w - y) * a);
            float s = (float)(y * noiseGain);
            tmpL[i] += s; tmpR[i] += s;
        }
        v.noiseY = y;
    }

    // Fixed-Hz sine ring modulation (hoisted to complex phasor rotation).
    const double ringMix = clampd(param(dpid(padI, DP_RING_MIX)), 0.0, 1.0);
    if (ringMix > 1e-6) {
        const double ringFreq = clampd(param(dpid(padI, DP_RING_FREQ)), 20.0, sr_ * 0.45);
        const double ringInc = ringFreq / sr_;
        const double w = 2.0 * kPi * ringInc;
        const double cosInc = std::cos(w), sinInc = std::sin(w);
        const double theta0 = v.ringPhase * 2.0 * kPi;
        double rc = std::cos(theta0), rs = std::sin(theta0);
        constexpr double kSqrt2 = 1.41421356237309504880;
        for (int i = 0; i < n; ++i) {
            const double carrier = rs * kSqrt2;
            const float gain = (float)(1.0 + ringMix * (carrier - 1.0));
            tmpL[i] *= gain;
            tmpR[i] *= gain;
            const double nc = rc * cosInc - rs * sinInc;
            rs = rs * cosInc + rc * sinInc;
            rc = nc;
        }
        v.ringPhase = std::fmod(v.ringPhase + ringInc * n, 1.0);
    }

    // Filter with 3 ms equal-power crossfade on DP_FLT_ON toggle.
    const bool fltOn = std::fpclassify(param(dpid(padI, DP_FLT_ON))) != FP_ZERO;
    if (!v.f.hasOnPrev) {
        v.f.hasOnPrev = true;
        v.f.onPrev = fltOn;
        v.f.onXfLeft = 0;
    } else if (fltOn != v.f.onPrev) {
        if (fltOn) {
            std::fill(std::begin(v.f.svf), std::end(v.f.svf), 0.0);
            std::fill(std::begin(v.f.svfOld), std::end(v.f.svfOld), 0.0);
            v.f.osL.reset(); v.f.osR.reset(); v.f.adaaMix = 0;
            v.f.cutSm = 0; v.f.cutLogSm = 0; v.f.haveCutPrev = false; v.f.k1Prev = -1;
            v.f.pFtype = -1; v.f.xfLeft = 0;
        }
        v.f.onPrev = fltOn;
        v.f.onXfLen = std::max(1, (int)std::lround(DR_SWITCH_FADE * sr_));
        v.f.onXfLeft = v.f.onXfLen;
    }
    const float* srcL = tmpL;
    const float* srcR = tmpR;
    if (fltOn || v.f.onXfLeft > 0) {
        setupFilter(v.f, padI, m.cut, m.res, n);
        runFilter(v.f, tmpL, tmpR, fL_, fR_, param(dpid(padI, DP_FLT_DRIVE)), n);
        if (v.f.onXfLeft > 0) {
            for (int i = 0; i < n; ++i) {
                double wOut, wIn;
                switchWeights(v.f.onXfLeft, i, v.f.onXfLen, wOut, wIn);
                const double dryW = fltOn ? wOut : wIn;
                const double wetW = fltOn ? wIn : wOut;
                fL_[i] = (float)(dryW * tmpL[i] + wetW * fL_[i]);
                fR_[i] = (float)(dryW * tmpR[i] + wetW * fR_[i]);
            }
            v.f.onXfLeft = std::max(0, v.f.onXfLeft - n);
        }
        srcL = fL_; srcR = fR_;
    }

    double velGain = 1 - param(dpid(padI, DP_V2L)) * (1 - v.vel);
    double level = clampd(param(dpid(padI, DP_LVL)) + m.level, 0.0, 1.0);
    // m.level is block-rate (mod env) — ramp the gain across the chunk
    // (Finding 7); the DC pole is sr-derived (Finding 9).
    double lg1 = velGain * level * level;
    double lg0 = v.lgPrev >= 0 ? v.lgPrev : lg1;
    double dLg = (lg1 - lg0) / n;
    double pan = clampd(param(dpid(padI, DP_PAN)), -1.0, 1.0);
    double panA = ((pan + 1) * kPi) / 4;
    double panL = std::cos(panA), panR = std::sin(panA);
    const double chokeSlew = 1.0 - std::exp(-1.0 / (DR_CHOKE_SLEW * sr_));

    // Hoisted AHD amp envelope (replaces per-sample std::exp with recursive
    // ex *= rExp, matching worklet-drum.js).
    const double att = std::max(1.0, (double)param(dpid(padI, DP_AENV_ATT)) * sr_);
    const double hold = (double)param(dpid(padI, DP_AENV_HOLD)) * sr_;
    const double dec = std::max(1.0, (double)param(dpid(padI, DP_AENV_DEC)) * sr_);
    const double curve = (double)param(dpid(padI, DP_AENV_CURVE));
    const double decStart = att + hold;
    const double decEnd = decStart + dec;
    const double invDec = 1.0 / dec;
    const double rExp = std::exp(-4.5 * invDec);
    double ex = -1.0;

    for (int i = 0; i < n; i++) {
        const double xl = srcL[i], xr = srcR[i];
        const double yL = drumFlushDenormal(xl - v.dcxL + dcR_ * v.dcyL);   // per-voice DC block
        const double yR = drumFlushDenormal(xr - v.dcxR + dcR_ * v.dcyR);
        v.dcxL = xl; v.dcyL = yL;
        v.dcxR = xr; v.dcyR = yR;

        if (v.choking) {
            v.ampLevel = drumFlushDenormal(v.ampLevel * (1.0 - chokeCoef_));
            v.chokeSm = drumFlushDenormal(v.chokeSm + (v.ampLevel - v.chokeSm) * chokeSlew);
            if (v.chokeSm < 1e-4) {
                v.kill();
                break;
            }
        } else {
            const double t = (double)v.t + i;
            if (t < att) {
                v.ampLevel = t / att;
            } else if (t < decStart) {
                v.ampLevel = 1.0;
            } else if (t < decEnd) {
                const double td = t - decStart;
                if (ex < 0.0) ex = std::exp(-4.5 * td * invDec);
                else ex *= rExp;
                const double lin = 1.0 - td * invDec;
                v.ampLevel = lin + ((ex - kExpEnd) * kExpNorm - lin) * curve;
            } else {
                v.ampLevel = 0.0;
            }
        }
        const double amp = (v.choking ? v.chokeSm : v.ampLevel) * (lg0 + dLg * i);
        L[off + i] += (float)(yL * amp * panL);
        R[off + i] += (float)(yR * amp * panR);
    }
    v.lgPrev = lg1;

    v.t += n;
    if (v.active && !v.choking && (double)v.t >= decEnd && v.ampLevel < 1e-4) v.kill();
}

// ---- process (js:456-491). Chunks to <=128 samples so padMod's block-  ----
// ---- rate env matches the worklet's 128-sample process cadence, and    ----
// ---- additionally splits at step boundaries (samplesToNext) so steps   ----
// ---- fire sample-accurately regardless of the host buffer size.        ----
// Points a pad or group strip at its side-chain key for this chunk.
void DrumEngine::routeKey(DrumFx& fx, int pos, bool forGroup) noexcept {
    const int src = fx.keySource();
    if (src >= 1 && src <= DR_NPADS) {
        if (forGroup) fx.setKey(padDryDlyL_[src - 1], padDryDlyR_[src - 1]);
        else          fx.setKey(padDryL_[src - 1], padDryR_[src - 1]);
    } else if (src > DR_NPADS && src - DR_NPADS < KEY_CHANNELS) {
        const float* key = extKey_[(size_t)(src - DR_NPADS)];
        fx.setKey(key ? key + pos : nullptr, key ? key + pos : nullptr);
    } else {
        fx.setKey(nullptr, nullptr);
    }
}

void DrumEngine::render(float* outs[DR_NBUSES][2], int n) noexcept {
    for (int b = 0; b < DR_NBUSES; b++)
        for (int c = 0; c < 2; c++)
            std::fill(outs[b][c], outs[b][c] + n, 0.0f);

    // Findings 2 + J3: one acquire load of a raw pointer, held for the whole
    // call so setupOsc's cached data pointers stay valid even if the message
    // thread publishes a new set mid-block. The odd epoch published here is
    // what stops setTables from freeing the set under us. Oscillator pins keep
    // cached reads alive between calls; retired sets retain their final owner.
    renderEpoch_.fetch_add(1, std::memory_order_seq_cst);      // odd: in render
    curTables_ = tablesPtr_.load(std::memory_order_seq_cst);

    // Finding J1: start from the raw targets for everything that is not
    // smoothed, then hand the DSP the smoothed view; advanceSmoothers moves it
    // once per chunk below over a fixed time ramp independent of block size.
    beginBlockParams();

    // Host-locked mode: step times come from song position, not samplesToNext_.
    // Hosted clip mode owns the transport exclusively: it suppresses both
    // the host-transport-locked and internal-clock firing below so the
    // standalone sequencer and the hosted clip can never double-fire pads.
    const bool hostRun = hostPlaying_ && !hostClipMode_;
    double ppqPerSample = 0, samplesPerPpq = 0;
    if (hostRun) {
        ppqPerSample = hostBpm_ / 60.0 / sr_;
        samplesPerPpq = 1.0 / ppqPerSample;
        if (!hostSynced_) hostResync();
    }
    const bool internalRun = playing_ && !hostClipMode_;
    const bool polyRun = hasPolyRhythm() && (hostRun || internalRun);
    syncRhythmTempo();
    queueHits_ = polyRun || hostClipMode_;

    int pos = 0;
    while (pos < n) {
        int run = std::min(128, n - pos);
        if (hostRun) {
            // Fire every step due at/before pos; split the run at the next one.
            for (;;) {
                if (polyRun) {
                    if (!rhythmHasNext_) {
                        const double endBeat = hostPpq_ + (pos + run) * ppqPerSample;
                        if (rhythmScheduler_.nextEvent(endBeat - 1.0e-12, rhythmNext_))
                            rhythmHasNext_ = true;
                    }
                    if (rhythmHasNext_) {
                        const double eventPos = (rhythmNext_.beat - hostPpq_) / ppqPerSample;
                        if (eventPos <= pos + 1.0e-9) {
                            fireRhythmEvent(rhythmNext_);
                            rhythmHasNext_ = false;
                            continue;
                        }
                        if (eventPos - pos < run)
                            run = std::max(1, (int)std::ceil(eventPos - pos));
                    }
                }
                long fireAt = (long)std::ceil(
                    (hostStepPpq(hostNextK_) - hostPpq_) * samplesPerPpq - 1e-9);
                if (fireAt <= pos) { fireHostStep(hostNextK_++); continue; }
                if (fireAt - pos < run) run = (int)(fireAt - pos);
                break;
            }
        } else if (internalRun) {                    // js:465-469
            if (polyRun) {
                if (!rhythmHasNext_) {
                    const double bpm = effectiveBpm();
                    const auto endFrame = static_cast<std::int64_t>(rhythmFrame_)
                        + pos + run;
                    const double endBeat = rhythmMapBeat_
                        + (double)(endFrame - static_cast<std::int64_t>(rhythmMapFrame_))
                            * bpm / (60.0 * sr_);
                    if (rhythmScheduler_.nextEvent(endBeat - 1.0e-12, rhythmNext_))
                        rhythmHasNext_ = true;
                }
                if (rhythmHasNext_) {
                    const auto eventFrame = rhythmNext_.sample;
                    const auto nowFrame = static_cast<std::int64_t>(rhythmFrame_) + pos;
                    if (eventFrame <= nowFrame) {
                        fireRhythmEvent(rhythmNext_);
                        rhythmHasNext_ = false;
                        continue;
                    }
                    if (eventFrame - nowFrame < run)
                        run = std::max(1, (int)std::min<std::int64_t>(
                            run, eventFrame - nowFrame));
                }
            }
            if (samplesToNext_ <= 0) fireStep((double)rhythmFrame_ + pos);
            run = std::min(run, (int)std::ceil(samplesToNext_));
        } else if (hostClipMode_) {
            // At most one fire per quantum (ClipHost contract). DR-1 pads
            // are one-shot voices with no gate to release on Stop/swap
            // (worklet-drum.js hostTick/clipFire never touch a sounding
            // pad). The timing helper also hands off pending automation.
            if (autoPlayer_.active()) run = std::min(run, 128 - (int)((int64_t)hostFrame_ % 128));
            run = renderClipTiming(hostFrame_, run);
        }
        if (hostClipMode_) tickAutomation();
        else if (sequenceAuto_ && (sequenceAuto_->count > 0 || sequenceAutoRunning_)) {
            // Standalone lanes: frames since play on the internal clock, or the
            // host song position when the host transport drives the sequencer.
            const bool running = (hostRun || internalRun) && sequenceAuto_->count > 0;
            const double bpm = hostRun ? hostBpm_ : effectiveBpm();
            const double frame = hostRun ? std::max(0.0, hostPpq_ + pos * ppqPerSample) * 60.0 / bpm * sr_
                                         : (double)rhythmFrame_ + pos;
            tickSequenceAutomation(running, frame, bpm);
        }
        flushSequencerHits();
        // Finding J1: the chunk length is now known, so move every smoother by
        // exactly this many samples and re-derive the FX coefficients from the
        // result. setParams is skipped for a pad whose values did not move, so
        // a static patch costs one memcmp per pad per chunk.
        advanceSmoothers(run);
        if (padFxEnabled_) {
            for (auto& fx : padFx_) fx.setLabTempo(effectiveBpm());
            for (auto& fx : groupFx_) fx.setLabTempo(effectiveBpm());
            for (int i = 0; i < DR_NPADS; ++i) {
                const int b = dpid(i, DP_FXDRIVE_ON);
                if (std::memcmp(&fxSeen_[(size_t)i][0], &ps_[(size_t)b],
                                kNFxFields * sizeof(float)) != 0) {
                    std::memcpy(&fxSeen_[(size_t)i][0], &ps_[(size_t)b],
                                kNFxFields * sizeof(float));
                    padFx_[(size_t)i].setParams(ps_, i);
                }
            }
            const int groupBase = dgfx(DP_FXDRIVE_ON);
            if (std::memcmp(groupFxSeen_.data(), &ps_[(size_t)groupBase],
                            kNFxFields * sizeof(float)) != 0) {
                std::memcpy(groupFxSeen_.data(), &ps_[(size_t)groupBase],
                            kNFxFields * sizeof(float));
                for (auto& fx : groupFx_) fx.setGroupParams(ps_);
            }
            for (auto& bo : busOut_) bo.setParams(ps_);   // Finding D1
        }

        for (int b = 0; b < DR_NBUSES; ++b) {
            std::fill(verbInL_[b], verbInL_[b] + run, 0.0f);
            std::fill(verbInR_[b], verbInR_[b] + run, 0.0f);
        }

        if (!padFxEnabled_) {
            for (int i = 0; i < DR_NPADS; i++) {
                PadVoice& v = voices_[(size_t)i];
                PadVoice& tl = tails_[(size_t)i];   // Finding D2: retrigger fade-out
                PadVoice& fd = fades_[(size_t)i];   // retrigger collision fade-out
                if (!v.active && !tl.active && !fd.active) continue;
                const int out = std::max(0, std::min(DR_NBUSES - 1, (int)param(dpid(i, DP_OUT))));
                if (tl.active) renderPad(tl, i, outs[out][0], outs[out][1], pos, run);
                if (fd.active) renderPad(fd, i, outs[out][0], outs[out][1], pos, run);
                if (v.active) renderPad(v, i, outs[out][0], outs[out][1], pos, run);
            }
            if (kickKeyOut_) std::fill(kickKeyOut_ + pos, kickKeyOut_ + pos + run, 0.0f);
        }
        // Dry pads first (web renderFx keyDry copies), then the insert chains.
        for (int i = 0; padFxEnabled_ && i < DR_NPADS; i++) {
            PadVoice& v = voices_[(size_t)i];
            PadVoice& tl = tails_[(size_t)i];   // Finding D2: retrigger fade-out
            PadVoice& fd = fades_[(size_t)i];   // retrigger collision fade-out
            std::fill(padDryL_[i], padDryL_[i] + run, 0.0f);
            std::fill(padDryR_[i], padDryR_[i] + run, 0.0f);
            if (tl.active) renderPad(tl, i, padDryL_[i], padDryR_[i], 0, run);
            if (fd.active) renderPad(fd, i, padDryL_[i], padDryR_[i], 0, run);
            if (v.active) renderPad(v, i, padDryL_[i], padDryR_[i], 0, run);
            // Delay dry key by kDriveLatency (35 samples) so the post-padFX
            // group compressor side-chain aligns sample-accurately with the bus.
            for (int s = 0; s < run; ++s) {
                padKeyDlyL_[(size_t)i].write(padDryL_[i][s]);
                padKeyDlyR_[(size_t)i].write(padDryR_[i][s]);
                padDryDlyL_[i][s] = padKeyDlyL_[(size_t)i].read((double)(kDriveLatency + 1));
                padDryDlyR_[i][s] = padKeyDlyR_[(size_t)i].read((double)(kDriveLatency + 1));
            }
        }
        // Web renderFx: the kit's output gain (master.volume^2 * 1.6) makes a
        // KICK key as strong as the kick in the drum track.
        if (padFxEnabled_ && kickKeyOut_) {
            const float vol = param(DG_MASTER_VOLUME), g = 0.5f * vol * vol * 1.6f;
            for (int s = 0; s < run; ++s) kickKeyOut_[pos + s] = g * (padDryL_[0][s] + padDryR_[0][s]);
        }
        const bool capture = padFxEnabled_ && padCaptureOn_.load(std::memory_order_relaxed);
        for (int i = 0; padFxEnabled_ && i < DR_NPADS; i++) {
            std::copy(padDryL_[i], padDryL_[i] + run, padL_);
            std::copy(padDryR_[i], padDryR_[i] + run, padR_);
            std::fill(verbSendL_, verbSendL_ + run, 0.0f);
            std::fill(verbSendR_, verbSendR_ + run, 0.0f);
            // Each pad owns a continuous insert chain, including its delay
            // tail. Reverb is sent to the shared network below so pads on the
            // same output bus share one tail.
            routeKey(padFx_[(size_t)i], pos, false);
            padFx_[(size_t)i].processInsert(padL_, padR_, verbSendL_, verbSendR_, run);
            if (capture) {
                float mono[128];
                for (int s = 0; s < run; ++s) mono[s] = 0.5f * (padL_[s] + padR_[s]);
                (*padCapture_)[(size_t)i].write(mono, nullptr, run);
            }
            int out = std::max(0, std::min(DR_NBUSES - 1, (int)param(dpid(i, DP_OUT))));
            for (int s = 0; s < run; ++s) {
                outs[out][0][pos + s] += padL_[s];
                outs[out][1][pos + s] += padR_[s];
                verbInL_[out][s] += verbSendL_[s];
                verbInR_[out][s] += verbSendR_[s];
            }
        }
        // Shared reverb receives the summed pad sends, then the bus gain/DC/
        // limiter runs once per output, matching the web graph.
        for (int b = 0; b < DR_NBUSES; ++b) {
            double sizeAcc = 0, sizeW = 0;
            for (int i = 0; i < DR_NPADS; ++i) {
                const auto& fx = padFx_[(size_t)i];
                if (fx.isIdle()) continue; // web excludes a gated pad from the mean
                const int base = dpid(i, 0);
                const int out = std::max(0, std::min(DR_NBUSES - 1, (int)param(base + DP_OUT)));
                if (out != b) continue;
                const double w = std::max(0.0, (double)fx.reverbSendWeight());
                sizeAcc += w * fx.reverbSize(); sizeW += w;
            }
            if (sizeW > 0) reverbs_[(size_t)b].setSize((float)(sizeAcc / sizeW));
            reverbs_[(size_t)b].process(verbInL_[b], verbInR_[b], outs[b][0] + pos, outs[b][1] + pos, run);
        }
        // The group strip follows each output sum (one logical global strip;
        // five independent instances preserve routed MAIN/AUX streams). Then
        // master gain, DC block and the safety limiter run once per bus.
        if (padFxEnabled_)
            for (int b = 0; b < DR_NBUSES; ++b) {
                routeKey(groupFx_[(size_t)b], pos, true);
                groupFx_[(size_t)b].process(outs[b][0] + pos, outs[b][1] + pos, run);
            }
        if (padFxEnabled_)
            for (int b = 0; b < DR_NBUSES; ++b)
                busOut_[(size_t)b].process(outs[b][0] + pos, outs[b][1] + pos, run);

        if (internalRun) samplesToNext_ -= run;      // js:475
        if (hostClipMode_) hostFrame_ += run;
        pos += run;
    }
    if (internalRun || hostRun) rhythmFrame_ += (std::uint64_t)n;
    queueHits_ = false;
    if (hostRun) {
        hostEndPpq_ = hostPpq_ + n * ppqPerSample;
        hostPpq_ = hostEndPpq_;
    }

    curTables_ = nullptr;
    renderEpoch_.fetch_add(1, std::memory_order_seq_cst);      // even: out of render
    // Keys are per call: never keep a caller's pointers past this render.
    extKey_.fill(nullptr);
    kickKeyOut_ = nullptr;

    for (int p=0;p<DR_NPADS;++p) if (!voices_[(size_t)p].active) vizCut[(size_t)p] = -1;
    const PadVoice& v = voices_[(size_t)sel_];
    vizA = v.active ? (float)v.oA.posSm : -1.0f;
    const auto& samples = drumOneShots();
    vizB = v.active && v.sample.index >= 0 && v.sample.index < (int)samples.size()
        ? (float)clampd(v.sample.pos / std::max(1, samples[(size_t)v.sample.index].length - 1), 0.0, 1.0)
        : -1.0f;
    vizEnv = v.active ? (float)v.ampLevel : 0.0f;
}

} // namespace fable
