// FX chain — C++ port of the Web Audio graph in src/engine/synth.ts:
// EQ -> OTT -> leveling compressor -> drive -> chorus -> tape echo -> reverb ->
// master gain -> DC block -> safety limiter. The web app builds this from native
// WebAudio nodes; here each stage is reimplemented as pure DSP so it runs inside
// the plugin and the headless test harness alike.
//
// Shared stereo-linked compressor: adjustable attack, release and ratio,
// a 9 dB soft knee and automatic gain matching. Defaults: 3 ms / 250 ms / 4:1.
// The serialized MAKEUP field remains for compatibility.
//
// The convolution reverb (generated exponential-noise impulse) is approximated
// by a Freeverb-style network tuned by SIZE — a standard, real-time-safe stand-in
// that gives an equivalent diffuse tail without partitioned FFT convolution.
#pragma once

#include "Params.h"
#include "FxTelemetry.h"
#include "LabFx.h"
#include "ActivityGate.h"
#include "AnalysisTap.h"
#include "PlateReverb.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <cmath>
#include <vector>

namespace fable {

#ifndef FABLE_FLUSH_DENORMAL_DEFINED
#define FABLE_FLUSH_DENORMAL_DEFINED
inline double flushDenormal(double x) noexcept { return (std::abs(x) < 1.0e-24) ? 0.0 : x; }
inline float flushDenormalf(float x) noexcept { return (std::abs(x) < 1.0e-24f) ? 0.0f : x; }
#endif

static constexpr double kDbToLn = 0.1151292546497022842; // ln(10) / 20

// One-pole smoother toward a target (setTargetAtTime equivalent).
struct Smooth {
    float cur = 0, target = 0, coef = 0.01f;
    void  setTime(double tau, double sr) noexcept { coef = (float)(1.0 - std::exp(-1.0 / (tau * sr))); }
    inline float next() noexcept { cur += (target - cur) * coef; return cur; }
    inline float nextN(int n) noexcept {
        if (n > 0) cur += (target - cur) * (1.0f - std::pow(1.0f - coef, (float)n));
        return cur;
    }
    void  snap(float v) noexcept { cur = target = v; }
};

// Chunk-rate parameter ramp. setParams() only sets targets; Fx::process()
// advances one step per Fx::kCoefChunk samples and rebuilds the coefficients
// that depend on it there. An automated EQ/drive/reverb parameter therefore
// glides over ~15 ms in small steps instead of jumping once per host block
// (audio-engine review, finding J1). Steps are linear; smooth a frequency by
// ramping its log2 and exponentiating.
struct ChunkRamp {
    void setSteps(int s) noexcept { steps = s > 1 ? s : 1; }
    void setTarget(float t) noexcept {
        if (t == target) return;
        target = t; step = (t - cur) / (float)steps; left = steps;
    }
    // advances one chunk; returns true while the value is still moving, so the
    // caller only pays for a coefficient rebuild during the ramp
    inline bool next() noexcept {
        if (left <= 0) return false;
        cur = (--left == 0) ? target : cur + step;
        return true;
    }
    void snap(float v) noexcept { cur = target = v; left = 0; step = 0; }
    void snapToTarget() noexcept { cur = target; left = 0; step = 0; }
    float cur = 0, target = 0, step = 0;
    int   left = 0, steps = 8;
};

struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;
    void   lowpass(double freq, double q, double sr) noexcept;
    void   highpass(double freq, double q, double sr) noexcept;
    void   lowShelf(double freq, double gainDb, double sr, double q = 0.7071067811865476) noexcept;
    void   highShelf(double freq, double gainDb, double sr, double q = 0.7071067811865476) noexcept;
    void   peaking(double freq, double q, double gainDb, double sr) noexcept;
    inline double process(double x) noexcept {
        double y = b0 * x + z1;
        z1 = flushDenormal(b1 * x - a1 * y + z2);
        z2 = flushDenormal(b2 * x - a2 * y);
        return y;
    }
    void reset() noexcept { z1 = z2 = 0; }
};

// Shared web FX primitives. These are deliberately small, allocation-free
// state machines so WT-1, BL-1 and DR-1 can use the same dynamics behavior.
class AutoGain {
public:
    explicit AutoGain(double sampleRate = 48000.0) noexcept { prepare(sampleRate); }
    void prepare(double sampleRate) noexcept;
    void reset() noexcept;
    double next(double inL, double inR, double wetL, double wetR) noexcept;
    double gain = 1.0;
private:
    double energyCoef_ = 0, gainCoef_ = 0;
    double input_ = 0, wet_ = 0, target_ = 1;
    int tick_ = 0;
};

class PeakGuard {
public:
    static constexpr double kCeiling = 0.8912509381337456; // -1 dBFS (feedback/output guards)
    static constexpr double kInternalCeiling = 16.0;       // +24 dBFS (inter-stage headroom)
    explicit PeakGuard(double sampleRate = 48000.0, double ceiling = kInternalCeiling) noexcept {
        prepare(sampleRate, ceiling);
    }
    void prepare(double sampleRate, double ceiling = kInternalCeiling) noexcept;
    void setCeiling(double c) noexcept { ceiling_ = (std::isfinite(c) && c > 0.0) ? c : kInternalCeiling; }
    void reset() noexcept { gain = 1.0; }
    double gainFor(double l, double r) noexcept;
    void process(float* L, float* R, int n) noexcept;
    double gain = 1.0;
private:
    double release_ = 0;
    double ceiling_ = kInternalCeiling;
};

// Overflow-safe first-order ADAA tanh helper (used in tape echo feedback & drive).
struct AdaaTanh {
    double zPrev = 0.0, fPrev = 0.0;
    void reset() noexcept { zPrev = 0.0; fPrev = 0.0; }
    static inline double lcosh(double z) noexcept {
        const double a = std::abs(z);
        return a + std::log1p(std::exp(-2.0 * a)) - 0.6931471805599453;
    }
    inline double process(double z) noexcept {
        if (!std::isfinite(z)) z = 0.0;
        z = std::clamp(z, -100.0, 100.0);
        const double f = lcosh(z);
        const double dz = z - zPrev;
        const double y = (std::abs(dz) > 1.0e-5) ? (f - fPrev) / dz : std::tanh(0.5 * (z + zPrev));
        zPrev = z; fPrev = f;
        return y;
    }
};

// Shared 4:1 / 9 dB knee dynamics stage. The web version uses automatic gain
// matching and retains the serialized makeup field for compatibility only.
// Matches DriveColor in ott-worklet.js. One instance per oversampled channel.
class DriveColor {
public:
    void prepare(double sr) noexcept {
        fade_ = 1 - std::exp(-1 / (0.005 * sr * 8));
        smooth_ = 1 - std::exp(-1 / (0.02 * sr));
        pole_ = 1 - std::exp(-2 * 3.141592653589793 * 1000 / sr);
        reset();
    }
    void setParams(float type, float tone) noexcept {
        tapeTarget_ = std::round(type) == 1 ? 1 : 0;
        hardTarget_ = std::round(type) == 2 ? 1 : 0;
        toneTarget_ = std::clamp((double)tone, -1.0, 1.0);
    }
    void reset() noexcept {
        low_ = 0; tape_ = tapeTarget_; hard_ = hardTarget_; tone_ = toneTarget_;
        zPrev_ = 0; fSoftPrev_ = 0; hasSoftPrev_ = true;
    }
    // Stateless static curve evaluation (also used by UI transfer display).
    // Skips unused waveshapers when settled.
    double shape(double x, double k, double norm) noexcept {
        advanceWeights();
        const double z = x * k;
        const double softW = std::max(0.0, 1.0 - tape_ - hard_);
        double y = 0.0;
        if (softW > 0.0) y += softW * std::tanh(z);
        if (tape_ > 0.0) y += tape_ * evalTape(z);
        if (hard_ > 0.0) y += hard_ * std::clamp(z, -1.0, 1.0);
        return y * norm;
    }
    // Stateful 1st-order ADAA waveshaper at 4x rate for alias-reduced audio
    // processing across SOFT, TAPE, and HARD curves. Skips unused shapes.
    double shapeAdaa(double x, double k, double norm) noexcept {
        advanceWeights();
        double z = x * k;
        if (!std::isfinite(z)) z = 0.0;
        z = std::clamp(z, -1000.0, 1000.0);
        const double dz = z - zPrev_;
        const bool useMid = std::abs(dz) <= 1.0e-5;
        const double zm = 0.5 * (z + zPrev_);
        const double softW = std::max(0.0, 1.0 - tape_ - hard_);
        double y = 0.0;
        if (softW > 0.0) {
            if (!hasSoftPrev_) { fSoftPrev_ = AdaaTanh::lcosh(zPrev_); hasSoftPrev_ = true; }
            const double fSoft = AdaaTanh::lcosh(z);
            const double s = useMid ? std::tanh(zm) : (fSoft - fSoftPrev_) / dz;
            fSoftPrev_ = fSoft;
            y += softW * s;
        } else {
            hasSoftPrev_ = false;
        }
        if (tape_ > 0.0) {
            const double t = useMid ? evalTape(zm) : (fTape(z) - fTape(zPrev_)) / dz;
            y += tape_ * t;
        }
        if (hard_ > 0.0) {
            const double h = useMid ? std::clamp(zm, -1.0, 1.0) : (fHard(z) - fHard(zPrev_)) / dz;
            y += hard_ * h;
        }
        zPrev_ = z;
        return y * norm;
    }
    double processTone(double x) noexcept {
        tone_ += (toneTarget_ - tone_) * smooth_;
        low_ = flushDenormal(low_ + pole_ * (x - low_));
        return x + tone_ * (tone_ < 0 ? 0.5 : 1) * (x - low_);
    }
private:
    inline void advanceWeights() noexcept {
        tape_ += (tapeTarget_ - tape_) * fade_;
        if (std::abs(tapeTarget_ - tape_) < 1.0e-9) tape_ = tapeTarget_;
        hard_ += (hardTarget_ - hard_) * fade_;
        if (std::abs(hardTarget_ - hard_) < 1.0e-9) hard_ = hardTarget_;
    }
    static inline double evalTape(double z) noexcept {
        return std::abs(z) < 1.0 ? 1.5 * z - 0.5 * z * z * z : (z > 0.0 ? 1.0 : z < 0.0 ? -1.0 : 0.0);
    }
    static inline double fTape(double z) noexcept {
        const double a = std::abs(z);
        if (a < 1.0) { const double z2 = z * z; return 0.75 * z2 - 0.125 * z2 * z2; }
        return a - 0.375;
    }
    static inline double fHard(double z) noexcept {
        const double a = std::abs(z);
        return a < 1.0 ? 0.5 * z * z : a - 0.5;
    }
    double fade_ = 0, smooth_ = 0, pole_ = 0, low_ = 0;
    double tape_ = 0, hard_ = 0, tone_ = 0;
    double tapeTarget_ = 0, hardTarget_ = 0, toneTarget_ = 0;
    double zPrev_ = 0, fSoftPrev_ = 0;
    bool hasSoftPrev_ = true;
};

class WebCompressor {
public:
    explicit WebCompressor(double sampleRate = 48000.0) { prepare(sampleRate); }
    void prepare(double sampleRate) noexcept;
    void setParams(bool on, float thresholdDb, float attack = 0.003f, float release = 0.25f, float ratio = 4) noexcept;
    // Side-chain (ott-worklet.js setKey): while keyed the detector reads the
    // key through a one-pole high-pass at hpHz (20 Hz is effectively flat) and
    // the automatic makeup is off, or it would undo the ducking.
    void setKey(bool keyed, float hpHz = 20.0f) noexcept;
    bool keyed() const noexcept { return keyed_; }
    void reset() noexcept;
    // key: mono key samples for this block (both detector channels), or
    // null for a silent key. Ignored unless keyed.
    void process(float* L, float* R, int n, const float* key = nullptr) noexcept;
    // keyL/keyR are the key for this sample; they matter only while keyed.
    void processSample(double inL, double inR, double& outL, double& outR,
                       double keyL = 0.0, double keyR = 0.0) noexcept;
    // Detector input per sample (max |L|,|R|, or the filtered key), recorded
    // whether or not the stage is on, for auto-comp (web takeTrace()).
    const DetectorTrace& trace() const noexcept { return *trace_; }
    bool wetTarget = false;
    double env = 0, gain = 1;
    AutoGain autoGain;
private:
    double sr_ = 48000, smooth_ = 0, attack_ = 0, release_ = 0;
    double wet_ = 0, threshold_ = -16, thresholdTarget_ = -16;
    double ratio_ = 4, ratioTarget_ = 4;
    double grDb_ = 0;
    bool keyed_ = false;
    double keyCoef_ = 0, keyLpL_ = 0, keyLpR_ = 0;
    // Heap-held so stack-built engines in tests stay small. Allocated once
    // at construction, never on the audio thread.
    std::unique_ptr<DetectorTrace> trace_ = std::make_unique<DetectorTrace>();
};

// Three-band OTT-style dynamics stage shared by all instrument worklets.
class OttCompressor {
public:
    explicit OttCompressor(double sampleRate = 48000.0) noexcept { prepare(sampleRate); }
    void prepare(double sampleRate) noexcept;
    void setParams(bool on, float depth, float time, float up, float down) noexcept;
    void reset() noexcept;
    void process(float* L, float* R, int n) noexcept;
    void processSample(double inL, double inR, double& outL, double& outR) noexcept;
    double depthTarget = 0, depth = 0;
    std::array<double, 3> env{{0, 0, 0}};
    std::array<double, 3> gain{{1, 1, 1}};
    AutoGain autoGain;
private:
    double sr_ = 48000, lowCoef_ = 0, highCoef_ = 0, smooth_ = 0;
    std::array<double, 4> split_{{0, 0, 0, 0}};
    std::array<double, 3> grDb_{{0, 0, 0}};
    std::array<double, 3> bandsL_{{0, 0, 0}}, bandsR_{{0, 0, 0}};
    std::array<double, 3> attack_{{0, 0, 0}}, release_{{0, 0, 0}};
    double up_ = 1, down_ = 1, time_ = 0;
};

// Power-of-two fractional-read delay line with unsigned bitmask wrapping and
// strict delay clamping (eliminates while-wrap and IEEE-754 OOB hazards).
class DelayLine {
public:
    void prepare(int maxSamples) {
        const int req = std::max(4, maxSamples) + 4;
        int sz = 4;
        while (sz < req && sz < (1 << 28)) sz <<= 1;
        buf_.assign((size_t)sz, 0.0f);
        mask_ = (uint32_t)(sz - 1);
        maxDelay_ = (double)(sz - 4);
        w_ = 0;
    }
    void reset() noexcept { std::fill(buf_.begin(), buf_.end(), 0.0f); w_ = 0; }
    inline void write(float x) noexcept {
        if (buf_.empty()) return;
        buf_[w_] = x;
        w_ = (w_ + 1u) & mask_;
    }
    inline float read(double delaySamples) const noexcept {
        if (buf_.empty()) return 0.0f;
        if (!std::isfinite(delaySamples)) delaySamples = 0.0;
        const double d = std::clamp(delaySamples, 0.0, maxDelay_);
        const uint32_t dInt = (uint32_t)d;
        const float frac = (float)(d - (double)dInt);
        const uint32_t iNew = (w_ - dInt) & mask_;
        const uint32_t iOld = (w_ - dInt - 1u) & mask_;
        const float yNew = buf_[iNew];
        return yNew + frac * (buf_[iOld] - yNew);
    }
    // 4-point Catmull-Rom read for modulated/fractional delays (chorus, echo);
    // integer-delay users (reverb combs, dry alignment) keep read().
    inline float readHermite(double delaySamples) const noexcept {
        if (buf_.empty()) return 0.0f;
        const double minD = maxDelay_ >= 2.0 ? 2.0 : 0.0;
        if (!std::isfinite(delaySamples)) delaySamples = minD;
        const double d = std::clamp(delaySamples, minD, maxDelay_);
        const uint32_t dInt = (uint32_t)d;
        const float t = (float)(d - (double)dInt);
        const float y0 = buf_[(w_ - dInt + 1u) & mask_];
        const float y1 = buf_[(w_ - dInt) & mask_];
        const float y2 = buf_[(w_ - dInt - 1u) & mask_];
        const float y3 = buf_[(w_ - dInt - 2u) & mask_];
        const float c1 = 0.5f * (y2 - y0);
        const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
        return ((c3 * t + c2) * t + c1) * t + y1;
    }
private:
    std::vector<float> buf_;
    uint32_t w_ = 0, mask_ = 0;
    double maxDelay_ = 0.0;
};

// Odd-length Kaiser-windowed half-band FIR (cutoff = rate/4). Two per direction
// give the drive shaper a 4x oversampled path with >60 dB alias rejection in
// the audible region; taps are rate-relative so the design is sample-rate
// independent. Designed once in prepare(), no audio-thread allocation.
//
// Half-band structure: with an odd tap count every tap whose offset from the
// centre is even is exactly zero (design() forces those to 0), and the centre
// tap is 0.5. process() therefore walks only the non-zero taps, and the
// polyphase entry points below additionally skip the multiplies that the
// zero-stuffed interpolator input and the discarded decimation phase waste.
// Measured on the 47/17-tap pair used here: 86 MACs per base sample through
// the 4x drive path instead of 324 (audio-engine review, finding J4).
//
// Verified against the direct form this replaces, driving the full 4x drive
// path (47+17 tap cascade, 48 kHz, float output): max abs error 0.0 on a
// 20 Hz -> 20 kHz swept sine at hard drive, 6.9e-44 on white noise and 1.8e-44
// on an impulse — i.e. equal to the float denormal floor, which is 38 decades
// tighter than the 1e-6 the finding asks for. The impulse peak stays on sample
// 27 and its energy centroid is exactly 27.0, so the group delay and hence
// kDriveLatency are unchanged.
//
// A given instance must be driven in one mode only: process(), or the
// interpolate()/decimate() pair. They keep separate histories.
struct HalfBandFir {
    void design(int taps, double beta);
    void reset() noexcept {
        std::fill(z.begin(), z.end(), 0.0); pos = 0;
        std::fill(hx_.begin(), hx_.end(), 0.0);
        std::fill(he_.begin(), he_.end(), 0.0);
        std::fill(ho_.begin(), ho_.end(), 0.0);
        px_ = pd_ = 0;
    }
    // Generic direct form at the filter's own rate; zero taps skipped.
    inline double process(double x) noexcept {
        z[(size_t)pos] = x;
        double acc = 0; const int n = (int)h.size();
        const size_t nz = nzTap_.size();
        for (size_t k = 0; k < nz; k++) {
            int idx = pos - nzOff_[k]; if (idx < 0) idx += n;
            acc += nzTap_[k] * z[(size_t)idx];
        }
        if (++pos >= n) pos = 0;
        return acc;
    }
    // 2x interpolate: one base-rate sample in, both upsampled samples out.
    // Equivalent to process(2*x) then process(0) on the direct form.
    inline void interpolate(double x, double& y0, double& y1) noexcept {
        if (--px_ < 0) px_ = np_ - 1;
        hx_[(size_t)px_] = x; hx_[(size_t)(px_ + np_)] = x;
        const double* b = hx_.data() + px_;
        double a0 = 0, a1 = 0;
        for (int j = peA_; j <= peB_; j++) a0 += pe_[(size_t)j] * b[j];
        for (int j = poA_; j <= poB_; j++) a1 += po_[(size_t)j] * b[j];
        y0 = 2.0 * a0; y1 = 2.0 * a1;
    }
    // 2x decimate: the two high-rate samples of one output period in, the
    // output at the kept (even) phase out. Equivalent to process(x0) followed
    // by process(x1) keeping the first result.
    inline double decimate(double x0, double x1) noexcept {
        if (--pd_ < 0) pd_ = np_ - 1;
        he_[(size_t)pd_] = x0; he_[(size_t)(pd_ + np_)] = x0;
        ho_[(size_t)pd_] = x1; ho_[(size_t)(pd_ + np_)] = x1;
        const double* be = he_.data() + pd_;
        const double* bo = ho_.data() + pd_;
        double acc = 0;
        for (int j = peA_; j <= peB_; j++) acc += pe_[(size_t)j] * be[j];
        for (int j = poA_; j <= poB_; j++) acc += po_[(size_t)j] * bo[j + 1];
        return acc;
    }
    std::vector<double> h, z; int pos = 0;

private:
    // compact non-zero taps for process(): value plus its delay offset
    std::vector<double> nzTap_; std::vector<int> nzOff_;
    // polyphase decomposition: pe_[j] = h[2j], po_[j] = h[2j+1], with [A,B]
    // the inclusive non-zero index range of each phase
    std::vector<double> pe_, po_;
    int peA_ = 0, peB_ = -1, poA_ = 0, poB_ = -1;
    // per-phase histories, mirror-written so the taps read a contiguous window
    std::vector<double> hx_, he_, ho_;
    int np_ = 1, px_ = 0, pd_ = 0;
};

// 4x drive oversampler stages. The longer first stage narrows the 2x
// transition at 44.1 kHz, where the old 47-tap filter left the least room
// between the audible band and its first image. Both the wet and dry paths use
// kDriveLatency below; keep it derived from the tap counts when retuning.
constexpr int kHB1Taps = 79, kHB2Taps = 33, kHB3Taps = 17;
constexpr double kHBBeta = 8.5;
constexpr int kDriveLatency = (kHB1Taps - 1) / 2 + (kHB2Taps - 1) / 4 + (kHB3Taps - 1) / 8; // 49

// Lookahead brickwall limiter: fixed makeup gain feeding a delayed signal path,
// linked-stereo sliding-window-minimum gain reduction smoothed in the dB domain
// inside the ~1.5 ms lookahead, ~200 ms release, hard -1 dBFS sample-peak
// ceiling by default. A caller can supply a different ceiling; process returns
// applied linear gain.
class LookaheadLimiter {
public:
    void prepare(double sampleRate, double makeup);
    void reset() noexcept;
    int  latencySamples() const noexcept { return la_; }
    inline double process(float& l, float& r, double ceiling = kCeiling) noexcept {
        double xl = l * makeup_, xr = r * makeup_;
        if (!std::isfinite(xl)) xl = 0.0;
        if (!std::isfinite(xr)) xr = 0.0;
        // 4x cubic inter-sample True-Peak (dBTP) estimator over [x0, x1, x2, x3]
        // prevents both inter-sample overshoots and sample-grid peak beating.
        auto isp4 = [](double x0, double x1, double x2, double x3) noexcept {
            const double m50 = -0.0625 * (x0 + x3) + 0.5625 * (x1 + x2);
            const double m25 = -0.0703125 * x0 + 0.8671875 * x1 + 0.2265625 * x2 - 0.0234375 * x3;
            const double m75 = -0.0234375 * x0 + 0.2265625 * x1 + 0.8671875 * x2 - 0.0703125 * x3;
            return std::max({std::abs(x3), std::abs(m25), std::abs(m50), std::abs(m75)});
        };
        const double pkL = isp4(tpL_[0], tpL_[1], tpL_[2], xl);
        const double pkR = isp4(tpR_[0], tpR_[1], tpR_[2], xr);
        tpL_[0] = tpL_[1]; tpL_[1] = tpL_[2]; tpL_[2] = xl;
        tpR_[0] = tpR_[1]; tpR_[1] = tpR_[2]; tpR_[2] = xr;
        const double pk = std::max(pkL, pkR);
        const double gDb = pk > ceiling ? 20.0 * std::log10(ceiling / pk) : 0.0;
        // monotonic ring queue: minimum required gain reduction (dB <= 0) over last la_+1 samples
        while (qh_ != qt_ && qv_[(size_t)prevQ(qt_)] >= gDb) qt_ = prevQ(qt_);
        qv_[(size_t)qt_] = gDb; qi_[(size_t)qt_] = t_; qt_ = nextQ(qt_);
        if (qi_[(size_t)qh_] < t_ - (long long)la_) qh_ = nextQ(qh_);
        const double wminDb = qv_[(size_t)qh_];
        // Instant-attack / hold / smooth-release envelope feeding an la_-sample
        // boxcar average: any peak stays in wminDb for all la_ samples, so the
        // averaged gain reduction ramps smoothly over the full 1.5 ms lookahead
        // and arrives at the exact target dB when the peak exits dlL_/dlR_
        // (zero overshoot, zero hard-clamp aliasing).
        if (wminDb < relDb_) {
            relDb_ = wminDb;
            holdLeft_ = holdSamples_;
        } else if (wminDb < 0.0 && wminDb <= relDb_ + 0.6) {
            holdLeft_ = holdSamples_;
        } else if (holdLeft_ > 0) {
            --holdLeft_;
        } else {
            relDb_ = flushDenormal(relDb_ + (wminDb - relDb_) * rel_);
        }
        if (wminDb == 0.0 && relDb_ > -1.0e-7) relDb_ = 0.0;

        avgSum_ += relDb_ - avgBuf_[(size_t)w_];
        avgBuf_[(size_t)w_] = relDb_;
        envDb_ = flushDenormal(avgSum_ * invLa_);
        if (relDb_ == 0.0 && envDb_ > -1.0e-7) envDb_ = 0.0;

        float dl = dlL_[(size_t)w_], dr = dlR_[(size_t)w_];
        dlL_[(size_t)w_] = (float)xl; dlR_[(size_t)w_] = (float)xr;
        if (++w_ >= la_) {
            w_ = 0;
            // Re-sum on wrap to eliminate any long-term floating-point drift.
            double s = 0.0;
            for (int i = 0; i < la_; ++i) s += avgBuf_[(size_t)i];
            avgSum_ = s;
        }
        ++t_;
        double gg = (envDb_ >= 0.0) ? 1.0 : std::exp(envDb_ * kDbToLn);
        const double pd = std::max(std::abs((double)dl), std::abs((double)dr));
        if (gg * pd > ceiling) gg = ceiling / pd; // safety net for lowered ceiling during lookahead
        l = (float)(dl * gg); r = (float)(dr * gg);
        return gg;
    }
    static constexpr double kCeiling = 0.8912509381337456; // -1 dBFS
private:
    inline int nextQ(int i) const noexcept { return i + 1 < qcap_ ? i + 1 : 0; }
    inline int prevQ(int i) const noexcept { return i > 0 ? i - 1 : qcap_ - 1; }
    std::vector<float> dlL_, dlR_;
    std::vector<double> qv_, avgBuf_; std::vector<long long> qi_;
    int la_ = 72, w_ = 0, qcap_ = 74, qh_ = 0, qt_ = 0;
    int holdSamples_ = 576, holdLeft_ = 0;
    long long t_ = 0;
    double tpL_[3] = {0, 0, 0}, tpR_[3] = {0, 0, 0};
    double envDb_ = 0, relDb_ = 0, avgSum_ = 0, invLa_ = 1.0 / 72.0, rel_ = 0, makeup_ = 1;
};

// Freeverb building blocks.
struct FvComb {
    std::vector<float> buf; int idx = 0; float filt = 0, damp1 = 0.2f, damp2 = 0.8f, feedback = 0.84f;
    void prepare(int n) { buf.assign((size_t)std::max(1, n), 0.0f); idx = 0; filt = 0; }
    void reset() noexcept { std::fill(buf.begin(), buf.end(), 0.0f); filt = 0; }
    inline float process(float in) noexcept {
        float out = buf[(size_t)idx];
        filt = flushDenormalf(out * damp2 + filt * damp1);
        buf[(size_t)idx] = flushDenormalf(in + filt * feedback);
        if (++idx >= (int)buf.size()) idx = 0;
        return out;
    }
};
struct FvAllpass {
    std::vector<float> buf; int idx = 0; float feedback = 0.5f;
    void prepare(int n) { buf.assign((size_t)std::max(1, n), 0.0f); idx = 0; }
    void reset() noexcept { std::fill(buf.begin(), buf.end(), 0.0f); }
    inline float process(float in) noexcept {
        float bufout = buf[(size_t)idx];
        float out = -in + bufout;
        buf[(size_t)idx] = flushDenormalf(in + bufout * feedback);
        if (++idx >= (int)buf.size()) idx = 0;
        return out;
    }
};

class Fx {
public:
    FxTelemetry telemetry() const noexcept { return meter_.read(); }
    void prepare(double sampleRate);
    void setParams(const ParamArray& p, double tempoBpm = 0.0) noexcept; // reads fx.* and master.volume
    // key: the side-chain key for these n samples (mono), or null for a silent
    // key. Only used while fx.comp.sc selects a source.
    void process(float* L, float* R, int n, const float* key = nullptr) noexcept;
    // Key-bus channel the COMP side-chain reads (KICK_CHANNEL, 0-3 = SQ-4
    // tracks), or -1 when it is off.
    int keyChannel() const noexcept { return keyChannel_; }
    const DetectorTrace& compTrace() const noexcept { return comp_.trace(); }
    void reset() noexcept;
    // Route sums for the FX destinations (Engine::fxMod(): DRIVE AMT, DRIVE
    // MIX, CHORUS MIX, DELAY FDBK, DELAY MIX, REVERB MIX), added to the knobs.
    void setMod(const std::array<double, 6>& sums) noexcept;
    // Host beat position for the LAB's tempo-synced GLITCH (optional).
    void setTransport(double ppq, bool playing) noexcept { lab_.setTransport(ppq, playing); }
    // Session tempo for the LAB only (SQ-4); the echo keeps its patch tempo.
    void setLabTempo(double bpm) noexcept { lab_.setTempoOverride(bpm); }
    int  latencySamples() const noexcept { return kDriveLatency + lim_.latencySamples(); }
    float delayTimeTarget() const noexcept { return dlTime_.target; }
    float delayTimeCur() const noexcept { return dlTime_.cur; }
    float delayFbTarget() const noexcept { return dlFb_.target; }
    bool isIdle() const noexcept { return gate_.idle; }
    bool ottActive() const noexcept { return ott_.depthTarget > 0.0; }
    bool compActive() const noexcept { return comp_.wetTarget; }

    // Coefficient-update granularity. process() runs the sample loop in chunks
    // of this length and advances the ChunkRamps between them, so the EQ,
    // drive and reverb coefficients follow an automated parameter at 1.5 kHz
    // (48 kHz / 32) rather than at the host block rate.
    static constexpr int kCoefChunk = 32;

private:
    FxMeter meter_;
    ActivityGate gate_;
    double sr_ = 48000;
    double tempoBpm_ = 120.0;

    // Chunk-rate targets for everything whose coefficients are expensive to
    // rebuild. setParams() feeds these; advanceCoefs() consumes them.
    // All 12 continuous EQ parameters glide in dB / log2(Hz) / log2(Q) space.
    ChunkRamp eqLoDb_, eqMidDb_, eqMid2Db_, eqHiDb_;
    ChunkRamp eqLoF2_, eqMidF2_, eqMid2F2_, eqHiF2_;
    ChunkRamp eqLoQ2_, eqMidQ2_, eqMid2Q2_, eqHiQ2_;
    ChunkRamp driveAmt_, chRateT_, chDepthT_, verbSize_;
    float eqLoHz_ = 120, eqMidHz_ = 900, eqMid2Hz_ = 2500, eqHiHz_ = 6000;
    float eqLoQ_ = 0.70710678f, eqMidQ_ = 0.9f, eqMid2Q_ = 0.9f, eqHiQ_ = 0.70710678f;
    int  rampSteps_ = 8;  // nominal ~15 ms at the fixed coefficient clock
    int  coefSamples_ = 0; // samples remaining until the next coefficient step
    void setRampSteps(int steps) noexcept;
    bool primed_ = false;    // first setParams after prepare() lands instantly
    bool forceCoefs_ = true; // rebuild everything on the next chunk boundary
    void advanceCoefs(bool force) noexcept;

    // Four-band parametric EQ (first FX).
    Biquad eqLoL_, eqLoR_, eqMidL_, eqMidR_, eqMid2L_, eqMid2R_, eqHiL_, eqHiR_;
    int eqLoType_ = 0, eqMidType_ = 1, eqMid2Type_ = 1, eqHiType_ = 2;
    bool eqLoOn_ = true, eqMidOn_ = true, eqMid2On_ = true, eqHiOn_ = true;
    std::array<bool, 4> eqBandDirty_{{true, true, true, true}};

    // drive
    float driveK_ = 1, drivePre_ = 1, driveNorm_ = 1.0f;
    double driveEngage_ = 0.0; // smooth 0->1 ramp from clean unity at amt == 0
    Smooth driveWet_, driveDry_;
    HalfBandFir up1L_, up2L_, up3L_, dn3L_, dn2L_, dn1L_; // 8x oversampler L
    HalfBandFir up1R_, up2R_, up3R_, dn3R_, dn2R_, dn1R_; // 8x oversampler R
    DelayLine dryL_, dryR_; // constant-latency dry path aligned with the shaper FIRs
    // true while the wet gain is zero (stage OFF or MIX 0): the 8x shaper is
    // skipped entirely and the dry delay carries the signal
    bool driveSilent_ = false;
    DriveColor driveColorL_, driveColorR_;
    float driveChannel(HalfBandFir& u1, HalfBandFir& u2, HalfBandFir& u3,
                       HalfBandFir& d3, HalfBandFir& d2, HalfBandFir& d1,
                       double x, DriveColor& color) noexcept;

    // chorus
    double chPhase_ = 0;
    float  chRate_ = 0.6f, chDepth_ = 0.5f;
    Smooth chWet_, chDry_;
    DelayLine chDl1_, chDl2_;
    bool chorusOff_ = false, chorusGated_ = false;

    // Tape echo. The original delay ids remain the base time/feedback/mix;
    // appended controls add tone loss, saturation, drift, width, mode and BPM
    // sync while retaining the same delay buffer and latency contract.
    struct TapePhasor {
        double re = 1.0, im = 0.0, c = 1.0, s = 0.0, hz = 0.0, initPhase = 0.0;
        void prepare(double freqHz, double phase0, double sr) noexcept {
            hz = freqHz; initPhase = phase0;
            const double w = 2.0 * 3.14159265358979323846 * hz / sr;
            c = std::cos(w); s = std::sin(w);
            sync(0.0);
        }
        void sync(double tSec) noexcept {
            const double ph = 2.0 * 3.14159265358979323846 * hz * tSec + initPhase;
            re = std::cos(ph); im = std::sin(ph);
        }
        inline double step() noexcept {
            const double out = im;
            const double nRe = re * c - im * s;
            const double nIm = re * s + im * c;
            re = nRe; im = nIm;
            return out;
        }
        inline void renorm() noexcept {
            const double g = 0.5 * (3.0 - (re * re + im * im));
            re *= g; im *= g;
        }
    };
    Smooth dlTime_, dlFb_, dlWet_, dlDry_;
    DelayLine dlL_, dlR_;
    Biquad dlDamp_, dlDampR_, dlHpL_, dlHpR_;
    Smooth dlSat_, dlWow_, dlFlutter_, dlWidth_, dlMode_;
    Smooth dlToneLog_; // per-sample log2(Hz) smoother for tape echo damping
    float dlToneCur_ = 4500.0f;
    AdaaTanh dlSatL_, dlSatR_;
    std::array<TapePhasor, 6> tapeOsc_{};
    uint32_t tapeRenormTick_ = 0;
    void syncTapePhasors() noexcept;
    double tapeClock_ = 0, dlDriftL_ = 0, dlDriftR_ = 0;
    bool delayInitialized_ = false;
    bool delayOff_ = false, delayGated_ = false;

    // reverb
    std::array<FvComb, 8> combL_, combR_;
    std::array<FvAllpass, 4> apL_, apR_;
    Smooth verbWet_, verbDry_;
    float roomSize_ = 0.84f;
    bool verbOff_ = false, verbGated_ = false;
    // Modulatable controls: knob values, stage switches and route sums.
    std::array<float, 6> modBase_{};
    std::array<bool, 6>  modOn_{};
    std::array<double, 6> mod_{};
    void  applyMod() noexcept;
    // PLATE algorithm (fx.reverb.type 1); crossfades cleanly on type switch.
    PlateReverb plate_;
    int   verbType_ = 0;
    int   verbXfTotal_ = 192, verbXfLeft_ = 0;
    float verbDamp_ = 0.5f;
    bool  plateDirty_ = true; // DAMP changed: update the tank at the next coefficient step
    void  resetRoom() noexcept;
    void  resetPlate() noexcept;
    void  resetVerb() noexcept; // clear both reverb networks

    // shared web dynamics: OTT -> leveling compressor
    OttCompressor ott_;
    WebCompressor comp_;
    PeakGuard headroomInput_, headroomEq_, headroomOtt_, headroomComp_;
    PeakGuard headroomDrive_, headroomChorus_, headroomDelay_, headroomReverb_;
    LabFx lab_;            // LAB page, between drive and chorus
    PeakGuard headroomLab_;
    PeakGuard delayFeedbackGuard_;
    bool compOff_ = false, compGated_ = false;
    int keyChannel_ = -1;

    // master + limiter
    Smooth masterGain_;
    Biquad dcL_, dcR_;
    LookaheadLimiter lim_; // WebAudio-spec makeup applied inside, computed in prepare()
};

} // namespace fable
