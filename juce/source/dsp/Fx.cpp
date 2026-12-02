#include "Fx.h"
#include <algorithm>
#include <cmath>

namespace fable {

static constexpr double PI = 3.14159265358979323846;

// Safety-limiter static curve: threshold -8 dB (~0.398), ratio 14. Shared by
// the gain computer in process() and the WebAudio-matching makeup gain.
static constexpr double kLimThr = 0.398, kLimRatio = 14.0;

// ---------------- Biquad designs (RBJ cookbook) ----------------
void Biquad::lowpass(double freq, double q, double sr) noexcept {
    double w0 = 2 * PI * std::clamp(freq, 5.0, sr * 0.49) / sr;
    double cw = std::cos(w0), sw = std::sin(w0);
    double alpha = sw / (2 * q);
    double a0 = 1 + alpha;
    b0 = (1 - cw) / 2 / a0;
    b1 = (1 - cw) / a0;
    b2 = b0;
    a1 = (-2 * cw) / a0;
    a2 = (1 - alpha) / a0;
}
void Biquad::highpass(double freq, double q, double sr) noexcept {
    double w0 = 2 * PI * std::clamp(freq, 5.0, sr * 0.49) / sr;
    double cw = std::cos(w0), sw = std::sin(w0);
    double alpha = sw / (2 * q);
    double a0 = 1 + alpha;
    b0 = (1 + cw) / 2 / a0;
    b1 = -(1 + cw) / a0;
    b2 = b0;
    a1 = (-2 * cw) / a0;
    a2 = (1 - alpha) / a0;
}
// EQ designs — RBJ shelving/peaking. gainDb 0 yields exact unity (transparent
// bypass). Shelf slope S = 1; peaking uses the passed Q.
void Biquad::lowShelf(double freq, double gainDb, double sr, double q) noexcept {
    double A = std::pow(10.0, gainDb / 40.0);
    double w0 = 2 * PI * std::clamp(freq, 5.0, sr * 0.49) / sr;
    double cw = std::cos(w0), sw = std::sin(w0);
    double alpha = sw / (2 * q);
    double tsa = 2 * std::sqrt(A) * alpha;
    double a0 = (A + 1) + (A - 1) * cw + tsa;
    b0 = A * ((A + 1) - (A - 1) * cw + tsa) / a0;
    b1 = 2 * A * ((A - 1) - (A + 1) * cw) / a0;
    b2 = A * ((A + 1) - (A - 1) * cw - tsa) / a0;
    a1 = -2 * ((A - 1) + (A + 1) * cw) / a0;
    a2 = ((A + 1) + (A - 1) * cw - tsa) / a0;
}
void Biquad::highShelf(double freq, double gainDb, double sr, double q) noexcept {
    double A = std::pow(10.0, gainDb / 40.0);
    double w0 = 2 * PI * std::clamp(freq, 5.0, sr * 0.49) / sr;
    double cw = std::cos(w0), sw = std::sin(w0);
    double alpha = sw / (2 * q);
    double tsa = 2 * std::sqrt(A) * alpha;
    double a0 = (A + 1) - (A - 1) * cw + tsa;
    b0 = A * ((A + 1) + (A - 1) * cw + tsa) / a0;
    b1 = -2 * A * ((A - 1) + (A + 1) * cw) / a0;
    b2 = A * ((A + 1) + (A - 1) * cw - tsa) / a0;
    a1 = 2 * ((A - 1) - (A + 1) * cw) / a0;
    a2 = ((A + 1) - (A - 1) * cw - tsa) / a0;
}

// ---------------- shared web dynamics --------------------------------------
void AutoGain::prepare(double sampleRate) noexcept {
    energyCoef_ = 1.0 - std::exp(-1.0 / (0.3 * sampleRate));
    gainCoef_ = 1.0 - std::exp(-1.0 / (0.15 * sampleRate));
    reset();
}

void AutoGain::reset() noexcept {
    input_ = wet_ = 0.0;
    gain = target_ = 1.0;
    tick_ = 0;
}

double AutoGain::next(double inL, double inR, double wetL, double wetR) noexcept {
    const double input = 0.5 * (inL * inL + inR * inR);
    const double wet = 0.5 * (wetL * wetL + wetR * wetR);
    input_ = flushDenormal(input_ + (input - input_) * energyCoef_);
    wet_ = flushDenormal(wet_ + (wet - wet_) * energyCoef_);
    if (tick_ == 0 && input > 1.0e-12 && input_ > 1.0e-12 && wet_ > 1.0e-16)
        target_ = std::max(0.003981071706, std::min(15.848931925, std::sqrt(input_ / wet_)));
    tick_ = (tick_ + 1) & 15;
    gain += (target_ - gain) * gainCoef_;
    return gain;
}

void PeakGuard::prepare(double sampleRate, double ceiling) noexcept {
    release_ = 1.0 - std::exp(-1.0 / (0.08 * sampleRate));
    setCeiling(ceiling);
    reset();
}

double PeakGuard::gainFor(double l, double r) noexcept {
    if (!std::isfinite(l) || !std::isfinite(r)) return 0.0;
    const double peak = std::max(std::abs(l), std::abs(r));
    const double required = peak > ceiling_ ? ceiling_ / peak : 1.0;
    gain = std::min(required, gain + (1.0 - gain) * release_);
    if (required == 1.0 && 1.0 - gain < 1.0e-8) gain = 1.0;
    return gain;
}

void PeakGuard::process(float* L, float* R, int n) noexcept {
    for (int i = 0; i < n; ++i) {
        double l = L[i], r = R[i];
        if (!std::isfinite(l) || !std::isfinite(r)) { L[i] = R[i] = 0.0f; continue; }
        const double g = gainFor(l, r);
        if (g != 1.0) { L[i] = (float)(l * g); R[i] = (float)(r * g); }
    }
}

static inline double webCompGainDb(double xDb, double thresholdDb, double ratio) noexcept {
    const double over = xDb - thresholdDb;
    if (over <= 0.0) return 0.0;
    const double slope = 1.0 / ratio - 1.0;
    if (over < 9.0) return slope * over * over / 18.0;
    return slope * (over - 4.5);
}

// C1 quadratic soft ramp approximating max(0, u) with knee width w (> 0).
static inline double ottSoftRamp(double u, double w) noexcept {
    const double half = 0.5 * w;
    if (u <= -half) return 0.0;
    if (u < half) {
        const double t = u + half;
        return (t * t) / (2.0 * w);
    }
    return u;
}

void WebCompressor::prepare(double sampleRate) noexcept {
    sr_ = sampleRate;
    smooth_ = 1.0 - std::exp(-1.0 / (0.02 * sr_));
    attack_ = 1.0 - std::exp(-1.0 / (0.003 * sr_));
    release_ = 1.0 - std::exp(-1.0 / (0.25 * sr_));
    autoGain.prepare(sr_);
    wetTarget = false;
    threshold_ = thresholdTarget_ = -16.0;
    ratio_ = ratioTarget_ = 4;
    keyed_ = false;
    setKey(false);
    reset();
}

void WebCompressor::setParams(bool on, float thresholdDb, float attack, float release, float ratio) noexcept {
    attack_ = 1.0 - std::exp(-1.0 / (std::clamp((double)attack, 0.0001, 0.1) * sr_));
    release_ = 1.0 - std::exp(-1.0 / (std::clamp((double)release, 0.01, 2.0) * sr_));
    ratioTarget_ = std::clamp((double)ratio, 1.0, 20.0);
    wetTarget = on;
    thresholdTarget_ = std::max(-40.0, std::min(0.0, (double)thresholdDb));
}

void WebCompressor::setKey(bool keyed, float hpHz) noexcept {
    if (keyed != keyed_) { keyLpL_ = keyLpR_ = 0.0; autoGain.reset(); }
    keyed_ = keyed;
    keyCoef_ = 1.0 - std::exp(-2.0 * PI * std::clamp((double)hpHz, 10.0, 1000.0) / sr_);
}

void WebCompressor::reset() noexcept {
    env = 0.0; gain = 1.0; grDb_ = 0.0;
    wet_ = 0.0; autoGain.reset();
    keyLpL_ = keyLpR_ = 0.0;
}

void WebCompressor::processSample(double inL, double inR, double& outL, double& outR,
                                  double keyL, double keyR) noexcept {
    double peak;
    if (keyed_) {
        keyLpL_ = flushDenormal(keyLpL_ + keyCoef_ * (keyL - keyLpL_));
        keyLpR_ = flushDenormal(keyLpR_ + keyCoef_ * (keyR - keyLpR_));
        peak = std::max(std::abs(keyL - keyLpL_), std::abs(keyR - keyLpR_));
    } else {
        peak = std::max(std::abs(inL), std::abs(inR));
    }
    trace_->push((float)peak);
    if (!wetTarget && wet_ < 1.0e-6) {
        if (wet_ != 0.0) { wet_ = 0.0; reset(); }
        outL = inL; outR = inR; return;
    }
    env = flushDenormal(env + (peak - env) * (peak > env ? attack_ : release_));
    threshold_ += (thresholdTarget_ - threshold_) * smooth_;
    ratio_ += (ratioTarget_ - ratio_) * smooth_;
    // Per-sample dB-domain gain reduction (no 32-sample decimation or linear gain stepping).
    const double envDb = 20.0 * std::log10(std::max(1.0e-9, env));
    grDb_ = webCompGainDb(envDb, threshold_, ratio_);
    gain = (grDb_ == 0.0) ? 1.0 : std::exp(grDb_ * kDbToLn);
    const double g = keyed_ ? gain : gain * autoGain.next(inL, inR, gain * inL, gain * inR);
    wet_ += ((wetTarget ? 1.0 : 0.0) - wet_) * smooth_;
    outL = inL + wet_ * (g * inL - inL);
    outR = inR + wet_ * (g * inR - inR);
}

void WebCompressor::process(float* L, float* R, int n, const float* key) noexcept {
    for (int i = 0; i < n; ++i) {
        const double k = key ? key[i] : 0.0;
        double l, r; processSample(L[i], R[i], l, r, k, k);
        L[i] = (float)l; R[i] = (float)r;
    }
}

void OttCompressor::prepare(double sampleRate) noexcept {
    sr_ = sampleRate;
    lowCoef_ = 1.0 - std::exp(-2.0 * PI * 120.0 / sr_);
    highCoef_ = 1.0 - std::exp(-2.0 * PI * 2500.0 / sr_);
    smooth_ = 1.0 - std::exp(-1.0 / (0.015 * sr_));
    autoGain.prepare(sr_);
    // Force the time-dependent envelope coefficients to be rebuilt for the
    // new sample rate, even when the serialized TIME value is unchanged.
    time_ = 0.0;
    setParams(false, 0.35f, 1.0f, 1.0f, 1.0f);
    reset();
}

void OttCompressor::setParams(bool on, float d, float time, float up, float down) noexcept {
    depthTarget = on ? std::max(0.0, std::min(1.0, (double)d)) : 0.0;
    up_ = std::max(0.0, std::min(2.0, (double)up));
    down_ = std::max(0.0, std::min(2.0, (double)down));
    time = (float)std::max(0.01, std::min(10.0, (double)time));
    if (time != time_) {
        time_ = time;
        const double a[3] = {0.008, 0.003, 0.001};
        const double r[3] = {0.18, 0.12, 0.08};
        for (int b = 0; b < 3; ++b) {
            attack_[(size_t)b] = 1.0 - std::exp(-1.0 / (std::max(1.0e-4, a[b] * time_) * sr_));
            release_[(size_t)b] = 1.0 - std::exp(-1.0 / (std::max(1.0e-4, r[b] * time_) * sr_));
        }
    }
}

void OttCompressor::reset() noexcept {
    split_.fill(0.0); env.fill(0.0); gain.fill(1.0); grDb_.fill(0.0);
    bandsL_.fill(0.0); bandsR_.fill(0.0); depth = 0.0;
    autoGain.reset();
}

void OttCompressor::processSample(double inL, double inR, double& outL, double& outR) noexcept {
    if (depthTarget == 0.0 && depth < 1.0e-6) {
        if (depth != 0.0) { depth = 0.0; reset(); }
        outL = inL; outR = inR; return;
    }
    auto& s = split_;
    s[0] = flushDenormal(s[0] + lowCoef_ * (inL - s[0]));
    s[1] = flushDenormal(s[1] + lowCoef_ * (inR - s[1]));
    s[2] = flushDenormal(s[2] + highCoef_ * (inL - s[0] - s[2]));
    s[3] = flushDenormal(s[3] + highCoef_ * (inR - s[1] - s[3]));
    bandsL_[0] = s[0]; bandsL_[1] = s[2]; bandsL_[2] = inL - s[0] - s[2];
    bandsR_[0] = s[1]; bandsR_[1] = s[3]; bandsR_[2] = inR - s[1] - s[3];
    double wetL = 0, wetR = 0;
    for (int b = 0; b < 3; ++b) {
        const size_t bi = (size_t)b;
        const double peak = std::max(std::abs(bandsL_[bi]), std::abs(bandsR_[bi]));
        env[bi] = flushDenormal(env[bi] + (peak - env[bi]) *
            (peak > env[bi] ? attack_[bi] : release_[bi]));
        const double db = 20.0 * std::log10(std::max(1.0e-9, env[bi]));
        const double floor = std::clamp((db + 90.0) / 18.0, 0.0, 1.0);
        // C1 6 dB quadratic soft knees at -36 dB (upward) and -18 dB (downward).
        const double boost = std::min(24.0, ottSoftRamp(-36.0 - db, 6.0) * 0.75) * up_ * floor;
        const double cut = ottSoftRamp(db + 18.0, 6.0) * 0.9 * down_;
        const double targetGrDb = boost - cut;
        grDb_[bi] = flushDenormal(grDb_[bi] + (targetGrDb - grDb_[bi]) *
            (targetGrDb < grDb_[bi] ? attack_[bi] : release_[bi]));
        gain[bi] = (grDb_[bi] == 0.0) ? 1.0 : std::exp(grDb_[bi] * kDbToLn);
        wetL += bandsL_[bi] * gain[bi];
        wetR += bandsR_[bi] * gain[bi];
    }
    depth += (depthTarget - depth) * smooth_;
    const double compensation = autoGain.next(inL, inR, wetL, wetR);
    outL = inL + depth * (wetL * compensation - inL);
    outR = inR + depth * (wetR * compensation - inR);
}

void OttCompressor::process(float* L, float* R, int n) noexcept {
    for (int i = 0; i < n; ++i) {
        double l, r; processSample(L[i], R[i], l, r);
        L[i] = (float)l; R[i] = (float)r;
    }
}
void Biquad::peaking(double freq, double q, double gainDb, double sr) noexcept {
    double A = std::pow(10.0, gainDb / 40.0);
    double w0 = 2 * PI * std::clamp(freq, 5.0, sr * 0.49) / sr;
    double cw = std::cos(w0), sw = std::sin(w0);
    double alpha = sw / (2 * q);
    double a0 = 1 + alpha / A;
    b0 = (1 + alpha * A) / a0;
    b1 = (-2 * cw) / a0;
    b2 = (1 - alpha * A) / a0;
    a1 = (-2 * cw) / a0;
    a2 = (1 - alpha / A) / a0;
}

// ---------------- shared oversampling / limiter helpers ----------------
static double besselI0(double x) {
    double sum = 1, term = 1;
    for (int k = 1; k < 64; k++) {
        term *= x * x / (4.0 * k * k);
        sum += term;
        if (term < 1e-16 * sum) break;
    }
    return sum;
}

void HalfBandFir::design(int taps, double beta) {
    h.assign((size_t)taps, 0.0);
    double M = taps - 1, ib = besselI0(beta);
    for (int i = 0; i < taps; i++) {
        double m = i - M * 0.5;
        double sinc = std::fpclassify(m) == FP_ZERO ? 0.5 : std::sin(PI * 0.5 * m) / (PI * m);
        double t = 2.0 * m / M;
        h[(size_t)i] = sinc * besselI0(beta * std::sqrt(std::max(0.0, 1.0 - t * t))) / ib;
    }
    // Half-band: force the structurally-zero taps to exact zero. sin(PI*m/2)
    // for an even integer m evaluates to ~1e-16, not 0, so the direct form was
    // paying for taps ~320 dB down. Zeroing them makes the polyphase split
    // below exact and the skipped multiplies free of any error.
    if (taps % 2 == 1) {
        int c = (taps - 1) / 2;
        for (int i = 0; i < taps; i++)
            if (i != c && ((i - c) % 2) == 0) h[(size_t)i] = 0.0;
    }

    // compact non-zero tap list for the generic direct form
    nzTap_.clear(); nzOff_.clear();
    for (int i = 0; i < taps; i++)
        if (h[(size_t)i] != 0.0) { nzTap_.push_back(h[(size_t)i]); nzOff_.push_back(i); }

    // polyphase split; np_ covers the longest history either entry point reads
    pe_.assign((size_t)((taps + 1) / 2), 0.0);
    po_.assign((size_t)(taps / 2), 0.0);
    for (size_t j = 0; j < pe_.size(); j++) pe_[j] = h[2 * j];
    for (size_t j = 0; j < po_.size(); j++) po_[j] = h[2 * j + 1];
    auto range = [](const std::vector<double>& v, int& a, int& b) {
        a = 0; b = -1;
        for (int j = 0; j < (int)v.size(); j++)
            if (v[(size_t)j] != 0.0) { if (b < 0) a = j; b = j; }
    };
    range(pe_, peA_, peB_);
    range(po_, poA_, poB_);
    np_ = (int)std::max(pe_.size(), po_.size() + 1);
    hx_.assign((size_t)(2 * np_), 0.0);
    he_.assign((size_t)(2 * np_), 0.0);
    ho_.assign((size_t)(2 * np_), 0.0);
    px_ = pd_ = 0;

    z.assign((size_t)taps, 0.0);
    pos = 0;
}

void LookaheadLimiter::prepare(double sampleRate, double makeup) {
    la_ = std::max(8, (int)std::lround(0.0015 * sampleRate)); // ~1.5 ms lookahead
    qcap_ = la_ + 2;
    dlL_.assign((size_t)la_, 0.0f);
    dlR_.assign((size_t)la_, 0.0f);
    avgBuf_.assign((size_t)la_, 0.0);
    qv_.assign((size_t)qcap_, 0.0);
    qi_.assign((size_t)qcap_, 0);
    invLa_ = 1.0 / (double)la_;
    rel_ = 1.0 - std::exp(-1.0 / (0.2 * sampleRate)); // ~200 ms release
    holdSamples_ = std::max(1, (int)std::lround(0.012 * sampleRate)); // 12 ms hold prevents bass-cycle limiter ripple
    makeup_ = makeup;
    reset();
}

void LookaheadLimiter::reset() noexcept {
    std::fill(dlL_.begin(), dlL_.end(), 0.0f);
    std::fill(dlR_.begin(), dlR_.end(), 0.0f);
    std::fill(avgBuf_.begin(), avgBuf_.end(), 0.0);
    std::fill(qv_.begin(), qv_.end(), 0.0);
    std::fill(qi_.begin(), qi_.end(), 0);
    qh_ = qt_ = 0; w_ = 0; t_ = 0; envDb_ = 0.0; relDb_ = 0.0; avgSum_ = 0.0; holdLeft_ = 0;
    tpL_[0] = tpL_[1] = tpL_[2] = 0.0;
    tpR_[0] = tpR_[1] = tpR_[2] = 0.0;
}

// ---------------- Freeverb tuning (classic constants, scaled to sr) ----------------
static const int COMB_TUNE[8]   = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
static const int AP_TUNE[4]     = {556, 441, 341, 225};
static const int STEREO_SPREAD  = 23;

// PLATE wet trim, so a type switch keeps the wet level. At SIZE 0.8 the tank
// is 2.6 dB louder than the ROOM network under a held sound and 4.6 dB louder
// in the tail; the trim sits between the two. Mirrors worklet.js.
static constexpr float kPlateGain = 0.62f;

void Fx::resetRoom() noexcept {
    for (auto& c : combL_) c.reset();
    for (auto& c : combR_) c.reset();
    for (auto& a : apL_) a.reset();
    for (auto& a : apR_) a.reset();
}

void Fx::resetPlate() noexcept {
    plate_.reset();
}

void Fx::resetVerb() noexcept {
    resetRoom();
    resetPlate();
    verbXfLeft_ = 0;
}

void Fx::syncTapePhasors() noexcept {
    const double tSec = tapeClock_ / sr_;
    for (auto& osc : tapeOsc_) osc.sync(tSec);
    tapeRenormTick_ = 0;
}

// Equal-power wet/dry gain for an FX stage's mix knob.
static inline float mixGate(bool on, float amount, bool wet) noexcept {
    if (wet) return on ? (float)std::sin(amount * PI / 2) : 0.0f;
    return on ? (float)std::cos(amount * PI / 2) : 1.0f;
}

// Route sums for the FX destinations (Engine::fxMod()), added to the knob
// values: drive amount, drive / chorus mix, delay feedback and mix, reverb mix.
void Fx::setMod(const std::array<double, 6>& sums) noexcept {
    if (sums == mod_) return;
    mod_ = sums;
    applyMod();
}
// Targets of the six modulatable controls: knob value plus route sum over the
// control's range (the Lin curve rule), inside that range.
void Fx::applyMod() noexcept {
    static constexpr float span[6] = {1, 1, 1, 0.92f, 1, 1};
    float v[6];
    for (size_t i = 0; i < 6; i++)
        v[i] = std::max(0.0f, std::min(span[i], modBase_[i] + (float)mod_[i] * span[i]));
    driveAmt_.setTarget(v[0]);
    driveWet_.target = mixGate(modOn_[1], v[1], true);
    driveDry_.target = mixGate(modOn_[1], v[1], false);
    chWet_.target = mixGate(modOn_[2], v[2] * 0.8f, true);
    chDry_.target = mixGate(modOn_[2], v[2] * 0.8f, false);
    dlFb_.target = v[3];
    dlWet_.target = mixGate(modOn_[4], v[4] * 0.85f, true);
    dlDry_.target = mixGate(modOn_[4], v[4] * 0.85f, false);
    verbWet_.target = mixGate(modOn_[5], v[5] * 0.9f, true);
    verbDry_.target = mixGate(modOn_[5], v[5] * 0.9f, false);
}

void Fx::prepare(double sampleRate) {
    meter_.prepare(sampleRate);
    sr_ = sampleRate;
    driveColorL_.prepare(sr_); driveColorR_.prepare(sr_);
    double scale = sr_ / 44100.0;

    for (size_t i = 0; i < 8; i++) {
        combL_[i].prepare((int)(COMB_TUNE[i] * scale));
        combR_[i].prepare((int)((COMB_TUNE[i] + STEREO_SPREAD) * scale));
    }
    for (size_t i = 0; i < 4; i++) {
        apL_[i].prepare((int)(AP_TUNE[i] * scale));
        apR_[i].prepare((int)((AP_TUNE[i] + STEREO_SPREAD) * scale));
        apL_[i].feedback = apR_[i].feedback = 0.5f;
    }

    chDl1_.prepare((int)(0.05 * sr_));
    chDl2_.prepare((int)(0.05 * sr_));
    dlL_.prepare((int)(2.0 * sr_) + 4);
    dlR_.prepare((int)(2.0 * sr_) + 4);

    // Tape echo wow/flutter phasors (replaces 6x std::sin per sample).
    tapeOsc_[0].prepare(0.23, 0.0, sr_);
    tapeOsc_[1].prepare(0.37, 0.0, sr_);
    tapeOsc_[2].prepare(6.70, 0.0, sr_);
    tapeOsc_[3].prepare(0.23, 1.8, sr_);
    tapeOsc_[4].prepare(0.41, 0.7, sr_);
    tapeOsc_[5].prepare(8.30, 1.1, sr_);

    driveWet_.setTime(0.02, sr_); driveDry_.setTime(0.02, sr_);
    chWet_.setTime(0.02, sr_); chDry_.setTime(0.02, sr_);
    dlTime_.setTime(0.08, sr_); dlFb_.setTime(0.02, sr_);
    dlWet_.setTime(0.02, sr_); dlDry_.setTime(0.02, sr_);
    dlSat_.setTime(0.03, sr_); dlWow_.setTime(0.03, sr_);
    dlFlutter_.setTime(0.03, sr_); dlWidth_.setTime(0.03, sr_); dlMode_.setTime(0.03, sr_);
    dlToneLog_.setTime(0.03, sr_);
    dlToneLog_.snap(std::log2(4500.0f));
    dlToneCur_ = 4500.0f;
    verbWet_.setTime(0.02, sr_); verbDry_.setTime(0.02, sr_);
    verbXfTotal_ = std::max(1, (int)std::lround(0.004 * sr_));
    masterGain_.setTime(0.02, sr_);
    driveDry_.snap(1); chDry_.snap(1); dlDry_.snap(1); verbDry_.snap(1); dlWidth_.snap(1);

    // ~15 ms of chunk-rate glide for the coefficient-bearing parameters
    rampSteps_ = (int)std::lround(0.015 * sr_ / (double)kCoefChunk);
    setRampSteps(rampSteps_);
    coefSamples_ = 0;
    primed_ = false; // the first setParams after a prepare() lands instantly

    dcL_.highpass(8, 0.707, sr_);
    dcR_.highpass(8, 0.707, sr_);
    // 4x drive oversampler: cascaded Kaiser half-band FIR pairs (>60 dB
    // rejection in the audible-alias region), designed once here.
    up1L_.design(kHB1Taps, kHBBeta); up2L_.design(kHB2Taps, kHBBeta); up3L_.design(kHB3Taps, kHBBeta);
    dn3L_.design(kHB3Taps, kHBBeta); dn2L_.design(kHB2Taps, kHBBeta); dn1L_.design(kHB1Taps, kHBBeta);
    up1R_.design(kHB1Taps, kHBBeta); up2R_.design(kHB2Taps, kHBBeta); up3R_.design(kHB3Taps, kHBBeta);
    dn3R_.design(kHB3Taps, kHBBeta); dn2R_.design(kHB2Taps, kHBBeta); dn1R_.design(kHB1Taps, kHBBeta);
    dryL_.prepare(kDriveLatency + 4);
    dryR_.prepare(kDriveLatency + 4);
    dlDamp_.lowpass(4500, 0.707, sr_); dlDampR_.lowpass(4500, 0.707, sr_);
    dlHpL_.highpass(45, 0.707, sr_); dlHpR_.highpass(45, 0.707, sr_);
    ott_.prepare(sr_); comp_.prepare(sr_);
    // Inter-stage guards use +24 dBFS (kInternalCeiling) for transparent internal headroom.
    headroomInput_.prepare(sr_, PeakGuard::kInternalCeiling);
    headroomEq_.prepare(sr_, PeakGuard::kInternalCeiling);
    headroomOtt_.prepare(sr_, PeakGuard::kInternalCeiling);
    headroomComp_.prepare(sr_, PeakGuard::kInternalCeiling);
    headroomDrive_.prepare(sr_, PeakGuard::kInternalCeiling);
    headroomChorus_.prepare(sr_, PeakGuard::kInternalCeiling);
    lab_.prepare(sr_);
    headroomLab_.prepare(sr_, PeakGuard::kInternalCeiling);
    headroomDelay_.prepare(sr_, PeakGuard::kInternalCeiling);
    headroomReverb_.prepare(sr_, PeakGuard::kInternalCeiling);
    // Delay feedback loop guard retains -1 dBFS ceiling to tame runaway feedback.
    delayFeedbackGuard_.prepare(sr_, PeakGuard::kCeiling);
    plate_.prepare(sr_);

    // WebAudio's DynamicsCompressor applies spec-defined makeup gain
    // ((1/c(1))^0.6, c = static curve at 0 dBFS). The web app's limiter IS that
    // node, so keep its ~4.5 dB makeup ahead of the lookahead limiter or the
    // plugin sits under the web app's loudness.
    double c1 = std::pow(1.0 / kLimThr, 1.0 / kLimRatio - 1.0);
    lim_.prepare(sr_, std::pow(1.0 / c1, 0.6));

    reset(); // full state clear: re-prepare must never keep stale recursive state
}

void Fx::reset() noexcept {
    meter_.reset();
    chDl1_.reset(); chDl2_.reset(); dlL_.reset(); dlR_.reset();
    dryL_.reset(); dryR_.reset();
    resetVerb();
    dcL_.reset(); dcR_.reset(); dlDamp_.reset(); dlDampR_.reset(); dlHpL_.reset(); dlHpR_.reset();
    dlSatL_.reset(); dlSatR_.reset();
    eqLoL_.reset(); eqLoR_.reset(); eqMidL_.reset(); eqMidR_.reset();
    eqMid2L_.reset(); eqMid2R_.reset(); eqHiL_.reset(); eqHiR_.reset();
    up1L_.reset(); up2L_.reset(); up3L_.reset(); dn3L_.reset(); dn2L_.reset(); dn1L_.reset();
    up1R_.reset(); up2R_.reset(); up3R_.reset(); dn3R_.reset(); dn2R_.reset(); dn1R_.reset();
    ott_.reset(); driveColorL_.reset(); driveColorR_.reset(); comp_.reset();
    headroomInput_.reset(); headroomEq_.reset(); headroomOtt_.reset(); headroomComp_.reset();
    headroomDrive_.reset(); headroomChorus_.reset(); headroomDelay_.reset(); headroomReverb_.reset();
    lab_.reset(); headroomLab_.reset();
    delayFeedbackGuard_.reset();
    lim_.reset();
    chPhase_ = 0;
    driveSilent_ = chorusGated_ = delayGated_ = verbGated_ = compGated_ = false;
    gate_.reset();
    // settle smoothers at their targets so no stale ramp survives a re-prepare
    driveWet_.snap(driveWet_.target); driveDry_.snap(driveDry_.target);
    chWet_.snap(chWet_.target); chDry_.snap(chDry_.target);
    dlTime_.snap(dlTime_.target); dlFb_.snap(dlFb_.target);
    dlWet_.snap(dlWet_.target); dlDry_.snap(dlDry_.target);
    verbWet_.snap(verbWet_.target); verbDry_.snap(verbDry_.target);
    dlSat_.snap(dlSat_.target); dlWow_.snap(dlWow_.target); dlFlutter_.snap(dlFlutter_.target);
    dlWidth_.snap(dlWidth_.target); dlMode_.snap(dlMode_.target);
    dlToneLog_.snap(dlToneLog_.target);
    dlToneCur_ = std::exp2(dlToneLog_.cur);
    dlDamp_.lowpass(dlToneCur_, 0.707, sr_); dlDampR_.lowpass(dlToneCur_, 0.707, sr_);
    tapeClock_ = 0; syncTapePhasors(); dlDriftL_ = dlDriftR_ = 0; delayInitialized_ = false;
    masterGain_.snap(masterGain_.target);
    // same for the chunk ramps: land on target and rebuild once on the next chunk
    eqLoDb_.snapToTarget(); eqMidDb_.snapToTarget(); eqMid2Db_.snapToTarget(); eqHiDb_.snapToTarget();
    eqLoF2_.snapToTarget(); eqMidF2_.snapToTarget(); eqMid2F2_.snapToTarget(); eqHiF2_.snapToTarget();
    eqLoQ2_.snapToTarget(); eqMidQ2_.snapToTarget(); eqMid2Q2_.snapToTarget(); eqHiQ2_.snapToTarget();
    driveAmt_.snapToTarget();
    chRateT_.snapToTarget(); chDepthT_.snapToTarget(); verbSize_.snapToTarget();
    eqBandDirty_.fill(true); forceCoefs_ = true;
    coefSamples_ = 0;
}

void Fx::setParams(const ParamArray& p, double tempoBpm) noexcept {
    // Host automation arrives once per block. Everything whose coefficients are
    // expensive to rebuild only gets a *target* here; advanceCoefs() steps it
    // and rebuilds per kCoefChunk samples inside process(). Call sites are
    // unchanged — setParams() is still safe to call once per block.

    // LAB stages.
    LabSettings lab;
    lab.crushOn = p[FXCRUSH_ON] > 0.5f; lab.crushBits = p[FXCRUSH_BITS]; lab.crushRate = p[FXCRUSH_RATE];
    lab.crushChaos = p[FXCRUSH_CHAOS]; lab.crushMix = p[FXCRUSH_MIX];
    lab.resoOn = p[FXRESO_ON] > 0.5f; lab.resoNote = p[FXRESO_NOTE]; lab.resoChord = (int)std::lround(p[FXRESO_CHORD]);
    lab.resoDecay = p[FXRESO_DECAY]; lab.resoMix = p[FXRESO_MIX];
    lab.shiftOn = p[FXSHIFT_ON] > 0.5f; lab.shiftHz = p[FXSHIFT_HZ]; lab.shiftFb = p[FXSHIFT_FB];
    lab.shiftSpread = p[FXSHIFT_SPREAD]; lab.shiftMix = p[FXSHIFT_MIX];
    lab.sprayOn = p[FXSPRAY_ON] > 0.5f; lab.sprayPitch = p[FXSPRAY_PITCH]; lab.sprayDensity = p[FXSPRAY_DENSITY];
    lab.sprayScatter = p[FXSPRAY_SCATTER]; lab.sprayMix = p[FXSPRAY_MIX];
    lab.glitchOn = p[FXGLITCH_ON] > 0.5f; lab.glitchDiv = (int)std::lround(p[FXGLITCH_DIV]);
    lab.glitchChance = p[FXGLITCH_CHANCE]; lab.glitchDrift = p[FXGLITCH_DRIFT]; lab.glitchMix = p[FXGLITCH_MIX];
    lab_.setParams(lab, std::isfinite(tempoBpm) && tempoBpm > 0.0 ? tempoBpm : std::max(1.0, (double)p[SEQ_BPM]));

    // Four-band parametric EQ: smooth all 12 continuous parameters (4 gains in dB,
    // 4 frequencies in log2-Hz, 4 Qs in log2-Q) and only mark a band dirty on
    // discrete type changes.
    const bool eqOn = p[FXEQ_ON] > 0.5f;
    eqLoOn_ = p[FXEQLON] > 0.5f; eqMidOn_ = p[FXEQMON] > 0.5f;
    eqMid2On_ = p[FXEQM2ON] > 0.5f; eqHiOn_ = p[FXEQHON] > 0.5f;
    eqLoDb_.setTarget(eqOn && eqLoOn_ ? std::clamp(p[FXEQ_LOW], -15.0f, 15.0f) : 0.0f);
    eqMidDb_.setTarget(eqOn && eqMidOn_ ? std::clamp(p[FXEQ_MID], -15.0f, 15.0f) : 0.0f);
    eqMid2Db_.setTarget(eqOn && eqMid2On_ ? std::clamp(p[FXEQMID2], -15.0f, 15.0f) : 0.0f);
    eqHiDb_.setTarget(eqOn && eqHiOn_ ? std::clamp(p[FXEQ_HIGH], -15.0f, 15.0f) : 0.0f);

    eqLoHz_ = std::clamp(p[FXEQLFREQ], 20.0f, 20000.0f);
    eqMidHz_ = std::clamp(p[FXEQ_MFREQ], 20.0f, 20000.0f);
    eqMid2Hz_ = std::clamp(p[FXEQM2FREQ], 20.0f, 20000.0f);
    eqHiHz_ = std::clamp(p[FXEQHFREQ], 20.0f, 20000.0f);
    eqLoF2_.setTarget(std::log2(eqLoHz_));
    eqMidF2_.setTarget(std::log2(eqMidHz_));
    eqMid2F2_.setTarget(std::log2(eqMid2Hz_));
    eqHiF2_.setTarget(std::log2(eqHiHz_));

    eqLoQ_ = std::clamp(p[FXEQLQ], 0.2f, 12.0f);
    eqMidQ_ = std::clamp(p[FXEQMQ], 0.2f, 12.0f);
    eqMid2Q_ = std::clamp(p[FXEQM2Q], 0.2f, 12.0f);
    eqHiQ_ = std::clamp(p[FXEQHQ], 0.2f, 12.0f);
    eqLoQ2_.setTarget(std::log2(eqLoQ_));
    eqMidQ2_.setTarget(std::log2(eqMidQ_));
    eqMid2Q2_.setTarget(std::log2(eqMid2Q_));
    eqHiQ2_.setTarget(std::log2(eqHiQ_));

    const int loType = std::clamp((int)p[FXEQLTYPE], 0, 2);
    const int midType = std::clamp((int)p[FXEQMTYPE], 0, 2);
    const int mid2Type = std::clamp((int)p[FXEQM2TYPE], 0, 2);
    const int hiType = std::clamp((int)p[FXEQHTYPE], 0, 2);
    if (loType != eqLoType_) { eqLoType_ = loType; eqBandDirty_[0] = true; }
    if (midType != eqMidType_) { eqMidType_ = midType; eqBandDirty_[1] = true; }
    if (mid2Type != eqMid2Type_) { eqMid2Type_ = mid2Type; eqBandDirty_[2] = true; }
    if (hiType != eqHiType_) { eqHiType_ = hiType; eqBandDirty_[3] = true; }

    // drive. The six modulatable controls (amount and the stage mixes) keep
    // their knob values here; applyMod() adds the route sums and sets the targets.
    modBase_ = {p[FXDRIVE_AMT], p[FXDRIVE_MIX], p[FXCHORUS_MIX], p[FXDELAY_FB], p[FXDELAY_MIX], p[FXREVERB_MIX]};
    modOn_ = {true, p[FXDRIVE_ON] > 0.5f, p[FXCHORUS_ON] > 0.5f, true, p[FXDELAY_ON] > 0.5f, p[FXREVERB_ON] > 0.5f};

    // chorus
    chRateT_.setTarget(p[FXCHORUS_RATE]);
    chDepthT_.setTarget(p[FXCHORUS_DEPTH]);
    chorusOff_ = p[FXCHORUS_ON] <= 0.5f;

    // Tape delay. Sync divisions are quarter-note cycles, matching the web.
    static constexpr double divs[] = {1.0, 1.5, 0.5, 0.75, 1.0 / 3.0, 0.25};
    int div = std::max(0, std::min(5, (int)p[FXDELAY_DIV]));
    tempoBpm_ = std::isfinite(tempoBpm) && tempoBpm > 0.0
        ? tempoBpm : std::max(1.0, (double)p[SEQ_BPM]);
    double bpm = tempoBpm_;
    dlTime_.target = (float)std::max(0.02, std::min(1.5,
        p[FXDELAY_SYNC] > 0.5f ? 60.0 / bpm * divs[div] : (double)p[FXDELAY_TIME]));
    if (!delayInitialized_) { dlTime_.snap(dlTime_.target); delayInitialized_ = true; }
    const float toneHz = std::clamp(p[FXDELAY_TONE] > 0 ? p[FXDELAY_TONE] : 4500.0f, 400.0f, 12000.0f);
    dlToneLog_.target = std::log2(toneHz);
    dlSat_.target = std::max(0.0f, std::min(1.0f, p[FXDELAY_SAT]));
    dlWow_.target = std::max(0.0f, std::min(1.0f, p[FXDELAY_WOW]));
    dlFlutter_.target = std::max(0.0f, std::min(1.0f, p[FXDELAY_FLUTTER]));
    dlWidth_.target = std::max(0.0f, std::min(1.0f, p[FXDELAY_WIDTH]));
    dlMode_.target = p[FXDELAY_MODE] > 0.5f ? 1.0f : 0.0f;
    delayOff_ = p[FXDELAY_ON] <= 0.5f;

    // reverb — SIZE maps to roomsize/decay (longer & brighter tail with size)
    verbSize_.setTarget(p[FXREVERB_SIZE]);
    // PLATE reads SIZE as the same decay time and adds DAMP. A live type change
    // resets the incoming network and crossfades smoothly over ~4 ms before
    // clearing the outgoing network, avoiding a click while keeping old tails gone.
    const int verbType = p[FXREVERB_TYPE] > 0.5f ? 1 : 0;
    if (verbType != verbType_) {
        verbType_ = verbType;
        if (!primed_ || verbGated_) {
            resetVerb();
        } else {
            if (verbType_ == 1) resetPlate(); else resetRoom();
            verbXfLeft_ = verbXfTotal_;
        }
    }
    if (std::abs(p[FXREVERB_DAMP] - verbDamp_) > 0.0f) { verbDamp_ = p[FXREVERB_DAMP]; plateDirty_ = true; }
    verbOff_ = p[FXREVERB_ON] <= 0.5f;
    applyMod();

    compOff_ = p[FXCOMP_ON] <= 0.5f;
    driveColorL_.setParams(p[FXDRIVE_TYPE], p[FXDRIVE_TONE]);
    driveColorR_.setParams(p[FXDRIVE_TYPE], p[FXDRIVE_TONE]);
    comp_.setParams(!compOff_, p[FXCOMP_THR], p[FXCOMP_ATT], p[FXCOMP_REL], p[FXCOMP_RATIO]);
    keyChannel_ = scKeyChannel((int)std::lround(p[FXCOMP_SC]));
    comp_.setKey(keyChannel_ >= 0, p[FXCOMP_SCHP]);
    ott_.setParams(p[FXOTT_ON] > 0.5f, p[FXOTT_DEPTH], p[FXOTT_TIME], p[FXOTT_UP], p[FXOTT_DOWN]);

    float vol = p[MASTER_VOLUME];
    masterGain_.target = vol * vol * 1.6f;

    // A patch load (the first setParams after prepare()) must land instantly —
    // only later changes are automation and get the 15 ms glide.
    if (!primed_) {
        primed_ = true;
        eqLoDb_.snapToTarget(); eqMidDb_.snapToTarget(); eqMid2Db_.snapToTarget(); eqHiDb_.snapToTarget();
        eqLoF2_.snapToTarget(); eqMidF2_.snapToTarget(); eqMid2F2_.snapToTarget(); eqHiF2_.snapToTarget();
        eqLoQ2_.snapToTarget(); eqMidQ2_.snapToTarget(); eqMid2Q2_.snapToTarget(); eqHiQ2_.snapToTarget();
        dlToneLog_.snap(dlToneLog_.target);
        dlToneCur_ = std::exp2(dlToneLog_.cur);
        dlDamp_.lowpass(dlToneCur_, 0.707, sr_); dlDampR_.lowpass(dlToneCur_, 0.707, sr_);
        driveAmt_.snapToTarget();
        chRateT_.snapToTarget(); chDepthT_.snapToTarget(); verbSize_.snapToTarget();
        forceCoefs_ = true;
    }
}

void Fx::setRampSteps(int steps) noexcept {
    for (ChunkRamp* r : { &eqLoDb_, &eqMidDb_, &eqMid2Db_, &eqHiDb_,
                          &eqLoF2_, &eqMidF2_, &eqMid2F2_, &eqHiF2_,
                          &eqLoQ2_, &eqMidQ2_, &eqMid2Q2_, &eqHiQ2_,
                          &driveAmt_, &chRateT_, &chDepthT_, &verbSize_ })
        r->setSteps(steps);
}

// Advance the chunk ramps and rebuild only the coefficient sets whose ramp
// actually moved. In the steady state (targets reached) every branch is false,
// so this costs a handful of comparisons per chunk and nothing else.
void Fx::advanceCoefs(bool force) noexcept {
    auto design = [&](Biquad& b, double f, double q, double gain, int type) noexcept {
        if (type == 0) b.lowShelf(f, gain, sr_, q);
        else if (type == 2) b.highShelf(f, gain, sr_, q);
        else b.peaking(f, q, gain, sr_);
    };

    auto stepBand = [](ChunkRamp& db, ChunkRamp& f2, ChunkRamp& q2, bool dirty) noexcept {
        bool changed = db.next();
        changed = f2.next() || changed;
        changed = q2.next() || changed;
        return changed || dirty;
    };

    if (stepBand(eqLoDb_, eqLoF2_, eqLoQ2_, eqBandDirty_[0]) || force) {
        const double f = eqLoF2_.left > 0 ? std::exp2((double)eqLoF2_.cur) : (double)eqLoHz_;
        const double q = eqLoQ2_.left > 0 ? std::exp2((double)eqLoQ2_.cur) : (double)eqLoQ_;
        design(eqLoL_, f, q, eqLoDb_.cur, eqLoType_);
        design(eqLoR_, f, q, eqLoDb_.cur, eqLoType_);
        eqBandDirty_[0] = false;
    }
    if (stepBand(eqMidDb_, eqMidF2_, eqMidQ2_, eqBandDirty_[1]) || force) {
        const double f = eqMidF2_.left > 0 ? std::exp2((double)eqMidF2_.cur) : (double)eqMidHz_;
        const double q = eqMidQ2_.left > 0 ? std::exp2((double)eqMidQ2_.cur) : (double)eqMidQ_;
        design(eqMidL_, f, q, eqMidDb_.cur, eqMidType_);
        design(eqMidR_, f, q, eqMidDb_.cur, eqMidType_);
        eqBandDirty_[1] = false;
    }
    if (stepBand(eqMid2Db_, eqMid2F2_, eqMid2Q2_, eqBandDirty_[2]) || force) {
        const double f = eqMid2F2_.left > 0 ? std::exp2((double)eqMid2F2_.cur) : (double)eqMid2Hz_;
        const double q = eqMid2Q2_.left > 0 ? std::exp2((double)eqMid2Q2_.cur) : (double)eqMid2Q_;
        design(eqMid2L_, f, q, eqMid2Db_.cur, eqMid2Type_);
        design(eqMid2R_, f, q, eqMid2Db_.cur, eqMid2Type_);
        eqBandDirty_[2] = false;
    }
    if (stepBand(eqHiDb_, eqHiF2_, eqHiQ2_, eqBandDirty_[3]) || force) {
        const double f = eqHiF2_.left > 0 ? std::exp2((double)eqHiF2_.cur) : (double)eqHiHz_;
        const double q = eqHiQ2_.left > 0 ? std::exp2((double)eqHiQ2_.cur) : (double)eqHiQ_;
        design(eqHiL_, f, q, eqHiDb_.cur, eqHiType_);
        design(eqHiR_, f, q, eqHiDb_.cur, eqHiType_);
        eqBandDirty_[3] = false;
    }

    if (driveAmt_.next() || force) {
        const double amt = std::clamp((double)driveAmt_.cur, 0.0, 1.0);
        drivePre_ = (float)(1.0 + amt * 2.0);
        driveK_ = (float)(1.0 + amt * 12.0);
        // Clean small-signal unity at amt == 0 (no +2.4 / +5.9 dB jump);
        // smoothly blends to tanh(driveK_) peak normalization as amt rises.
        const double peakDen = std::tanh((double)driveK_);
        const double blend = std::min(1.0, amt * 4.0);
        const double denom = 1.0 + blend * (peakDen - 1.0);
        driveNorm_ = (float)(1.0 / ((double)drivePre_ * denom));
        driveEngage_ = std::min(1.0, amt * 20.0);
    }

    bool cr = chRateT_.next(), cd = chDepthT_.next();
    if (force || cr || cd) { chRate_ = chRateT_.cur; chDepth_ = chDepthT_.cur; }

    if (verbSize_.next() || force || plateDirty_) {
        float size = verbSize_.cur;
        roomSize_ = 0.7f + size * 0.28f;
        // Sample-rate-invariant one-pole damping matching the 44.1 kHz Freeverb cutoff.
        const double damp441 = std::clamp(0.4 - (double)size * 0.2, 0.0, 0.99);
        const float damp = damp441 > 0.0 ? (float)std::pow(damp441, 44100.0 / sr_) : 0.0f;
        for (size_t i = 0; i < 8; i++) {
            combL_[i].feedback = combR_[i].feedback = roomSize_;
            combL_[i].damp1 = combR_[i].damp1 = damp;
            combL_[i].damp2 = combR_[i].damp2 = 1.0f - damp;
        }
        plate_.setParams(size, verbDamp_);
        plateDirty_ = false;
    }
}

// One channel through the 8x oversampled shaper: 2x -> 4x -> 8x half-band
// interpolate, ADAA1 waveshaper at 8x in double precision, mirrored decimators.
float Fx::driveChannel(HalfBandFir& u1, HalfBandFir& u2, HalfBandFir& u3,
                       HalfBandFir& d3, HalfBandFir& d2, HalfBandFir& d1,
                       double x, DriveColor& color) noexcept {
    const double eng = driveEngage_;
    const double invPre = 1.0 / (double)drivePre_;
    auto shape = [&](double v) noexcept {
        const double shaped = color.shapeAdaa(v, (double)driveK_, (double)driveNorm_);
        if (eng >= 1.0) return shaped;
        const double clean = v * invPre;
        return clean + eng * (shaped - clean);
    };
    auto stage3 = [&](double b) noexcept {
        double e0, e1;
        u3.interpolate(b, e0, e1);
        const double s0 = shape(e0);
        const double s1 = shape(e1);
        return d3.decimate(s0, s1);
    };
    double a0, a1;
    u1.interpolate(x, a0, a1);                       // 2x
    double b00, b01, b10, b11;
    u2.interpolate(a0, b00, b01);                    // 4x
    u2.interpolate(a1, b10, b11);
    const double d00 = stage3(b00);
    const double d01 = stage3(b01);
    const double c0 = d2.decimate(d00, d01);
    const double d10 = stage3(b10);
    const double d11 = stage3(b11);
    const double c1 = d2.decimate(d10, d11);
    return (float)d1.decimate(c0, c1);
}

void Fx::process(float* L, float* R, int n, const float* key) noexcept {
    // The ramp owns a sample-clocked duration established at prepare(). Keep
    // the coefficient clock across callbacks: a single 32-sample callback and
    // thirty-two 1-sample callbacks must consume the same trajectory.

    // Chain-level activity gate (see ActivityGate.h): the whole chain is skipped
    // and its state frozen while idle; the output is the (silent) input. Any
    // audible or non-finite input sample wakes it.
    const double delayHorizon = std::max(lab_.active() ? 4.0 : 0.0,
        delayGated_ ? 0.0 : (double)std::max(dlTime_.cur, dlTime_.target));
    const bool inLoud = ActivityGate::loud(L, R, n);
    double skipped;
    if (gate_.begin(inLoud, n, skipped)) return;
    if (skipped > 0) {
        // Free-running clocks keep their phase across the skipped span, so a
        // chain that wakes sounds as if it had run the whole time.
        if (!chorusGated_) chPhase_ = std::fmod(chPhase_ + chRate_ / sr_ * skipped, 1.0);
        if (!delayGated_) { tapeClock_ += skipped; syncTapePhasors(); }
        lab_.advanceClock(skipped);
    }
    float outPk = 0, tailPk = 0;

    // Gate only when OFF; mix==0 while ON must keep state accumulation alive —
    // every stage below has a tail or a feedback loop that has to keep running.
    // The drive is the exception: it has neither, so a zero wet gain makes its
    // whole 4x path dead weight whether the stage is OFF *or* just mixed to
    // zero. driveSilent covers both (mixGate returns 0 wet in each case), so it
    // subsumes the old OFF-only gate. Matches src/engine/worklet.js.
    bool driveSilent = driveWet_.target == 0.0f && std::abs(driveWet_.cur) < 1.0e-6f;
    bool chorusGate = chorusOff_ && chWet_.target == 0.0f && std::abs(chWet_.cur) < 1.0e-6f;
    bool delayGate = delayOff_ && dlWet_.target == 0.0f && std::abs(dlWet_.cur) < 1.0e-6f;
    bool verbGate = verbOff_ && verbWet_.target == 0.0f && std::abs(verbWet_.cur) < 1.0e-6f;

    if (driveSilent && !driveSilent_) {
        // Entering silence: land the mix exactly (wet 0 / dry 1 is the target in
        // both cases) and clear the FIR histories so the shaper restarts from a
        // known state. On leaving, it refills in kDriveLatency samples (0.56 ms)
        // under a wet gain still ramping up over 20 ms.
        driveWet_.snap(0); driveDry_.snap(1);
        driveColorL_.reset(); driveColorR_.reset();
        up1L_.reset(); up2L_.reset(); dn2L_.reset(); dn1L_.reset();
        up1R_.reset(); up2R_.reset(); dn2R_.reset(); dn1R_.reset();
    }
    if (chorusGate && !chorusGated_) {
        chWet_.snap(0); chDry_.snap(1);
        chDl1_.reset(); chDl2_.reset();
    }
    if (delayGate && !delayGated_) {
        dlWet_.snap(0); dlDry_.snap(1);
        dlL_.reset(); dlR_.reset(); dlDamp_.reset(); dlDampR_.reset(); dlHpL_.reset(); dlHpR_.reset();
        dlSatL_.reset(); dlSatR_.reset();
        delayFeedbackGuard_.reset(); tapeClock_ = 0; syncTapePhasors(); dlDriftL_ = dlDriftR_ = 0;
    }
    if (verbGate && !verbGated_) {
        verbWet_.snap(0); verbDry_.snap(1);
        resetVerb();
    }

    driveSilent_ = driveSilent;
    chorusGated_ = chorusGate;
    delayGated_ = delayGate;
    verbGated_ = verbGate;
    // WebCompressor owns its wet fade and state reset, so it must continue to
    // receive samples while being switched off.
    compGated_ = false;

    // Shared web headroom stage at the graph input. It also sanitizes a bad
    // host sample before recursive DSP sees it.
    headroomInput_.process(L, R, n);
    const bool labActive = lab_.active();

    // The sample loop runs in kCoefChunk-sample chunks; the ramped EQ / drive /
    // reverb coefficients are rebuilt once per chunk, so automation of those
    // follows a 15 ms glide instead of stepping once per host block.
    int off = 0;
    if (forceCoefs_ && n > 0) {
        advanceCoefs(true);
        forceCoefs_ = false;
        coefSamples_ = kCoefChunk;
    }
    while (off < n) {
        if (coefSamples_ <= 0) {
            advanceCoefs(false);
            coefSamples_ = kCoefChunk;
        }
        const int end = std::min(off + coefSamples_, n);

        for (int i = off; i < end; i++) {
            float l = L[i], r = R[i];

            // ---- four-band tone EQ (first FX; 0 dB coeffs = transparent) ----
            l = (float)eqHiL_.process(eqMid2L_.process(eqMidL_.process(eqLoL_.process(l))));
            r = (float)eqHiR_.process(eqMid2R_.process(eqMidR_.process(eqLoR_.process(r))));
            double gEq = headroomEq_.gainFor(l, r); l *= (float)gEq; r *= (float)gEq;

            // ---- OTT -> leveling compressor (automatic level matching) ----
            double ottL, ottR;
            meter_.level(FxTelemetry::ottIn, l, r);
            ott_.processSample(l, r, ottL, ottR);
            meter_.level(FxTelemetry::ottOut, ottL, ottR); l = (float)ottL; r = (float)ottR;
            double gOtt = headroomOtt_.gainFor(l, r); l *= (float)gOtt; r *= (float)gOtt;
            double compL, compR;
            meter_.level(FxTelemetry::compIn, l, r);
            const double k = key ? key[i] : 0.0;
            comp_.processSample(l, r, compL, compR, k, k);
            meter_.level(FxTelemetry::compOut, compL, compR); l = (float)compL; r = (float)compR;
            double gComp = headroomComp_.gainFor(l, r); l *= (float)gComp; r *= (float)gComp;

            // ---- drive (4x oversampled ADAA waveshaper) ----
            // The dry/bypass path always runs through a kDriveLatency delay so the
            // dry/wet mix stays time-aligned with the shaper's FIR group delay and
            // chain latency is constant whether drive is active or gated.
            dryL_.write(l); dryR_.write(r);
            float dlyL = dryL_.read((double)(kDriveLatency + 1));
            float dlyR = dryR_.read((double)(kDriveLatency + 1));
            if (!driveSilent_) {
                float wet = driveWet_.next(), dry = driveDry_.next();
                float dl = driveChannel(up1L_, up2L_, up3L_, dn3L_, dn2L_, dn1L_, (double)drivePre_ * l, driveColorL_);
                float dr = driveChannel(up1R_, up2R_, up3R_, dn3R_, dn2R_, dn1R_, (double)drivePre_ * r, driveColorR_);
                l = dry * dlyL + wet * (float)driveColorL_.processTone(dl);
                r = dry * dlyR + wet * (float)driveColorR_.processTone(dr);
            } else {
                l = dlyL; r = dlyR;
            }
            double gDrive = headroomDrive_.gainFor(l, r); l *= (float)gDrive; r *= (float)gDrive;

            // ---- LAB: crush -> reso -> shift -> spray -> glitch ----
            if (labActive) {
                lab_.processSample(l, r);
                double gLab = headroomLab_.gainFor(l, r); l *= (float)gLab; r *= (float)gLab;
            }

            // ---- chorus (two modulated taps, stereo) ----
            if (!chorusGated_) {
                chPhase_ += chRate_ / sr_;
                if (chPhase_ >= 1) chPhase_ -= 1;
                double lfo = std::sin(2 * PI * chPhase_);
                double depth = 0.0008 + chDepth_ * 0.0045;
                float mono = 0.5f * (l + r);
                chDl1_.write(mono);
                chDl2_.write(mono);
                double d1 = (0.012 + depth * lfo) * sr_;
                double d2 = (0.017 - depth * 0.8 * lfo) * sr_;
                float c1 = chDl1_.readHermite(d1);
                float c2 = chDl2_.readHermite(d2);
                float wet = chWet_.next(), dry = chDry_.next();
                l = dry * l + wet * c1;
                r = dry * r + wet * c2;
            }
            double gChorus = headroomChorus_.gainFor(l, r); l *= (float)gChorus; r *= (float)gChorus;

            // ---- stereo tape echo ----
            if (!delayGated_) {
                // Per-sample log2-Hz tone smoothing (only redesign biquad while moving).
                if (dlToneLog_.cur != dlToneLog_.target) {
                    dlToneLog_.next();
                    if (std::abs(dlToneLog_.target - dlToneLog_.cur) < 1.0e-6f)
                        dlToneLog_.cur = dlToneLog_.target;
                    dlToneCur_ = std::exp2(dlToneLog_.cur);
                    dlDamp_.lowpass(dlToneCur_, 0.707, sr_);
                    dlDampR_.lowpass(dlToneCur_, 0.707, sr_);
                }
                double dt = dlTime_.next();
                float fb = dlFb_.next();
                float wow = dlWow_.next() * 0.0025f, flutter = dlFlutter_.next() * 0.00022f;
                const double s0 = tapeOsc_[0].step(), s1 = tapeOsc_[1].step(), s2 = tapeOsc_[2].step();
                const double s3 = tapeOsc_[3].step(), s4 = tapeOsc_[4].step(), s5 = tapeOsc_[5].step();
                if ((++tapeRenormTick_ & 1023u) == 0u)
                    for (auto& osc : tapeOsc_) osc.renorm();
                dlDriftL_ = wow * (0.72 * s0 + 0.28 * s1) + flutter * s2;
                dlDriftR_ = wow * (0.72 * s3 + 0.28 * s4) + flutter * s5;
                tapeClock_ += 1.0;
                float dL = dlL_.readHermite(std::max(0.005, dt + dlDriftL_) * sr_);
                float dR = dlR_.readHermite(std::max(0.005, dt + dlDriftR_) * sr_);
                tailPk = std::max(tailPk, std::max(std::abs(dL), std::abs(dR)));
                float mono = 0.5f * (l + r);
                float mode = dlMode_.next(), sat = dlSat_.next(), kSat = 1.0f + sat * 4.0f;
                float recL = mono + mode * (l - mono) + fb * (dR + mode * (dL - dR));
                float recR = mode * r + fb * (dL + mode * (dR - dL));
                if (sat > 0.0f) {
                    const double satL = dlSatL_.process((double)kSat * (double)recL) / (double)kSat;
                    const double satR = dlSatR_.process((double)kSat * (double)recR) / (double)kSat;
                    recL += sat * ((float)satL - recL);
                    recR += sat * ((float)satR - recR);
                } else {
                    dlSatL_.process((double)recL);
                    dlSatR_.process((double)recR);
                }
                float fL = (float)dlDamp_.process(dlHpL_.process(recL));
                float fR = (float)dlDampR_.process(dlHpR_.process(recR));
                double gFb = delayFeedbackGuard_.gainFor(fL, fR);
                dlL_.write(fL * (float)gFb); dlR_.write(fR * (float)gFb);
                float wet = dlWet_.next(), dry = dlDry_.next();
                float mid = 0.5f * (dL + dR), side = 0.5f * (dL - dR) * dlWidth_.next();
                meter_.stereo(FxTelemetry::echoL, wet * (mid + side), wet * (mid - side));
                l = dry * l + wet * (mid + side);
                r = dry * r + wet * (mid - side);
            }
            double gDelay = headroomDelay_.gainFor(l, r); l *= (float)gDelay; r *= (float)gDelay;

            // ---- reverb: ROOM (Freeverb) or PLATE (click-free 4 ms type crossfade) ----
            if (!verbGated_) {
                auto runPlate = [&](float& pL, float& pR) noexcept {
                    plate_.process((l + r) * 0.5);
                    pL = (float)plate_.outL * kPlateGain;
                    pR = (float)plate_.outR * kPlateGain;
                };
                auto runRoom = [&](float& rL, float& rR) noexcept {
                    const float input = (l + r) * 0.015f; // fixed input gain (Freeverb convention)
                    float oL = 0, oR = 0;
                    for (size_t c = 0; c < 8; c++) { oL += combL_[c].process(input); oR += combR_[c].process(input); }
                    for (size_t a = 0; a < 4; a++) { oL = apL_[a].process(oL); oR = apR_[a].process(oR); }
                    rL = oL; rR = oR;
                };
                float outL = 0, outR = 0;
                if (verbXfLeft_ > 0) {
                    float pL = 0, pR = 0, rL = 0, rR = 0;
                    runPlate(pL, pR);
                    runRoom(rL, rR);
                    const double t = 1.0 - (double)verbXfLeft_ / (double)verbXfTotal_;
                    const float gNew = (float)std::sin(t * 0.5 * PI);
                    const float gOld = (float)std::cos(t * 0.5 * PI);
                    if (verbType_ == 1) {
                        outL = gNew * pL + gOld * rL;
                        outR = gNew * pR + gOld * rR;
                    } else {
                        outL = gNew * rL + gOld * pL;
                        outR = gNew * rR + gOld * pR;
                    }
                    if (--verbXfLeft_ == 0) {
                        if (verbType_ == 1) resetRoom(); else resetPlate();
                    }
                } else if (verbType_) {
                    runPlate(outL, outR);
                } else {
                    runRoom(outL, outR);
                }
                // Idle criterion sees the tank itself, so a tail hidden behind mix 0 is never frozen.
                tailPk = std::max(tailPk, std::max(std::abs(outL), std::abs(outR)));
                float wet = verbWet_.next(), dry = verbDry_.next();
                meter_.stereo(FxTelemetry::verbL, wet * outL, wet * outR);
                l = dry * l + wet * outL;
                r = dry * r + wet * outR;
            }
            meter_.finish(ott_, comp_, dlTime_.cur, dlDriftL_, dlDriftR_);
            double gVerb = headroomReverb_.gainFor(l, r); l *= (float)gVerb; r *= (float)gVerb;

            // ---- master gain ----
            float g = masterGain_.next();
            l *= g; r *= g;

            // ---- DC block ----
            l = (float)dcL_.process(l);
            r = (float)dcR_.process(r);

            // ---- lookahead safety limiter (makeup inside, -1 dBFS ceiling) ----
            lim_.process(l, r);

            L[i] = l; R[i] = r;
            outPk = std::max(outPk, std::max(std::abs(l), std::abs(r)));
        }
        coefSamples_ -= end - off;
        off = end;
    }

    gate_.end(inLoud, outPk, tailPk, n, delayHorizon, sr_);
}

} // namespace fable
