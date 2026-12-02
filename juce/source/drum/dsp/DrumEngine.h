// DR-1 drum voice engine — C++ port of src/drum/engine/worklet-drum.js.
// 16 one-shot pad voices: one wavetable oscillator plus a raw sample player,
// tilted noise, pitch env, one-shot AHD amp env,
// SVF filter with ADAA drive, 4-slot mod matrix, choke groups, per-pad
// level/pan/velocity and 5-bus (MAIN + AUX 1-4) output routing.
//
// JUCE-independent on purpose (same discipline as Engine.h): plain C++ so it
// is driven by the plugin AND exercised by the headless test harness.
// Includes the sample-accurate step sequencer (play/stop/patterns/chain/
// swing/bpm-override) ported from the worklet's process()/fireStep().
#pragma once
#include "../../dsp/ClipAutomation.h"

#include "DrumParams.h"
#include "DrumFx.h"
#include "DrumRhythm.h"
#include "../../dsp/ClipHost.h"
#include "../../dsp/Engine.h"       // fable::Rng + TablePtr (via Wavetables.h)

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace fable {

constexpr int    DR_MAXUNI     = 7;
constexpr int    DR_NBUSES     = 5;      // 0 = MAIN, 1..4 = AUX
constexpr float  DR_ACCENT_VEL = 1.0f, DR_PLAIN_VEL = 0.72f;
constexpr double DR_SWING_MAX  = 0.667;
// Choke / retrigger fade time constant (Finding D9, retuned with D2): 0.3 ms
// is ~2.8 ms to -80 dB at any rate. The original 0.12-per-sample (0.163 ms)
// fade still clicked on retrigger; this value matches worklet-drum.js.
constexpr double DR_CHOKE_TAU  = 0.0003;
constexpr double DR_DC_R       = 0.9998;
// Declick slew on the choke / retrigger fade (s). Rounds the corner where the
// fade starts; the hit's own attack transient stays untouched.
constexpr double DR_CHOKE_SLEW = 0.0003;
constexpr int    DR_MOD_LOG_D  = 5;      // CUTOFF mod: +/-5 octaves
constexpr int    DR_BASE_NOTE  = 60;
// Finding J1: how many per-pad fields carry an automation smoother, plus
// master volume and the continuous global group FX strip fields. The field
// lists live in DrumEngine.cpp's drumSmoothPlan().
constexpr int    DR_NSMOOTH_FIELDS   = 44;
constexpr int    DR_NSMOOTH_GROUP_FX = 33;
constexpr int    DR_NSMOOTH          = DR_NSMOOTH_FIELDS * DR_NPADS + 1 + DR_NSMOOTH_GROUP_FX;
// Fixed-time automation smoothing ramp (seconds), block-size-independent.
constexpr double DR_PARAM_RAMP_SEC   = 0.025;

// Engine table view — mirrors the worklet's {frames,mips,size,mask,data}.
// Identical shape to Engine.h's EngineTable: shares the source table's
// sample data (src keeps it alive), so pool swaps move pointers, never
// the multi-MB float pyramids.
struct DrumTable {
    int frames = 0, mips = 0, size = 0, mask = 0;
    const float* data = nullptr;   // nullptr marks an empty slot
    TablePtr src;
};

// Standalone step-fire telemetry event (matches web worklet 'step' message).
struct DrumStepEvent {
    int      step = 0, pat = 0;
    uint32_t hits = 0;
    double   frame = 0.0;
};

struct DrumPolyEvent {
    int      pad = 0;
    uint64_t ordinal = 0;
    bool     hit = false;
    double   frame = 0.0;
};

struct DrumTriggerEvent {
    int   pad = 0;
    float vel = 0.0f;
};

class DrumEngine {
public:
    void prepare(double sampleRate);
    void reset() noexcept;
    void enablePadFx(bool on) noexcept { padFxEnabled_ = on; }
    FxTelemetry fxTelemetry(int pad, int bus) const {
        if (pad < 0)
            return groupFx_[(size_t)std::clamp(bus, 0, DR_NBUSES - 1)].telemetry();
        auto result = padFx_[(size_t)std::clamp(pad, 0, DR_NPADS - 1)].telemetry();
        const auto tail = reverbs_[(size_t)std::clamp(bus, 0, DR_NBUSES - 1)].telemetry();
        for (auto field : {FxTelemetry::verbL, FxTelemetry::verbR, FxTelemetry::correlation})
            result.values[(size_t)field] = tail[field];
        result.reverbSerial = tail.serial; result.reverbSeconds = tail.seconds;
        return result;
    }
    // ---- COMP side-chain (src/engine/sidechain.ts) ---------------------------
    // SQ-4 key bus for the next render() call only: KEY_CHANNELS mono
    // channels of n samples each (a null array or channel is silent). Pad and
    // group strips keyed by TRACK 2..4 read channels 1..3. Standalone DR-1
    // never sets it, so only pad keys work there.
    void setSidechainInput(const float* const* channels) noexcept {
        for (int c = 0; c < KEY_CHANNELS; ++c) extKey_[(size_t)c] = channels ? channels[c] : nullptr;
    }
    // Receives pad 01's dry signal, mono (L + R) / 2 before pad FX, times the
    // kit output gain (master.volume^2 * 1.6), for the next render() call
    // (n samples): the SQ-4 KICK key channel.
    void setKickKeyOutput(float* dst) noexcept { kickKeyOut_ = dst; }
    // True when a pad or group strip is keyed by an SQ-4 track.
    bool wantsSidechainInput() const noexcept {
        for (const auto& fx : padFx_) if (fx.keySource() > DR_NPADS) return true;
        for (const auto& fx : groupFx_) if (fx.keySource() > DR_NPADS) return true;
        return false;
    }

    // ---- analysis taps (message thread reads, see AnalysisTap.h) -----------
    // KIT MIX capture: while on, every pad's post-FX insert output (mono,
    // (L + R) / 2, before the shared reverb) is written each block, silent
    // pads included, so all sixteen taps share one frame count.
    void setPadCapture(bool on) noexcept { padCaptureOn_.store(on, std::memory_order_relaxed); }
    bool padCaptureEnabled() const noexcept { return padCaptureOn_.load(std::memory_order_relaxed); }
    const PadCaptureTap& padCapture(int pad) const { return (*padCapture_)[(size_t)std::clamp(pad, 0, DR_NPADS - 1)]; }
    // Detector trace of a pad strip (pad >= 0) or of the group strip on bus.
    const DetectorTrace& compTrace(int pad, int bus) const {
        if (pad < 0) return groupFx_[(size_t)std::clamp(bus, 0, DR_NBUSES - 1)].compTrace();
        return padFx_[(size_t)std::clamp(pad, 0, DR_NPADS - 1)].compTrace();
    }

    int latencySamples() const noexcept {
        return padFxEnabled_ ? padFx_[0].latencySamples() + groupFx_[0].latencySamples()
                             + busOut_[0].latencySamples() : 0;
    }
    void setTables(std::vector<TablePtr> tables);   // lock-free publish + retire (Finding J3)
    void drainRetiredTables();                      // message thread only
    // ---- parameters (Finding J1) ------------------------------------------
    // p_ is the TARGET array; ps_ is the array the DSP actually reads, advanced
    // toward p_ once per <=128-sample render chunk over a fixed time ramp
    // (DR_PARAM_RAMP_SEC). setParam/setParams SNAP the smoothers instead: the
    // direct API is a "set" (kit load, preset, patch, headless test), not an
    // automation move, and must land immediately.
    void setParam(int id, float v) noexcept { if (autoPlayer_.hold(id, v)) return; p_[(size_t)id] = v; snapSmoother(id); }
    void setParams(const DrumParamArray& p) noexcept { p_ = autoPlayer_.protect(p, p_); ps_ = p_; snapSmoothers(); }
    void snapFxRamps() noexcept {
        ps_ = p_;
        snapSmoothers();
        if (!padFxEnabled_) return;
        for (int i = 0; i < DR_NPADS; ++i) {
            const int b = dpid(i, DP_FXDRIVE_ON);
            std::memcpy(&fxSeen_[(size_t)i][0], &ps_[(size_t)b], kNFxFields * sizeof(float));
            padFx_[(size_t)i].setParams(ps_, i);
            padFx_[(size_t)i].snapRamps();
        }
        const int groupBase = dgfx(DP_FXDRIVE_ON);
        std::memcpy(groupFxSeen_.data(), &ps_[(size_t)groupBase], kNFxFields * sizeof(float));
        for (auto& fx : groupFx_) { fx.setGroupParams(ps_); fx.snapRamps(); }
        for (auto& bo : busOut_) bo.setParams(ps_);
    }
    float automationValue(int id) const noexcept { return autoPlayer_.isHeld(id) ? p_[(size_t)id] : std::numeric_limits<float>::quiet_NaN(); }
    bool holdAutomatedParam(int id, float value) noexcept { return autoPlayer_.hold(id, value); }
    bool hasClipAutomation() const noexcept { return autoPlayer_.active(); }
    // Standalone sequence automation (web DrumAutomation.tsx): lanes span the
    // chain and play on the DR-1 transport (internal clock or host ppq). The
    // bank is copied on the audio thread; prepare() owns the allocation.
    void setSequenceAutomation(const AutoBank* bank) noexcept {
        if (!sequenceAuto_) return;
        if (bank) *sequenceAuto_ = *bank; else sequenceAuto_->count = 0;
        if (sequenceAutoRunning_) autoPlayer_.update(sequenceAuto_.get(), false);
    }
    bool hasSequenceAutomation() const noexcept { return sequenceAuto_ && sequenceAuto_->count > 0; }
    // Elapsed 1/16 steps of the standalone transport, or -1 while stopped.
    double sequenceAutomationSteps() const noexcept { return sequenceAutoSteps_; }
    bool takeAutomationFxDirty() noexcept { const bool dirty = autoFxDirty_; autoFxDirty_ = false; return dirty; }
    void setAutomationTrace(AutoPlayer::Trace trace, void* context) noexcept { autoPlayer_.setTrace(trace, context); }
    size_t automationCapacity() const noexcept { return autoPlayer_.capacity(); }
    DrumParamArray& params() noexcept { return p_; }             // automation target

    void trigger(int pad, float vel) noexcept;      // worklet trigger() incl. choke + phase reset
    void releaseAll() noexcept;                     // CC 123: smooth choke fade on sounding pads
    void panic() noexcept;                          // CC 120: immediate kill
    void selectPad(int i) noexcept;                 // viz target
    void setSeed(uint32_t s) noexcept { rng_.s = s ? s : 0x9e3779b9u; }
    void processPadFxForTest(int pad, float* L, float* R, int n) noexcept {
        const int i = std::clamp(pad, 0, DR_NPADS - 1);
        padFx_[(size_t)i].setParams(p_, i);
        padFx_[(size_t)i].process(L, R, n);
    }
    void processPadFilterForTest(int pad, float* L, float* R, int n) noexcept {
        const int i = std::clamp(pad, 0, DR_NPADS - 1);
        auto& fs = voices_[(size_t)i].f;
        setupFilter(fs, i, 0.0, 0.0, n);
        runFilter(fs, L, R, L, R, param(dpid(i, DP_FLT_DRIVE)), n);
    }
    void processPadSampleForTest(int pad, double semis, bool reset, float* L, float* R, int n) noexcept {
        const int i = std::clamp(pad, 0, DR_NPADS - 1);
        auto& st = voices_[(size_t)i].sample;
        if (reset) st = SampleState{};
        std::fill(L, L + n, 0.0f);
        std::fill(R, R + n, 0.0f);
        renderSample(st, i, semis, 0.0, 0.0, 0.0, L, R, 0, n);
    }

    // ---- sequencer (worklet onMsg 'play'/'stop'/'pats'/'chain' + fireStep) ----
    void play() noexcept;                           // step=-1, chainPos=0, samplesToNext=0
    void stop() noexcept;
    bool isPlaying() const noexcept { return playing_ || hostPlaying_; }
    void setPatterns(const uint8_t* data, int n) noexcept;   // n must be 4*16*16; copies
    void setChain(const int* list, int n) noexcept;          // ignores empty; clamps entries + chainPos
    void setDrumRhythm(const DrumRhythm* rhythm) noexcept;
    int lanePosition(int i) const noexcept {
        if (i < 0 || i >= 16) return -1;
        if (hostClipMode_) return clipHost_.isPlaying() && clipHasRhythm_ && clipRhythm_.lanes[(size_t)i].scheduled()
            ? lanePositions_[(size_t)i] - 1 : -1;
        return isPlaying() && polyLaneEnabled(i) ? lanePositions_[(size_t)i] - 1 : -1;
    }
    void setBpmOverride(double bpm) noexcept;                // host tempo; <= 0 clears the override
    int  currentStep() const noexcept { return step_; }      // -1 when stopped
    int  currentPattern() const noexcept { return chain_[(size_t)chainPos_]; }
    int  takeStepEvents(DrumStepEvent* out, int max) noexcept {
        if (max <= 0 || !out) return 0;
        const int n = std::min(stepEventCount_, max);
        for (int i = 0; i < n; ++i) out[i] = stepEvents_[(size_t)i];
        if (n < stepEventCount_) {
            for (int i = n; i < stepEventCount_; ++i) stepEvents_[(size_t)(i - n)] = stepEvents_[(size_t)i];
        }
        stepEventCount_ -= n;
        return n;
    }
    int  takePolyEvents(DrumPolyEvent* out, int max) noexcept {
        if (max <= 0 || !out) return 0;
        const int n = std::min(polyEventCount_, max);
        for (int i = 0; i < n; ++i) out[i] = polyEvents_[(size_t)i];
        if (n < polyEventCount_) {
            for (int i = n; i < polyEventCount_; ++i) polyEvents_[(size_t)(i - n)] = polyEvents_[(size_t)i];
        }
        polyEventCount_ -= n;
        return n;
    }
    int  takeTriggerEvents(DrumTriggerEvent* out, int max) noexcept {
        if (max <= 0 || !out) return 0;
        const int n = std::min(triggerEventCount_, max);
        for (int i = 0; i < n; ++i) out[i] = triggerEvents_[(size_t)i];
        if (n < triggerEventCount_) {
            for (int i = n; i < triggerEventCount_; ++i) triggerEvents_[(size_t)(i - n)] = triggerEvents_[(size_t)i];
        }
        triggerEventCount_ -= n;
        return n;
    }
    bool padFxIsIdle(int pad) const noexcept {
        return pad >= 0 && pad < DR_NPADS ? padFx_[(size_t)pad].isIdle() : true;
    }

    // ---- host transport lock (the standard JUCE AudioPlayHead behavior) ----
    // Call once per block, before render(). While playing, the sequencer is
    // slaved to song position: absolute 16th k fires at
    //   p(k) = k*0.25 + (k odd ? swing*DR_SWING_MAX*0.25 : 0) ppq,
    // the pattern is chain[(k/16) % chainLen], and k < 0 (host pre-roll)
    // never fires. Jumps/loops resync from ppq. Host playing suppresses the
    // internal play()/stop() transport; host stop leaves the sequencer stopped.
    void setHostTransport(double ppq, double bpm, bool playing) noexcept;

    // ---- SQ-4 hosted-clip mode (docs/sq4-clips.md §6, same contract as
    // Engine::setHostClipMode/hostTempo/...). While on, play()/stop() and the
    // host-transport-locked pattern firing are suppressed (hostClipMode_
    // guards render's internal-clock and host-transport branches) so the
    // standalone sequencer and the hosted clip can never double-fire pads;
    // the standalone render path is otherwise byte-identical when this is
    // off. Unlike WT-1/BL-1, DR-1 pads are one-shot fire-and-forget voices —
    // the worklet's hostTick/clipFire never gate or choke anything on stop
    // or swap (src/drum/engine/worklet-drum.js:173-235), so sounding pads
    // just ring out through both.
    void setHostClipMode(bool on, int maxBlock = 0) {
        hostClipMode_ = on;
        // Reserve the clip host's buffers so no launch/update/tick allocates on
        // the audio thread (4096 = SQ_MAX_BARS * DR1 bytes-per-bar covers every
        // machine; the event headroom is sized to maxBlock — see hostMaxEvents).
        if (on) { autoPlayer_.prepare(); clipHost_.prepare(SQ_MAX_BARS * 256, hostMaxEvents(maxBlock)); }
        else { clipHost_.clear(); clearAutomation(); }
    }
    void hostTempo(double bpm, double swing, double anchorFrame) noexcept;
    void hostClip(const uint8_t* data, int bytes, int bars, double atFrame, int tag = 0, const DrumRhythm* rhythm = nullptr, const AutoBank* automation = nullptr) noexcept;
    void hostClipStop(double atFrame) noexcept { autoPlayer_.schedule(nullptr); clipHost_.scheduleStop(atFrame); }
    void hostClipUpdate(const uint8_t* data, int bytes, int bars, const DrumRhythm* rhythm = nullptr, const AutoBank* automation = nullptr, bool keepAutomation = false, bool keepRhythm = false) noexcept;
    void hostAutomation(const AutoBank* automation) noexcept { autoPlayer_.update(automation, clipHost_.hasPending()); }
    void clearHostedTransport() noexcept { clipHost_.clear(); clearAutomation(); }
    void hostSetFrame(double blockStartFrame) noexcept { hostFrame_ = blockStartFrame; } // SQ-4 processor calls before render() each block
    // Lossless drain: copy up to `max`, erase only the copied prefix, keep the
    // rest for the next call (Finding 3 — the SeqProcessor loops until 0).
    int  takeHostEvents(HostEvent* out, int max) noexcept {
        if (max <= 0 || out == nullptr) return 0;
        int n = std::min((int)clipHost_.events.size(), max);
        std::copy(clipHost_.events.begin(), clipHost_.events.begin() + n, out);
        clipHost_.events.erase(clipHost_.events.begin(), clipHost_.events.begin() + n);
        return n;
    }
    size_t hostEventsCapacity() const noexcept { return clipHost_.eventsCapacity(); }
    // Worst-case host-event count for one prepared block (see Engine.h's
    // hostMaxEvents for the full rationale): ceil(maxBlock / minStepDur) + 8,
    // minStepDur at max bpm 200; maxBlock<=0 keeps the old fixed 64.
    int hostMaxEvents(int maxBlock) const noexcept {
        if (maxBlock <= 0) return 64;
        const double minStepDur = sr_ * 60.0 / 200.0 / 4.0;
        const int n = (int)std::ceil((double)maxBlock / minStepDur) + 8;
        return std::max(64, n);
    }

    // Render n samples into 5 stereo buses. outs[b][0]=L, outs[b][1]=R;
    // render() zero-fills all 10 buffers first, then pads accumulate into
    // the bus selected by their OUT param.
    void render(float* outs[DR_NBUSES][2], int n) noexcept;

    // Finding D8: how many of the sixteen pad FX chains are still running
    // (input or output above -100 dBFS). A gated chain costs nothing.
    int activeFxChains() const noexcept {
        int n = 0;
        for (const auto& fx : padFx_) if (!fx.isIdle()) n++;
        for (const auto& fx : groupFx_) if (!fx.isIdle()) n++;
        // Reverb moved to a shared bus network. Once the pad insert has gone
        // idle, keep one logical chain active while that bus tail is audible.
        if (n == 0)
            for (const auto& rv : reverbs_) if (rv.isActive()) { n = 1; break; }
        return n;
    }

    // viz (read by the processor after render, published as atomics)
    std::array<float, DR_NPADS> vizCut{}, vizRes{};
    float vizA = -1, vizB = -1, vizEnv = 0;
    // pads triggered since last consume (bit i = pad i) — UI LED flashes
    uint32_t consumeHits() noexcept { uint32_t h = hits_; hits_ = 0; return h; }

private:
    // ---- internals ported from worklet-drum.js (makeOscState / ----
    // ---- makeFilterState / PadVoice, js:28-73)                  ----
    // POD oscillator state (no shared_ptr): copying into oAx on a switch does
    // zero atomic refcount work. Lifetime pins live on PadVoice::oAOwner/oAxOwner.
    struct OscState {
        double phases[DR_MAXUNI] = {0};
        double incs[DR_MAXUNI]   = {0};
        float  gl[DR_MAXUNI]     = {0};
        float  gr[DR_MAXUNI]     = {0};
        int    uni = 1;
        int    frames = 0, mips = 0;
        double gain = 0;
        int    mask = 0, size = 0;
        const float* data = nullptr;
        const DrumTable* table = nullptr;
        int    tableIdx = -1;
        double posSm = -1;
        double phaseNorm = 0.0;
        bool   phaseNeedsInit = false;
        // Absolute frame position ramps across sub-blocks; mip selection follows
        // each sample's actual increment inside the alias-safe transition band.
        double posF = 0;
        int    f0 = 0;
        // Previous sub-block targets for the intra-block ramps (Finding 7).
        double pIncs[DR_MAXUNI] = {0};
        float  pGl[DR_MAXUNI] = {0}, pGr[DR_MAXUNI] = {0};
        double pPosF = 0;
        const float* pData = nullptr;
        int    pUni = -1;
        bool   havePrev = false;
    };
    struct FilterState {
        double svf[8] = {0};       // 2 stages x 2 ch x (ic1, ic2)
        double cutSm = 0;
        double cutLogSm = 0;       // log2(Hz) smoothed cutoff
        double cutLogTarget = 0, cutLogPrev = 0;
        bool   haveCutPrev = false;
        DriveOs2 osL, osR;             // 2x drive oversampler + ADAA history
        double adaaMix = 0;            // dry -> ADAA transition state
        int    ftype = 0; bool twoPole = false;
        double k1 = 0, k1Prev = -1;
        // Filter ON/OFF 3 ms equal-power crossfade state.
        bool   onPrev = false, hasOnPrev = false;
        int    onXfLeft = 0, onXfLen = 1;
        // Discrete-switch crossfade (the click the D-side click detector
        // measures on a filter-type change): the outgoing type keeps running on
        // its own copy of the SVF state for DR_SWITCH_FADE and the two outputs
        // are mixed equal-power.
        double svfOld[8] = {0};
        int    pFtype = -1; bool pTwoPole = false;
        int    xfType = 0;  bool xfTwoPole = false;
        int    xfLeft = 0, xfLen = 1;
    };
    struct SampleState {
        double pos = -1;
        int index = -1;
        bool done = false;
        // Finding D4: the read rate ramps across the sub-block like the
        // oscillator increments, instead of being held for 16 samples.
        double pStep = 0;
        bool   havePrev = false;
        // Finding J2: changing the sample slot used to restart the player at
        // START in one sample. The outgoing slot keeps playing from where it
        // was, on its own position, and the two are crossfaded equal-power over
        // DR_SWITCH_FADE — the same shape as the filter-type crossfade.
        int    xfIndex = -1;
        double xfPos = 0;
        bool   xfDone = true;
        int    xfLeft = 0, xfLen = 1;
    };
    struct PadVoice {
        bool   active = false;
        double vel = 1, rand = 0;
        long   t = 0;              // samples since trigger
        double ampLevel = 0; bool choking = false;
        double chokeSm = 0;        // slewed choke fade level (DR_CHOKE_SLEW)
        OscState oA;
        // Finding J2: the outgoing oscillator configuration after a table or
        // unison change. It keeps reading its old table for DR_SWITCH_FADE
        // while the new one fades in. Both sides pin their DrumTable only when
        // the table pointer changes; retired sets keep the final owner until
        // message-thread reclamation.
        OscState oAx;
        std::shared_ptr<const DrumTable> oAOwner;
        std::shared_ptr<const DrumTable> oAxOwner;
        int      oAxLeft = 0, oAxLen = 1;
        SampleState sample;
        FilterState f;
        double noiseY = 0;
        double ringPhase = 0.25;
        double dcxL = 0, dcxR = 0, dcyL = 0, dcyR = 0;
        double lgPrev = -1;        // level*vel gain ramp start (Finding 7)

        void trigger(double v, double rnd) noexcept;
        void choke() noexcept { if (active && !choking) { choking = true; chokeSm = ampLevel; } }
        void kill() noexcept {
            active = false; choking = false; ampLevel = 0;
            oAOwner.reset(); oAxOwner.reset();
            oA.data = oAx.data = nullptr;
            oA.table = oAx.table = nullptr;
            oA.havePrev = false; oAxLeft = 0;
        }
    };
    struct Mod {                   // padMod() destination accumulators
        double posA = 0, posB = 0, level = 0, cut = 0, pitch = 0;
        double fineA = 0, fineB = 0, noise = 0, res = 0;
    };

    Mod  padMod(int padI, const PadVoice& v) const noexcept;
    bool setupOsc(OscState& o, int base, double pitchEnv,
                  double mPos, double mFine, double mPitch, int n) noexcept;
    static void renderOsc(OscState& o, float* tmpL, float* tmpR, int off, int n) noexcept;
    // J2: render one 16-sample sub-block of the oscillator layer, crossfading
    // the outgoing configuration into the incoming one when a switch is live.
    void renderOscLayer(PadVoice& v, int padI, double pitchEnv, const Mod& m,
                        float* tmpL, float* tmpR, int at, int count) noexcept;
    void renderSample(SampleState& state, int padI, double pitchEnv,
                      double modStart, double modFine, double modPitch,
                      float* tmpL, float* tmpR, int off, int n) const noexcept;
    void setupFilter(FilterState& fs, int padI, double mCut, double mRes, int n) noexcept;
    void runFilter(FilterState& fs, const float* inL, const float* inR,
                   float* outL, float* outR, double drive, int n) const noexcept;
    void renderPad(PadVoice& v, int padI, float* L, float* R, int off, int n) noexcept;
    void fireStep(double frame = 0.0) noexcept;               // js:493-518
    double effectiveBpm() const noexcept;   // DG_SEQ_BPM clamp, or bpmOverride_ when host-tempo'd

    // host-lock helpers
    double hostStepPpq(long k) const noexcept;   // p(k) with the current swing
    void   hostResync() noexcept;                // smallest k >= 0 with p(k) >= hostPpq_
    void   fireHostStep(long k) noexcept;        // trigger step k%16 of chain[(k/16) % len]
    void fireRhythmEvent(const DrumRhythmEvent& event) noexcept;
    bool polyLaneEnabled(int pad) const noexcept;
    bool hasPolyRhythm() const noexcept;
    void emitSequencerHit(int pad, float velocity) noexcept;
    void flushSequencerHits() noexcept;
    void syncRhythmTempo() noexcept;
    double currentRhythmBeat() const noexcept;

    // hosted-clip fire (docs/sq4-clips.md §6): byte source is clipHost_'s
    // live clip rather than pats_/chain_; no tie/lookahead state to carry
    // (each pad's val is independent, unlike BL-1/WT-1's slide chains).
    void clipFireAt(int abs) noexcept;

    // Finding J1: the DSP reads the SMOOTHED array, never the raw target.
    float param(int id) const noexcept { return ps_[(size_t)id]; }

    // ---- J1 parameter smoothing ------------------------------------------
    // Fixed time-based ramp (DR_PARAM_RAMP_SEC) armed whenever a smoothed
    // target changes, independent of host block size or MIDI fragmentation.
    void snapSmoothers() noexcept;            // ps_ = p_ and every ramp with it
    void snapSmoother(int id) noexcept;       // one id (setParam)
    void beginBlockParams() noexcept;         // arm fixed-time ramp when targets change
    void advanceSmoothers(int n) noexcept;    // advance the ramp by one <=128-sample chunk

    DrumParamArray ps_ = defaultDrumParams();   // what the DSP reads
    float smCur_[DR_NSMOOTH] = {0};             // where each ramp is now
    float smFrom_[DR_NSMOOTH] = {0};            // where the current ramp started
    float smTarget_[DR_NSMOOTH] = {0};          // target when current ramp was armed
    int   rampLen_ = 1, rampPos_ = 1;
    // The pad FX fields are contiguous (DP_FXDRIVE_ON .. DP_FXREVERB_MIX), so
    // one memcmp per pad per chunk decides whether DrumFx::setParams — which
    // costs a tanh, two pows and ten sin/cos — has to run at all.
    static constexpr int kNFxFields = DPAD_NFIELDS - DP_FXDRIVE_ON;
    float fxSeen_[DR_NPADS][kNFxFields]{};
    std::array<float, kNFxFields> groupFxSeen_{};

    // sequencer state (js:82-89)
    std::vector<uint8_t> pats_ =
        std::vector<uint8_t>(DR_NPATTERNS * DR_NPADS * DR_STEPS, 0);
    std::array<int, DR_NPATTERNS> chain_{};
    int chainLen_ = 1;
    std::array<int, 16> lanePositions_{};
    DrumRhythm rhythm_{};
    bool hasRhythm_ = false;
    DrumRhythmScheduler rhythmScheduler_{};
    DrumRhythmEvent rhythmNext_{};
    bool rhythmHasNext_ = false;
    std::uint64_t rhythmFrame_ = 0;
    std::uint64_t internalGridOrdinal_ = 0;
    int    chainPos_ = 0;
    bool   playing_ = false;
    int    step_ = -1;
    double samplesToNext_ = 0;
    double bpmOverride_ = 0;       // > 0: host tempo wins over DG_SEQ_BPM
    double rhythmMapBeat_ = 0.0;
    std::uint64_t rhythmMapFrame_ = 0;
    std::array<std::uint8_t, DR_NPADS> queuedHits_{};
    bool queueHits_ = false;

    // host transport lock state
    bool   hostPlaying_ = false;
    bool   hostSynced_  = false;   // hostNextK_ valid for hostPpq_
    double hostPpq_ = 0;           // ppq at the start of the next render block
    double hostBpm_ = 120;
    double hostEndPpq_ = 0;        // expected block-end ppq (continuity check)
    long   hostNextK_ = 0;         // next absolute 16th to fire

    // ---- hosted-clip mode state (SQ-4) ----
    bool     hostClipMode_ = false;
    double   hostFrame_ = 0;
    double   anchorFrame_ = 0;     // shared timebase's beat zero (hostTempo)
    ClipHost clipHost_;
    AutoPlayer autoPlayer_;
    bool autoFxDirty_ = false;
    void writeAutomation(int id, float v) noexcept { p_[(size_t)id] = v; snapSmoother(id); }
    void clearAutomation() noexcept { autoPlayer_.clear([&](int id, float v) { writeAutomation(id, v); }, autoFxDirty_); }
    void tickAutomation() noexcept {
        if (!clipHost_.isPlaying()) {
            autoPlayer_.stopPlaying([&](int id, float v) { writeAutomation(id, v); }, autoFxDirty_); return;
        }
        autoPlayer_.tick(hostFrame_, anchorFrame_, effectiveBpm(), sr_, p_,
            [&](int id, float v) { writeAutomation(id, v); }, autoFxDirty_);
    }
    std::unique_ptr<AutoBank> sequenceAuto_;
    bool sequenceAutoRunning_ = false;
    double sequenceAutoSteps_ = -1;
    void tickSequenceAutomation(bool running, double frame, double bpm) noexcept {
        if (running && !sequenceAutoRunning_) autoPlayer_.update(sequenceAuto_.get(), false);
        if (!running && sequenceAutoRunning_)
            autoPlayer_.stopPlaying([&](int id, float v) { writeAutomation(id, v); }, autoFxDirty_);
        sequenceAutoRunning_ = running;
        sequenceAutoSteps_ = running ? frame * bpm / (15.0 * sr_) : -1.0;
        if (running) autoPlayer_.tick(frame, 0, bpm, sr_, p_, [&](int id, float v) { writeAutomation(id, v); }, autoFxDirty_);
    }
    DrumRhythm clipRhythm_{}, pendingClipRhythm_{};
    bool clipHasRhythm_ = false, pendingClipHasRhythm_ = false, clipRhythmHasNext_ = false;
    DrumRhythmScheduler clipRhythmScheduler_{};
    DrumRhythmEvent clipRhythmNext_{};
    void syncClipRhythm(bool launch) noexcept;
    int renderClipTiming(double frame, int maxRun) noexcept;
    void fireClipRhythm(const DrumRhythmEvent&) noexcept;


    DrumParamArray p_ = defaultDrumParams();
    uint32_t hits_ = 0;
    static constexpr int kMaxStepEvents = 16;
    std::array<DrumStepEvent, kMaxStepEvents> stepEvents_{};
    int stepEventCount_ = 0;
    void pushStepEvent(int step, int pat, uint32_t hits, double frame) noexcept {
        if (stepEventCount_ < kMaxStepEvents)
            stepEvents_[(size_t)stepEventCount_++] = { step, pat, hits, frame };
    }
    static constexpr int kMaxPolyEvents = 64;
    std::array<DrumPolyEvent, kMaxPolyEvents> polyEvents_{};
    int polyEventCount_ = 0;
    void pushPolyEvent(int pad, uint64_t ordinal, bool hit, double frame) noexcept {
        if (polyEventCount_ < kMaxPolyEvents)
            polyEvents_[(size_t)polyEventCount_++] = { pad, ordinal, hit, frame };
    }
    static constexpr int kMaxTriggerEvents = 64;
    std::array<DrumTriggerEvent, kMaxTriggerEvents> triggerEvents_{};
    int triggerEventCount_ = 0;
    void pushTriggerEvent(int pad, float vel) noexcept {
        if (triggerEventCount_ < kMaxTriggerEvents)
            triggerEvents_[(size_t)triggerEventCount_++] = { pad, vel };
    }
    // ---- Lock-free table publication (Findings 2 and J3) ------------------
    // Publication is a raw atomic pointer; the epoch protects the render-call
    // snapshot. Oscillator owners additionally protect cached data between calls
    // and throughout outgoing/retrigger fades. Retired sets retain the final
    // owner, so releasing oscillator pins never destroys table data on audio.
    using TableSet = std::vector<std::shared_ptr<const DrumTable>>;
    struct RetiredTables { std::shared_ptr<const TableSet> set; uint32_t epoch = 0; };
    static constexpr uint32_t kRetireEpochs = 4;

    std::shared_ptr<const TableSet> live_ = std::make_shared<const TableSet>();
    std::atomic<const TableSet*> tablesPtr_{live_.get()};
    std::atomic<uint32_t> renderEpoch_{0};
    static_assert(std::atomic<const TableSet*>::is_always_lock_free);
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);
    std::vector<RetiredTables> retired_;             // message thread only
    const TableSet* curTables_ = nullptr;            // render-call snapshot
    PadVoice voices_[DR_NPADS];
    // Finding D2: retriggering a sounding pad moves the old voice here and
    // fades it out over DR_CHOKE_TAU while the new hit starts clean on the
    // main slot. Before, trigger() zeroed the running voice in one sample.
    PadVoice tails_[DR_NPADS];
    // Second fade slot: a retrigger inside the tail's fade, while the tail is
    // still louder, parks the quieter sounding hit here instead of restarting
    // it in place. Idle unless two hits land inside one choke fade.
    PadVoice fades_[DR_NPADS];
    double sr_ = 48000;
    double dcR_ = DR_DC_R;         // sr-derived DC pole (Finding 9)
    double chokeCoef_ = 0.12;      // sr-derived choke/retrigger fade (D9)
    Rng    rng_;                   // trigger rand + noise (deterministic tests)
    int    sel_ = 0;

    // per-block scratch (worklet process quantum)
    float tmpL_[128] = {0}, tmpR_[128] = {0};
    float fL_[128] = {0}, fR_[128] = {0};
    // J2 crossfade scratch: the outgoing and incoming oscillator renders for
    // one sub-block, mixed equal-power into tmpL_/tmpR_.
    float xL_[128] = {0}, xR_[128] = {0};
    float yL_[128] = {0}, yR_[128] = {0};
    float padL_[128] = {0}, padR_[128] = {0};
    // Every pad's dry render for one chunk, rendered before any pad FX so a
    // strip keyed by a pad hears the same pre-FX signal whatever the order.
    // padKeyDly* delays the dry signal by kDriveLatency so the post-padFX
    // group compressor's side-chain key aligns sample-accurately with the bus.
    float padDryL_[DR_NPADS][128] = {{0}}, padDryR_[DR_NPADS][128] = {{0}};
    float padDryDlyL_[DR_NPADS][128] = {{0}}, padDryDlyR_[DR_NPADS][128] = {{0}};
    std::array<DelayLine, DR_NPADS> padKeyDlyL_, padKeyDlyR_;
    std::array<const float*, KEY_CHANNELS> extKey_{};
    float* kickKeyOut_ = nullptr;
    void routeKey(DrumFx& fx, int pos, bool forGroup) noexcept;
    std::atomic<bool> padCaptureOn_{false};
    std::unique_ptr<std::array<PadCaptureTap, DR_NPADS>> padCapture_ =
        std::make_unique<std::array<PadCaptureTap, DR_NPADS>>();
    std::array<DrumFx, DR_NPADS> padFx_;
    // One post-mix chain per physical output retains DR-1's separate MAIN/AUX
    // streams while all instances read the single global `fx.*` strip.
    std::array<DrumFx, DR_NBUSES> groupFx_;
    std::array<DrumReverb, DR_NBUSES> reverbs_;
    std::array<DrumBusOut, DR_NBUSES> busOut_;   // per-bus gain/DC/limiter (D1)
    float verbInL_[DR_NBUSES][128] = {{0}};
    float verbInR_[DR_NBUSES][128] = {{0}};
    float verbSendL_[128] = {0}, verbSendR_[128] = {0};
    double hostSwing_ = 0;         // last hostTempo() swing, re-applied on prepare
    bool padFxEnabled_ = false; // pure engine tests/embedders opt in explicitly
};

} // namespace fable
