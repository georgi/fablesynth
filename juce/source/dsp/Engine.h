// FableSynth DSP core — C++ port of src/engine/worklet.js.
// 8-voice polyphonic wavetable engine: 2 morphing oscillators (unison), sub +
// noise, dual per-voice filter (SVF / comb / vowel) with ADAA drive, 2 ADSR
// envelopes, 2 LFOs, a 16-slot mod matrix, glide and voice stealing.
//
// JUCE-independent on purpose: the engine is a plain C++ object so it can be
// driven by the plugin AND exercised by a headless test harness.
#pragma once
#include "LfoClock.h"
#include "ClipAutomation.h"

#include "ClipHost.h"
#include "NoteSeq.h"
#include "Params.h"
#include "Wavetables.h"
#include "DriveOs.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace fable {

constexpr int NVOICES  = 8;
constexpr int MAXUNI   = 16;
// The comb delay is sized in prepare() to a power of two >= sr / 20 + 4.
// This is merely the safe power-of-two minimum for an unprepared engine (4-point
// Cubic Hermite interpolation requires at least 4 samples).
constexpr int COMB_MIN_CAPACITY = 4;

// Fast deterministic RNG (xorshift32) — replaces Math.random() for noise,
// start-phase randomisation and S&H. Deterministic => reproducible tests.
struct Rng {
    uint32_t s = 0x9e3779b9u;
    inline float next() noexcept { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return (s >> 8) * (1.0f / 16777216.0f); }
};

// Minimum mod-envelope attack on a mono retrigger (worklet RETRIGGER_SOFT_SEC).
constexpr double kRetriggerSoftSec = 0.004;

class Env {
public:
    int    state = 0;
    double level = 0, s = 0.8;
    double ca = 0.01, cd = 0.001, cr = 0.001;
    // Finding J6: the voice-steal fade was a fixed 0.12 per sample, i.e. a
    // 1.5 ms fade at 48 kHz that halved at 96 kHz. Derived from the time
    // constant below it is sample-rate invariant (and 0.12007 at 48 kHz, so
    // the 48 kHz behaviour is unchanged).
    double cs = 0.12;
    void   set(double a, double d, double sus, double r, double sr) noexcept;
    // CURVE model (worklet Env.setModel); call after set() with the same times.
    void   setModel(int model, double a, double d, double r, double hold, double ac, double dc, double rc, double sr) noexcept;
    void   trigger() noexcept { state = 1; x = 0; from = level; caSoft = 0; iaSoft = 0; }
    // Slows this attack to at least `sec` (worklet Env.softAttack): used on a
    // mono retrigger under a sounding voice, cleared when the attack ends.
    void   softAttack(double sec) noexcept {
        if (state != 1) return;
        const double sr = sr_ > 0 ? sr_ : 48000.0; // the rate of the last set()
        caSoft = std::min(ca, 1.0 - std::exp(-1.0 / (sec * sr)));
        iaSoft = std::min(ia, 1.0 / std::max(1.0, sec * sr));
    }
    void   release() noexcept { if (state != 0) { state = 4; x = 0; from = level; } }
    void   kill() noexcept    { state = 0; level = 0; }
    double process() noexcept;
    // Block advance for block-rate consumers. Idle (0) and sustain (3) are
    // fixed points of process(), so they skip the loop — exact, not approximate.
    double processBlock(int n) noexcept {
        if (state == 0) return level;
        if (state == 3) { level = s; return level; }
        for (int i = 0; i < n; i++) process();
        return level;
    }
private:
    double processCurve() noexcept;
    double a_ = -1, d_ = -1, r_ = -1, sr_ = -1; // last-set values (coef cache key)
    int    model_ = 0;
    double x = 0, from = 0;            // CURVE segment phase and start level
    double caSoft = 0, iaSoft = 0;     // per-trigger attack override (softAttack)
    double ia = 1, ih = 1, id = 1, ir = 1, hold_ = 0;
    double ac_ = -1, dc_ = -1, rc_ = -1, pa = 1, pd = 1, pr = 1; // -1: compute on first set
};

class Lfo {
public:
    LfoClock clock;
    double phase = 0, hold = 0;
    long   elapsed = 0;                 // samples since reset (for rise/fade-in)
    Rng*   rng = nullptr;
    void   reset() noexcept { clock.reset(); phase = 0; hold = rng->next() * 2 - 1; elapsed = 0; }
    // Reads frac(phase + off). `shapeBlock` is the LFO's drawn-shape params
    // (LfoXField: count, then points) for the CUSTOM shape.
    double valueOff(int shape, double off, const float* shapeBlock) const noexcept;
    double riseGain(double riseSec, double sr) const noexcept {
        return riseSec <= 0 ? 1.0 : std::min(1.0, (double)elapsed / (riseSec * sr));
    }
    // `oneshot` runs a single cycle from the note start, then holds its end.
    void   advance(double rate, int n, double sr, bool oneshot = false) noexcept;
};

// Everything one filter run needs EXCEPT the comb delay lines. Split out for
// finding J2: a discrete switch (filter type, route, on/off) freezes a copy of
// this and renders the old configuration alongside the new one for one short
// crossfade, and the delay lines are far too large to copy on the audio thread.
struct FilterCore {
    int    ftype = 0; bool twoPole = false;
    double svf[8]  = {0};   // 2 stages x 2 ch x (ic1, ic2)
    double fmt[12] = {0};   // formant ZDF-SVF: 2 ch x 3 bands x (ic1, ic2)
    DriveOs2 osL, osR;                 // 2x drive oversampler + ADAA history per channel
    double drive = 0;                  // ADAA drive amount for this run
    double driveMix = 0, driveMixTarget = 0; // dry <-> ADAA transition state
    double cutSm = 0;                  // smoothed cutoff in Hz (also feeds vizCut)
    double cutLogSm = -1.0;            // smoothed cutoff in log2(Hz) space
    // k1 damps SVF stage 1, k2 stage 2. They differ only for LP24, where the
    // resonance now lives in ONE stage (finding B3); every other type sets
    // k2 == k1 and uses stage 1 alone.
    double k1 = 0, k2 = 0;
    double k1Prev = -1.0, k2Prev = -1.0;
    double cutTarget = 0, cutPrev = -1;    // chunk cutoff ramp (Finding 7)
    double combLen = 2, combFb = 0, combLenPrev = -1;
    int    combW = 0;                  // write index into FilterState's lines
    double fmtFreq[3] = {730, 1090, 2440};
    double fmtFreqPrev[3] = {-1, -1, -1};
    double fmtK = 0.5, fmtKPrev = -1.0;
    double famp[3] = {0};
    void   reset() noexcept;
};

struct FilterState {
    FilterCore c;                      // live configuration
    FilterCore old;                    // frozen pre-switch copy (J2 crossfade)
    // Allocated only by Engine::prepare(), never from render(). Sized to a
    // power of two >= ceil(sr/20) + 4 so reads wrap via unsigned bitmask.
    std::vector<float> combL, combR;
    uint32_t combMask = 0;
    void   prepare(int combCapacity);
    void   reset() noexcept;
};

struct EngineTable;

struct OscState {
    double phases[MAXUNI] = {0};
    double incs[MAXUNI]   = {0};
    double ratios[MAXUNI] = {0};
    float  gl[MAXUNI]     = {0};
    float  gr[MAXUNI]     = {0};
    int    uni = 1;
    int    off0 = 0, off1 = 0, off0b = 0, off1b = 0;
    double mipBlend = 0, ft = 0, gain = 0;
    double sumW2 = 0;
    int    cacheUni = -1;
    double cacheDet = 0, cacheSpr = 0, cacheBlend = 0, cachePan = 0;
    int    mask = 0, size = 0;
    const float* data = nullptr;
    // Pins the table between render calls, including the frozen fade side.
    // Retired sets retain the final owner so destruction stays off audio.
    std::shared_ptr<const EngineTable> tableOwner;
    double posSm = -1;
    // Which table slot / on-state this state was last configured for. A change
    // in either freezes a copy of the whole OscState and crossfades it out
    // against the new one (finding J2), so table switches do not click.
    int    tableIdx = -1;
    bool   wasOn = false;
    // Previous chunk's targets for the intra-chunk ramps (Finding 7): phase
    // increments, morph fraction and pan/level gain products are interpolated
    // from these to the current values across each render chunk.
    double pIncs[MAXUNI] = {0};
    float  pGl[MAXUNI] = {0};
    float  pGr[MAXUNI] = {0};
    double pFt = 0;
    int    pOff0 = -1, pUni = -1;
    bool   havePrev = false;
    // Warp: mode, map parameter and mip factor for this chunk, the previous
    // chunk's values for the per-sample ramp, and the mode the state was last
    // configured for (a change crossfades like a table switch).
    int    warp = 0, pWarp = 0, warpSel = -1;
    double warpW = 0, wf = 1, pWarpW = 0, pWf = 1;
    // Modulator role (the other oscillator's FM/AM/RM): a clean centre voice
    // with its own phase. cinc is the undetuned increment; modOk marks the
    // table state as valid for this chunk.
    double cinc = 0, pCinc = -1, mph = 0;
    double pModFt = 0;
    int    pModOff0 = -1;
    bool   modOk = false;
};

class Voice {
public:
    int    note = 60; double vel = 1; bool gate = false; bool sustained = false; long age = 0;
    double pitch = 60, velGain = 0;
    // Note queued behind a steal fade (Env state 5); fired by renderBlock once
    // the fading voice reaches silence. Mirrors the worklet's voice.pending.
    bool   hasPending = false;
    int    pendNote = 60; double pendVel = 1, pendStart = 60;
    uint64_t pendAge = 0;              // clock stamp when queued; oldest is replaced first
    Env    ampEnv, modEnv, modEnv2;
    Lfo    lfo1, lfo2, lfo3, lfo4;
    double rand = 0;                   // RANDOM source: one unipolar draw per note
    OscState oA, oB;
    double subPhase = 0, subIncPrev = -1;
    double subOnSm = -1.0, noiseOnSm = -1.0; // 3 ms click-free SUB_ON / NOISE_ON smoothing
    double pb[7] = {0};                // pink noise filter state
    FilterState f1, f2;
    double dcxL = 0, dcxR = 0, dcyL = 0, dcyR = 0;
    double ampFacPrev = -1;            // AMP-mod factor ramp start (Finding 7)
    double ampSm = 0;                  // declick-slewed amp env level (AMP_SLEW_SEC)
    double velSm = -1;                 // slewed velGain (VEL_SLEW_SEC); -1 = note from silence

    // ---- discrete-switch crossfades (finding J2) ----
    // Filter section: the topology actually rendered last chunk, the frozen
    // pre-switch topology, and the samples left in the fade. While fading, the
    // whole section runs twice (old cores + old topology, new cores + new
    // topology) and the two are equal-power mixed.
    bool   fHave = false;
    int    fRoute = -1;  bool fOn1 = false, fOn2 = false;   // last rendered
    int    oRoute = -1;  bool oOn1 = false, oOn2 = false;   // frozen
    int    fXfRemain = 0, fXfLen = 0;
    // Oscillators: a frozen copy keeps playing the old table for one fade.
    OscState oldA, oldB;
    int    aXfRemain = 0, aXfLen = 0, bXfRemain = 0, bXfLen = 0;
    // Sub oscillator shape (sine <-> square).
    int    subShapePrev = -1, subShapeOld = -1, subXfRemain = 0, subXfLen = 0;

    // A voice sounds until its slewed amp level is silent too.
    bool   active() const noexcept { return ampEnv.state != 0 || ampSm > 1e-4; }
    // modRng feeds LFO 3/4 and RANDOM, separate from rng so the appended
    // modulators leave every existing patch's random draws unchanged.
    // randA/randB: random oscillator start phases (false = phase 0, for a
    // single-voice FM/AM/RM carrier; see Engine::phaseRand).
    void   noteOn(int n, double v, double startPitch, long a, Rng& rng, Rng& modRng,
                  bool randA = true, bool randB = true) noexcept;
    // Mono note change without legato: restart envelopes, per-note LFOs and
    // RANDOM; keep oscillator phase and filter state (worklet Voice.retrigger).
    void   retrigger(int n, double v, Rng& modRng) noexcept {
        note = n; vel = v; sustained = false; velGain = 0.25 + 0.75 * v * v;
        ampEnv.trigger(); modEnv.trigger(); modEnv2.trigger();
        // The voice is sounding: restart the mod envelopes over kRetriggerSoftSec.
        modEnv.softAttack(kRetriggerSoftSec); modEnv2.softAttack(kRetriggerSoftSec);
        lfo1.reset(); lfo2.reset(); lfo3.reset(); lfo4.reset(); rand = modRng.next();
    }
    void   noteOff() noexcept { gate = false; sustained = false; ampEnv.release(); modEnv.release(); modEnv2.release(); }
    void   kill() noexcept    { gate = false; sustained = false; hasPending = false; ampEnv.kill(); modEnv.kill(); modEnv2.kill(); ampSm = 0; velSm = -1; }
};

// Engine table view — mirrors the worklet's {frames,mips,size,mask,data}.
// Shares the source table's sample data (src keeps it alive): swapping the
// pool moves pointers, never the multi-MB float pyramids.
struct EngineTable {
    int frames = 0, mips = 0, size = 0, mask = 0;
    const float* data = nullptr; // = src->data.data(); nullptr marks an empty slot
    TablePtr src;
};

class Engine {
public:
    void prepare(double sampleRate);
    void setTables(std::vector<TablePtr> tables);
    // Free every retired table set the audio thread has provably finished with.
    // Message thread only; setTables() calls it, and a host may call it from a
    // timer so retired sets do not linger while the UI is idle (finding J3).
    void collectRetiredTables();
    size_t retiredTableSetCount() const { return retired_.size(); }
    // Direct (snapped) parameter access — preset loads, state restore and the
    // offline harness. Both arrays move together so the smoothers below have
    // nothing to chase.
    void setParam(int id, float v) { if (autoPlayer_.hold(id, v)) return; p_[(size_t)id] = ps_[(size_t)id] = pt_[(size_t)id] = rampTarget_[(size_t)id] = v; }
    void setParams(const ParamArray& p) { p_ = ps_ = pt_ = rampTarget_ = autoPlayer_.protect(p, p_); }
    // NOTE: an engine driven by paramTargets() must not also be written through
    // params() — the ramp would pull the direct write back to the last target.
    // Nothing does today: the plugin uses paramTargets() exclusively and SQ-4
    // (which loads whole patches) uses params() exclusively.
    float automationValue(int id) const { return autoPlayer_.isHeld(id) ? p_[(size_t)id] : std::numeric_limits<float>::quiet_NaN(); }
    bool isAutoHeld(int id) const noexcept { return autoPlayer_.isHeld(id); }
    bool holdAutomatedParam(int id, float value) { return autoPlayer_.hold(id, value); }
    bool hasClipAutomation() const { return autoPlayer_.active(); }
    bool takeAutomationFxDirty() { const bool dirty = autoFxDirty_; autoFxDirty_ = false; return dirty; }
    void setAutomationTrace(AutoPlayer::Trace trace, void* context) { autoPlayer_.setTrace(trace, context); }
    size_t automationCapacity() const { return autoPlayer_.capacity(); }
    ParamArray& params() { return p_; }

    // ---- host-automation smoothing (finding J1) ----
    // The processor writes the APVTS snapshot HERE once per host block; the
    // engine then pulls every continuous parameter toward its target once per
    // <=128-sample render chunk, so an automated cutoff no longer steps once
    // per host block. Touching this accessor switches the engine into the
    // smoothed path (params()/setParams() stay snapped, so no test or preset
    // load ramps). Discrete parameters (Int/Enum/Bool and the sequencer clock)
    // always snap; every continuous one ramps to its target across the render
    // call — linearly for gains/pan/pos, geometrically (constant octaves per
    // second) for cutoff/rate/time — capped at PARAM_RAMP_MAX_SEC so an
    // oversized offline block does not stretch the move across the whole
    // buffer. Interpolating across the block IS what a block-rate value means,
    // so at any normal block size the parameter is continuous per sample and
    // leaves no line at the block rate.
    ParamArray& paramTargets() { smoothParams_ = true; return pt_; }
    static constexpr double PARAM_RAMP_MAX_SEC = 0.050;
    // Narrow native-test hooks for the prepare-time comb allocation and the
    // target-ramp clock. Neither exposes mutable DSP state.
    int combCapacity() const { return combCapacity_; }
    float smoothedParam(int id) const { return p_[(size_t)id]; }
    void advanceParamSmoothingForTesting(int n);
    int paramRampPositionForTesting() const { return rampPos_; }
    // Voices holding a started, gated note (queued steal notes not counted).
    const Voice* newestGatedVoiceForTesting() const {
        const Voice* best = nullptr;
        for (const auto& v : voices_) if (v.gate && (!best || v.age > best->age)) best = &v;
        return best;
    }
    int gatedVoiceCountForTesting() const {
        int c = 0;
        for (const auto& v : voices_) if (v.gate && !v.hasPending) c++;
        return c;
    }
    const std::array<Voice, NVOICES>& voicesForTesting() const noexcept { return voices_; }
    const Lfo& globalLfoForTesting(int idx) const noexcept {
        return idx == 1 ? gLfo2_ : idx == 2 ? gLfo3_ : idx == 3 ? gLfo4_ : gLfo1_;
    }
    double bpmForTesting() const noexcept { return bpm_; }
    long polyKForTesting() const noexcept { return polyK_; }
    double earliestSeqOffForTesting() const noexcept { return seqEarliestOff(); }

    void noteOn(int note, double vel) noexcept;
    void noteOff(int note) noexcept;
    void sustainPedal(bool down) noexcept;
    void allNotesOff() noexcept;
    void reset() noexcept;
    void pitchBend(double semis) noexcept { bend_ = std::isfinite(semis) ? semis : 0.0; }
    // Clamp to a sane musical range; non-finite or <=1 falls back to 120. The
    // upper bound keeps a degenerate host tempo from making the per-block LFO
    // phase step exceed a cycle.
    void setBpm(double b) noexcept { bpm_ = (std::isfinite(b) && b > 1.0) ? std::min(b, 1000.0) : 120.0; }
    // Host transport for synced-LFO phase locking: ppq = quarter notes since the
    // song origin, playing = host transport running. When playing, a synced
    // free-run LFO derives its phase from ppq so it lines up with the downbeat.
    // ppq is sanitised so a non-finite host position can't latch a NaN phase.
    void setTransport(double ppq, bool playing) noexcept { ppq_ = std::isfinite(ppq) ? ppq : 0.0; playing_ = playing; }
    void panic() noexcept { for (auto& v : voices_) v.kill(); seqOffCount_ = 0; seqOnCount_ = 0; seqLastNote_ = -1; heldN_ = 0; sustain_ = false; }

    // ---- note sequencer (port of worklet.js seqRead/seqGateOff/seqFire).
    // 16 steps x 4 chained patterns firing noteOn/noteOff into the polyphonic
    // voice allocator. Each on-step gates for its own `duration` 16th-steps via
    // a per-note off queue (seqScheduleOff), so overlapping notes ring
    // concurrently — matching the web worklet's poly seqOffQueue; accents fire
    // velocity SEQ_ACCENT_VEL vs SEQ_PLAIN_VEL so VELO mod routes respond.
    void setSequenceAutomation(const AutoBank* bank) noexcept {
        if (!sequenceAuto_) return;
        if (bank) *sequenceAuto_=*bank; else sequenceAuto_->count=0;
        if (sequenceAutoRunning_) autoPlayer_.update(sequenceAuto_.get(),false);
    }
    bool hasSequenceAutomation() const noexcept { return sequenceAuto_ && sequenceAuto_->count>0; }
    double sequenceAutomationSteps() const noexcept { return seqIsPlaying() ? seqSongPos_/((60/seqEffectiveBpm()/4)*sr_) : -1; }
    void seqPlay() noexcept;                        // worklet 'play' (yields to a rolling host)
    void setArp(const ArpPattern&) noexcept;
    // Standalone scale mode (worklet 'scale'): written notes snap to this map
    // at chainPos * 16 + step; length 0 = OFF.
    void setSeqScale(const ScaleMap& m) noexcept { seqScale_ = m; }
    // Standalone melodic POLY (worklet.js 'sequenceRhythm'): one clock plays the
    // first `steps` cells of bar one, on the swung 1/16 grid or FIT into
    // `cycleBeats` straight slots. A timing-mode change re-phases from the song
    // position; ignored while a hosted clip owns the transport.
    void setSequenceRhythm(const SequenceRhythm&) noexcept;
    void seqStop() noexcept;                        // worklet 'stop'
    // SEQUENCER tab LED: off keeps the clock (step display, synced LFOs) but
    // fires no pattern notes. The arp path ignores it.
    void setSeqEnabled(bool on) noexcept { if (!on && seqEnabled_ && !arp_.enabled) seqGateOff(); seqEnabled_ = on; }
    bool seqIsPlaying() const noexcept { return seqPlaying_ || seqHostPlaying_; }
    void setSeqPatterns(const uint8_t* data, int n) noexcept; // n must be SEQ_PATTERN_BYTES; copies
    void setSeqChain(const int* list, int n) noexcept;        // ignores empty; clamps entries + chainPos (no heap alloc)
    void setBpmOverride(double bpm) noexcept;                 // host tempo wins over SEQ_BPM; <= 0 clears
    int  seqCurrentStep() const noexcept { return seqStep_; } // -1 when stopped
    int  seqChainLength() const noexcept { return seqChainLen_; }
    int  seqCurrentPattern() const noexcept { return seqChain_[(size_t)seqChainPos_]; }
    // The most recent MIDI note the sequencer (standalone or hosted-clip) fired
    // while any seq note is still sounding, -1 when none — backed by the
    // per-note off queue, so this observes hosted-clip mode too (test/UI).
    int  seqCurrentNote() const noexcept { return seqOffCount_ > 0 ? seqLastNote_ : -1; }
    // Number of seq-fired notes still sounding (pending their per-note off).
    int  seqPendingOffCount() const noexcept { return seqOffCount_; }

    // Host transport lock (same contract as BassEngine::setHostTransport):
    // while the host is rolling with a song position, absolute 16th k fires at
    //   p(k) = k*0.25 + (k odd ? swing*SEQ_SWING_MAX*0.25 : 0) ppq,
    // the pattern is chain[(k/16) % seqChainLen_], and k < 0 never fires.
    void setSeqHostTransport(double ppq, double bpm, bool playing) noexcept;

    // ---- SQ-4 hosted-clip mode (docs/sq4-clips.md §6) ----
    // While on, seqPlay()/seqStop() and host-transport seq firing are
    // suppressed (guarded by hostClipMode_) so the standalone sequencer and
    // the hosted clip can never double-fire the same voice slot; the
    // standalone render path is otherwise byte-identical when this is off.
    void setHostClipMode(bool on, int maxBlock = 0) {
        hostClipMode_ = on;
        // Reserve the clip host's buffers so no launch/update/tick allocates on
        // the audio thread (8192 covers SQ_MAX_BARS of the 8-note WT-1 clip
        // format; the event headroom is sized to maxBlock — see hostMaxEvents).
        if (on) { autoPlayer_.prepare(); clipHost_.prepare(SQ_MAX_BARS * 512, hostMaxEvents(maxBlock)); }
        else { clipHost_.clear(); clearAutomation(); }
    }
    void hostTempo(double bpm, double swing, double anchorFrame) {
        setBpm(bpm);
        hostAnchor_ = anchorFrame; // beat zero of the shared timebase (synced-LFO phase)
        clipHost_.setTempo(bpm_, swing, sr_, anchorFrame);
    }
    void hostClip(const uint8_t* data, int bytes, int bars, double atFrame, int tag = 0, ArpPattern arp = {}, const AutoBank* automation = nullptr, SequenceRhythm rhythm = {}, const ScaleMap& scale = {}) {
        autoPlayer_.schedule(automation);
        clipHost_.scheduleClip(data, (size_t)bytes, bars, atFrame, tag, arp, rhythm, scale);
    }
    void hostClipStop(double atFrame) { autoPlayer_.schedule(nullptr); clipHost_.scheduleStop(atFrame); }
    void hostAutomation(const AutoBank* automation) { autoPlayer_.update(automation, clipHost_.hasPending()); }
    void clearHostedTransport() { clipHost_.clear(); clearAutomation(); }
    const ClipHost& clipHost() const noexcept { return clipHost_; }
    void hostClipUpdate(const uint8_t* data, int bytes, int bars, ArpPattern arp = {}, const AutoBank* automation = nullptr, SequenceRhythm rhythm = {}, const ScaleMap& scale = {}, bool keepAutomation = false) {
        if (!clipHost_.hasPending() && (clipHost_.arp().enabled != arp.enabled || (arp.enabled && !arpHasNotes(arp))
            || (clipHost_.isPlaying() && clipHost_.rhythmRephases(rhythm)))) seqGateOff();
        if (!keepAutomation) autoPlayer_.update(automation, clipHost_.hasPending());
        clipHost_.updateClip(data, (size_t)bytes, bars, arp, rhythm, scale);
    }
    struct WtStepEvent { int step = 0, pat = 0; };
    int takeStepEvents(WtStepEvent* out, int max) noexcept {
        if (max <= 0 || out == nullptr) return 0;
        const int n = std::min(stepEventCount_, max);
        for (int i = 0; i < n; ++i) out[i] = stepEvents_[i];
        const int rem = stepEventCount_ - n;
        for (int i = 0; i < rem; ++i) stepEvents_[i] = stepEvents_[n + i];
        stepEventCount_ = rem;
        return n;
    }
    void hostSetFrame(double blockStartFrame) { hostFrame_ = blockStartFrame; } // SQ-4 processor calls before render() each block
    // Lossless drain: copy up to `max` events, then erase ONLY the copied
    // prefix, keeping the remainder for the next call (Finding 3). The old
    // clear()-everything dropped Pos events past `max` when one prepared block
    // spanned more grid steps than the caller's buffer; the SeqProcessor now
    // loops takeHostEvents until it returns 0 so a burst can't leak. erase()
    // shrinks in place (no realloc), so this stays audio-thread-safe.
    int  takeHostEvents(HostEvent* out, int max) {
        if (max <= 0 || out == nullptr) return 0;
        int n = std::min((int)clipHost_.events.size(), max);
        std::copy(clipHost_.events.begin(), clipHost_.events.begin() + n, out);
        clipHost_.events.erase(clipHost_.events.begin(), clipHost_.events.begin() + n);
        return n;
    }
    // Test hook: the clip host's reserved event capacity, to assert the
    // worst-case sizing holds with no audio-thread realloc (Finding 3).
    size_t hostEventsCapacity() const { return clipHost_.eventsCapacity(); }

    // Worst-case host-event count for one prepared render block (Finding 3).
    // A single prepared chunk can span many grid steps in an offline render;
    // each step emits one Pos event, plus Start/Stop/entry headroom. The
    // shortest possible step is at the max bpm (200), so
    // ceil(maxBlock / minStepDur) + 8 bounds it. Diverges from the web's fixed
    // 64 deliberately: JUCE hands offline renders arbitrarily large blocks, and
    // a reserve() overflow here would realloc on the audio thread. maxBlock<=0
    // (the standalone/unit callers) keeps the old fixed 64.
    int hostMaxEvents(int maxBlock) const {
        if (maxBlock <= 0) return 64;
        const double minStepDur = sr_ * 60.0 / 200.0 / 8.0; // fastest arp: 1/32
        const int n = (int)std::ceil((double)maxBlock / minStepDur) + 8;
        return std::max(64, n);
    }

    // One unpacked engine step: on/acc/tie + semitone offset from SEQ_ROOT
    // (worklet seqRead). Static so the harness asserts the unpack directly.
    struct SeqReadStep { bool on = false, acc = false; int semi = 0, duration = 1; };
    static SeqReadStep readSeqStep(const uint8_t* pats, int pat, int s);

    // Render the summed (pre-FX) voice mix into L/R. Chunks internally to the
    // 128-sample block cadence so block-rate modulation matches the web engine
    // regardless of the host buffer size.
    void render(float* L, float* R, int n) noexcept;
    // Route sums for the FX destinations, in the order DRIVE AMT, DRIVE MIX,
    // CHORUS MIX, DELAY FDBK, DELAY MIX, REVERB MIX (MOD_DESTS 43..48). They
    // follow the viz voice; the processor hands them to Fx::setMod each block.
    const std::array<double, 6>& fxMod() const noexcept { return fxMod_; }

    // Live visualization feedback (modulated wt positions + active voice count).
    double vizCut[2] = {-1, -1};
    double vizA = -1, vizB = -1; int vizActive = 0;

    // Live per-destination modulation feedback for the editor's knob dots
    // (web {t:'mod'} telemetry parity). vizMod[dst] = the SAME voice vizA/vizB
    // describe: its summed route value x = Σ src·amt for MOD_DESTS index dst —
    // the raw value the curve rules fold into that param. vizModAny is true
    // only while that voice carries at least one per-param route; false when
    // idle so the UI hides its indicators instead of freezing them.
    double vizMod[NUM_MOD_DESTS] = {0};
    bool   vizModAny = false;

private:
    void beginParamRamp() noexcept;    // once per target change, sample-clocked
    void smoothParams(int n) noexcept; // finding J1, per render chunk
    // Crossfade length for a discrete switch (finding J2): 3 ms, sample-rate
    // derived, matching the DR-1 engine's filter-type fade.
    int  xfSamples() const noexcept { return std::max(8, (int)(0.003 * sr_)); }
    bool setupOsc(OscState& o, int base, int wbase, int obase, Voice& v, const double* pm,
                  double mPitch, double mPan, int n, bool wantMod) noexcept;
    void renderOsc(OscState& o, float* tmpL, float* tmpR, int n, const float* mod = nullptr) noexcept;
    void renderOscWarp(OscState& o, float* tmpL, float* tmpR, int n, const float* mod) noexcept;
    void renderMod(OscState& o, float* out, int n) noexcept;
    bool phaseRand(int wbase, int base) const noexcept;
    void setupFilter(FilterCore& fc, int base, Voice& v, double e2, double mCut, const double* pm, int n) noexcept;
    void runFilter(FilterState& fs, FilterCore& c, bool writeComb,
                   const float* inL, const float* inR, float* outL, float* outR, int n,
                   bool forceEngageOs = false) noexcept;
    // One pass of the voice's filter section (route + on/off topology) using
    // the supplied cores. Writes into the two scratch pairs and hands back the
    // pair holding the result. Never writes tmpL_/tmpR_/bL_/bR_, so the frozen
    // pre-switch pass can read the same oscillator mix.
    void runFilterSection(Voice& v, FilterCore& c1, FilterCore& c2,
                          int route, bool f1on, bool f2on, bool writeComb,
                          float* s1L, float* s1R, float* s2L, float* s2R,
                          float*& oL, float*& oR, int n) noexcept;
    // LFO value with a shape-switch crossfade folded in (finding J2).
    double lfoShapeValue(int idx, const Lfo& l, int base) const noexcept;
    void renderVoice(Voice& v, float* L, float* R, int n) noexcept;
    void renderBlock(float* L, float* R, int n, double ppqChunk) noexcept; // n <= 128
    void snapshotVizMod() noexcept;    // copy the just-rendered voice's route sums
    double lfoHz(int base) const noexcept;
    void updateGlobalLfo(Lfo& g, int base, double ppqChunk, int n, double rateMul = 1) noexcept;

    // ---- note sequencer internals ----
    void seqGateOff() noexcept;              // worklet seqGateOff (gate off all)
    void arpFire(const ArpPattern&, int step, double interval) noexcept;
    void seqScheduleOff(int note, double remaining) noexcept; // per-note off queue (worklet seqScheduleOff)
    double seqEarliestOff() const noexcept;  // smallest pending-off remaining (-1 = none)
    void seqFire() noexcept;                 // worklet seqFire (internal clock)
    void seqFireAt(int s, int pat, int /*patNext*/, double dur) noexcept; // shared step-fire body
    void clipFireAt(int abs) noexcept; // hosted twin of seqFireAt; byte source is clipHost_'s clip
    double seqEffectiveBpm() const noexcept;
    // host-lock helpers (BassEngine scheme)
    double seqHostStepPpq(long k) const noexcept;
    void   seqHostResync() noexcept;
    void   seqFireHostStep(long k) noexcept;
    // melodic POLY helpers (worklet.js polyDuration/polyFrame/polyPhase/polyFire)
    SequenceRhythm seqRhythm_{};
    long   polyK_ = 0;
    bool   polyOn() const noexcept { return seqRhythm_.enabled && !arp_.enabled; }
    double polyDuration(const SequenceRhythm&, double bpm) const noexcept;
    static double polyFrame(const SequenceRhythm&, long k, double dur, double swing) noexcept;
    static long polyPhaseCeil(const SequenceRhythm&, double elapsed, double dur, double swing) noexcept;
    static int polySource(const SequenceRhythm& r, long k) noexcept { return (int)(((k - r.rotation) % r.steps + r.steps) % r.steps); }
    void   polyEmit(long k, double dur) noexcept;
    void   polyFire(double bpm) noexcept;

    ParamArray p_ = defaultParams();   // smoothed values the DSP reads
    ParamArray pt_ = defaultParams();  // automation targets (finding J1)
    ParamArray ps_ = defaultParams();  // ramp start: p_ as of this render() entry
    ParamArray rampTarget_ = defaultParams(); // target that armed the current ramp
    int rampLen_ = 0, rampPos_ = 0;    // automation ramp, in samples
    bool smoothParams_ = false;        // set by paramTargets()

    // Lock-free table publication (findings 2 + J3). The message thread builds
    // a complete immutable set and publishes a RAW pointer to it; the audio
    // thread loads that pointer once per render() and uses it for the whole
    // block. The previous free-function std::atomic_load on a shared_ptr was a
    // hashed spinlock in both libstdc++ and libc++, so the audio thread could
    // block behind a UI table swap, and the last reference could be dropped on
    // audio (a free in the render callback). Now the message thread owns every
    // set: a replaced set moves to retired_ tagged with the render epoch, and
    // collectRetiredTables() first waits for a LATER render or an idle audio
    // thread, then checks that no oscillator pins any entry. Normal shared_ptr
    // copies pin entries across blocks/fades; no atomic shared_ptr load or
    // final destruction happens on audio. Renders are strictly sequential.
    using TableSet = std::vector<std::shared_ptr<const EngineTable>>;
    static_assert(std::atomic<const TableSet*>::is_always_lock_free);
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);
    std::unique_ptr<const TableSet> live_ = std::make_unique<const TableSet>();
    std::atomic<const TableSet*> tablesPub_{live_.get()};
    std::atomic<uint64_t> renderEpoch_{0};
    std::atomic<bool> rendering_{false};   // a render call is in flight
    struct RetiredSet { std::unique_ptr<const TableSet> set; uint64_t epoch = 0; };
    std::vector<RetiredSet> retired_;      // message thread only
    const TableSet* curTables_ = nullptr;  // render-call snapshot (audio thread only)

    // LFO shape-switch crossfade state (finding J2), one entry per global LFO.
    int lfoShapePrev_[4] = {-1, -1, -1, -1};
    int lfoXfRemain_[4] = {0, 0, 0, 0}, lfoXfLen_[4] = {0, 0, 0, 0};
    std::array<Voice, NVOICES> voices_;
    double sr_ = 48000;
    int    combCapacity_ = COMB_MIN_CAPACITY;
    // Sample-rate-derived per-sample coefficients (Finding 9), set in prepare():
    // DC-blocker pole, cached amp/velocity slew & switch ramp coefficients, and
    // Kellet pink-noise poles/gains/output calibration mapped from 48 kHz.
    double dcR_ = 0.9998;
    double slewK_ = 0.06708475285225634;   // 1 - exp(-1 / (0.0003 * 48000))
    double velK_ = 0.005194816908782231;   // 1 - exp(-1 / (0.004 * 48000))
    double onRampStep_ = 1.0 / 144.0;      // 1 / (0.003 * 48000) for SUB_ON/NOISE_ON
    double pinkP_[6] = {0.99886, 0.99332, 0.969, 0.8665, 0.55, 0.7616};
    double pinkG_[6] = {0.0555179, 0.0750759, 0.153852, 0.3104856, 0.5329522, 0.016898};
    double pinkOutScale_ = 0.11;           // 0.11 * sqrt(sr / 48000) keeps in-band PSD constant
    double bend_ = 0;
    double lastPitch_ = 60;
    bool   sustain_ = false;
    // Held keys, oldest first (worklet `held`); the newest is the mono line.
    std::array<int, 128> held_ {};
    int    heldN_ = 0;
    void   heldRemove(int n) noexcept;
    void   polyNoteOn(int n, double vel) noexcept;
    void   monoNoteOn(int n, double vel) noexcept;
    void   monoNoteOff(int n) noexcept;
    long   clock_ = 0;
    Rng    rng_;
    Rng    modRng_{0x85ebca6bu};      // LFO 3/4 + RANDOM (worklet modRng)
    Lfo    gLfo1_, gLfo2_, gLfo3_, gLfo4_; // free-running (retrig=0) global LFO phases
    double bpm_ = 120;
    double ppq_ = 0;                  // host transport position (quarter notes)
    bool   playing_ = false;          // host transport running

    // ---- note sequencer state (worklet fields) ----
    std::vector<uint8_t> seqPats_ = makeEmptySeqPatterns();
    ArpPattern arp_;
    ScaleMap seqScale_;
    bool seqEnabled_ = true;
    std::array<int, SEQ_NPATTERNS> seqChain_{0};
    int    seqChainLen_ = 1;
    int    seqChainPos_ = 0;
    bool   seqPlaying_ = false;       // internal clock running
    int    seqStep_ = -1;
    double seqToNext_ = 0;            // samples until the next step fires
    // Per-note pending off queue (worklet seqOffQueue): {note, remaining} for
    // each seq-fired note not yet gated off. Fixed-cap, no audio-thread alloc.
    static constexpr int kSeqOffCap = 32;
    struct SeqOff { int note = -1; double remaining = 0.0; };
    SeqOff seqOff_[kSeqOffCap];
    int    seqOffCount_ = 0;
    // Strummed comp notes still to enter (worklet seqOnQueue).
    static constexpr int kSeqOnCap = 16;
    struct SeqOn { int note = -1; double vel = 0.0, remaining = 0.0, off = 0.0; };
    SeqOn seqOn_[kSeqOnCap];
    int    seqOnCount_ = 0;
    int    seqLastNote_ = -1;        // most recent fired note (for seqCurrentNote/viz)
    static constexpr int kStepEventCap = 64;
    WtStepEvent stepEvents_[kStepEventCap];
    int    stepEventCount_ = 0;
    void   pushStepEvent(int step, int pat) noexcept {
        if (stepEventCount_ < kStepEventCap) stepEvents_[stepEventCount_++] = {step, pat};
    }
    double seqSongPos_ = 0;           // samples since play (virtual transport for synced LFOs)
    double bpmOverride_ = 0;          // > 0: host tempo wins over SEQ_BPM

    // ---- hosted-clip mode state (SQ-4) ----
    bool     hostClipMode_ = false;
    double   hostFrame_ = 0;
    double   hostAnchor_ = 0;         // shared-timebase beat zero (hostTempo)
    ClipHost clipHost_;
    AutoPlayer autoPlayer_;
    std::unique_ptr<AutoBank> sequenceAuto_;
    bool sequenceAutoRunning_=false;
    bool autoFxDirty_ = false;
    void writeAutomation(int id, float v) { p_[(size_t)id] = ps_[(size_t)id] = pt_[(size_t)id] = rampTarget_[(size_t)id] = v; }
    void clearAutomation() { autoPlayer_.clear([&](int id, float v) { writeAutomation(id, v); }, autoFxDirty_); }
    void tickAutomation() {
        if (!clipHost_.isPlaying()) {
            autoPlayer_.stopPlaying([&](int id, float v) { writeAutomation(id, v); }, autoFxDirty_); return;
        }
        autoPlayer_.tick(hostFrame_, hostAnchor_, bpm_, sr_, p_,
            [&](int id, float v) { writeAutomation(id, v); }, autoFxDirty_);
    }

    // host transport lock state (BassEngine scheme)
    bool   seqHostPlaying_ = false;
    bool   seqHostSynced_  = false;
    double seqHostPpq_ = 0;
    double seqHostBpm_ = 120;
    double seqHostEndPpq_ = 0;
    long   seqHostNextK_ = 0;

    // Per-voice modulated parameter snapshot: p_ with each route's offset folded in
    // (Lin/Log curve rules from the design contract). Reused per voice — no per-call
    // allocation. Reading pm_ for non-modulated fields is safe (pm_ == p_ there).
    double pm_[NUM_PARAMS];
    // Per-voice route-sum scratch (member, not stack, so renderBlock can snapshot
    // the viz voice's sums into vizMod right after its renderVoice — same lifetime
    // trick as pm_). modAnyRoute_ = that voice saw >= 1 active per-param route.
    double modAccum_[NUM_PARAMS] = {0};
    bool   modAnyRoute_ = false;
    // evalRoutes() runs the mod matrix on one set of source values: it fills
    // modAccum_ and the global sums below. srcs_ are the sources of the voice
    // in hand, vizSrcs_ those of the viz voice (for updateGlobalMods), and
    // amtMod_ the amount offsets from "MOD n AMT" routes.
    double srcs_[NUM_MOD_SOURCES] = {0}, vizSrcs_[NUM_MOD_SOURCES] = {0};
    double mPitch_ = 0, mAmp_ = 0, mPan_ = 0;
    double amtMod_[MOD_MATRIX_SIZE] = {0};
    double routeSource(int s, int src, const double* srcs, double& aux) const noexcept;
    void   evalRoutes(const double* srcs) noexcept;
    // Destinations outside the voice: the FX controls (fxMod_, read by the
    // processor into Fx::setMod) and the rate of each free-running LFO.
    void   updateGlobalMods(int act) noexcept;
    std::array<double, 6> fxMod_{};
    double gRate_[4] = {1, 1, 1, 1};

    // per-block scratch (128)
    float tmpL_[128], tmpR_[128];
    float bL_[128], bR_[128];
    // FM/AM/RM modulator signals: the one osc A reads (from B) and vice versa.
    float modForA_[128], modForB_[128];
    float f1L_[128], f1R_[128], f2L_[128], f2R_[128];
    // Second scratch pair set: the frozen pre-switch filter section runs into
    // these while the live one runs into f1_/f2_ (finding J2).
    float g1L_[128], g1R_[128], g2L_[128], g2R_[128];
    // Oscillator crossfade scratch: each side renders here and is added to the
    // voice mix under its own fade ramp (finding J2).
    float xL_[128], xR_[128];
};

} // namespace fable
