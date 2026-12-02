#pragma once

// Pure Zone 1 DSP header for the SQ-4 master bus (zero JUCE dependencies).
// Signal flow:
//   ParametricEq -> OttCompressor -> WebCompressor (keyed) -> masterGain
//      -> LegacyLimiter (WebAudio DynamicsCompressorNode port)
//      -> LookaheadLimiter (1.5 ms lookahead, dB-domain smoothing, user/safety ceiling)
//
// No premature zero-lookahead hard clipping occurs upstream of masterGain or
// outputLimiter: ceiling transitions are smoothed (15 ms upward ramp, immediate
// downward clamp) and enforced cleanly inside the final lookahead limiter.

#include "../../dsp/Fx.h"
#include "../../dsp/ParametricEq.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

namespace fable {

// masterFxParamInfo().size(): EQ 0-20, OTT 21-25, COMP 26-30, limiter 31-32,
// COMP side-chain 33 (SC_SOURCES) and 34 (KEY HP), appended.
constexpr int MASTER_FX_PARAMS = 35;

namespace seq {

inline double flushDenormal(double x) noexcept {
    return std::abs(x) < 1.0e-30 ? 0.0 : x;
}

inline float flushDenormal(float x) noexcept {
    return std::abs(x) < 1.0e-25f ? 0.0f : x;
}

class MasterBus {
public:
    static_assert(std::atomic<float>::is_always_lock_free,
                  "MasterBus limiter telemetry atomics must be lock-free");

    // Zone 1 gain smoother wrapping fable::Smooth (no juce::SmoothedValue).
    struct GainSmoother {
        Smooth smooth;

        void reset(double sampleRate, double rampSeconds) noexcept {
            smooth.setTime(rampSeconds > 0.0 ? rampSeconds : 0.015,
                           sampleRate > 0.0 ? sampleRate : 48000.0);
        }
        void setTargetValue(float target) noexcept {
            smooth.target = std::isfinite(target) ? target : 0.0f;
        }
        void setCurrentAndTargetValue(float value) noexcept {
            const float v = std::isfinite(value) ? value : 0.0f;
            smooth.snap(v);
        }
        float getNextValue() noexcept {
            smooth.cur = flushDenormal(smooth.next());
            return smooth.cur;
        }
    };

    // Legacy SQ-4 output compressor — retained for existing session loudness.
    // Port of WebAudio DynamicsCompressorNode: threshold -6 dB, knee 4 dB,
    // ratio 12, attack 2 ms, release 250 ms, spec-defined implicit makeup gain.
    struct LegacyLimiter {
        static constexpr double kThrDb = -6.0;
        static constexpr double kKnee = 4.0;
        static constexpr double kRatio = 12.0;

        double sr = 48000.0;
        double env = 0.0;
        double atk = 0.0;
        double rel = 0.0;
        double makeup = 1.0;

        static double curveDb(double xDb) noexcept {
            const double over = xDb - kThrDb;
            if (over <= 0.0) return 0.0;
            if (over < kKnee) return (1.0 / kRatio - 1.0) * over * over / (2.0 * kKnee);
            return (1.0 / kRatio - 1.0) * (over - kKnee * 0.5);
        }

        void prepare(double sampleRate) noexcept {
            sr = sampleRate > 0.0 ? sampleRate : 48000.0;
            atk = 1.0 - std::exp(-1.0 / (0.002 * sr));
            rel = 1.0 - std::exp(-1.0 / (0.25 * sr));
            env = 0.0;
            // WebAudio spec makeup: (1 / c(0 dBFS))^0.6.
            const double g0 = std::pow(10.0, curveDb(0.0) / 20.0);
            makeup = std::pow(1.0 / g0, 0.6);
        }

        void reset() noexcept { env = 0.0; }

        void process(float& l, float& r) noexcept {
            const double peak = std::max(std::abs((double)l), std::abs((double)r));
            const double coef = peak > env ? atk : rel;
            env = flushDenormal(env + (peak - env) * coef);
            const double xDb = 20.0 * std::log10(std::max(env, 1.0e-9));
            const double g = std::pow(10.0, curveDb(xDb) / 20.0) * makeup;
            l = flushDenormal((float)(l * g));
            r = flushDenormal((float)(r * g));
        }
    };

    // Configurable master FX chain (EQ -> OTT -> COMP) plus ceiling control and meters.
    struct MasterFx {
        ParametricEq eq;
        OttCompressor ott;
        WebCompressor comp;
        FxMeter meter;
        Smooth ceilingSmooth;
        bool limiterOn = true;
        float ceiling = (float)LookaheadLimiter::kCeiling;
        int keyChannel = -1; // COMP side-chain key-bus channel, -1 = off
        std::atomic<float> limiterInDb { -90.0f };
        std::atomic<float> limiterOutDb { -90.0f };
        std::atomic<float> limiterReductionDb { 0.0f };

        double targetCeiling() const noexcept {
            return limiterOn ? (double)ceiling : LookaheadLimiter::kCeiling;
        }

        void prepare(double sampleRate) {
            const double sr = sampleRate > 0.0 ? sampleRate : 48000.0;
            eq.prepare(sr);
            ott.prepare(sr);
            comp.prepare(sr);
            meter.prepare(sr);
            ceilingSmooth.setTime(0.015, sr);
            ceilingSmooth.snap((float)targetCeiling());
        }

        void reset() noexcept {
            eq.reset();
            ott.reset();
            comp.reset();
            meter.reset();
            ceilingSmooth.snap((float)targetCeiling());
            limiterInDb.store(-90.0f, std::memory_order_relaxed);
            limiterOutDb.store(-90.0f, std::memory_order_relaxed);
            limiterReductionDb.store(0.0f, std::memory_order_relaxed);
        }

        void setParams(const std::array<float, MASTER_FX_PARAMS>& p) noexcept {
            eq.setParams(p.data());
            ott.setParams(p[21] > 0.5f, p[22], p[23], p[24], p[25]);
            comp.setParams(p[26] > 0.5f, p[27], p[28], p[29], p[30]);
            keyChannel = scKeyChannel((int)std::lround(p[33]));
            comp.setKey(keyChannel >= 0, p[34]);
            limiterOn = p[31] > 0.5f;
            const float ceilDb = std::isfinite(p[32]) ? std::clamp(p[32], -24.0f, 0.0f) : -1.0f;
            ceiling = std::pow(10.0f, ceilDb / 20.0f);
            ceilingSmooth.target = (float)targetCeiling();
        }

        // Smooths upward ceiling changes over 15 ms to prevent zipper noise while
        // clamping downward transitions immediately so audio already in the
        // lookahead delay line never exceeds a newly lowered ceiling.
        double nextCeiling() noexcept {
            const float target = (float)targetCeiling();
            ceilingSmooth.target = target;
            if (ceilingSmooth.cur > target)
                ceilingSmooth.cur = target;
            const float c = ceilingSmooth.next();
            return (std::isfinite(c) && c > 1.0e-6f) ? (double)c : LookaheadLimiter::kCeiling;
        }

        // key: aligned mono key for these n samples, or null for silence.
        void process(float* l, float* r, int n, const float* key = nullptr) noexcept {
            if (n <= 0 || !l || !r) return;
            eq.process(l, r, n);
            for (int i = 0; i < n; ++i) {
                meter.level(FxTelemetry::ottIn, l[i], r[i]);
                double ottL = 0.0, ottR = 0.0;
                ott.processSample(l[i], r[i], ottL, ottR);
                meter.level(FxTelemetry::ottOut, ottL, ottR);

                double compL = 0.0, compR = 0.0;
                meter.level(FxTelemetry::compIn, ottL, ottR);
                const double k = key ? (double)key[i] : 0.0;
                comp.processSample(ottL, ottR, compL, compR, k, k);
                meter.level(FxTelemetry::compOut, compL, compR);

                l[i] = flushDenormal(std::isfinite(compL) ? (float)compL : 0.0f);
                r[i] = flushDenormal(std::isfinite(compR) ? (float)compR : 0.0f);
                meter.finish(ott, comp, 0.0);
            }
        }

        FxTelemetry telemetry() const noexcept { return meter.read(); }

        std::array<float, 3> limiterTelemetry() const noexcept {
            return {
                limiterInDb.load(std::memory_order_relaxed),
                limiterOutDb.load(std::memory_order_relaxed),
                limiterReductionDb.load(std::memory_order_relaxed)
            };
        }
    };

    void prepare(double sampleRate, float initialMasterGain = 0.75f) {
        const double sr = sampleRate > 0.0 ? sampleRate : 48000.0;
        fx.prepare(sr);
        limiter.prepare(sr);
        outputLimiter.prepare(sr, 1.0);
        masterGain.reset(sr, 0.015);
        masterGain.setCurrentAndTargetValue(initialMasterGain);
    }

    void reset() noexcept {
        fx.reset();
        limiter.reset();
        outputLimiter.reset();
    }

    int latencySamples() const noexcept { return outputLimiter.latencySamples(); }

    void process(float* l, float* r, int n, const float* key = nullptr) noexcept {
        if (n <= 0 || !l || !r) return;
        fx.process(l, r, n, key);
        float inputPeak = 0.0f, outputPeak = 0.0f;
        double minimumGain = 1.0;
        for (int i = 0; i < n; ++i) {
            const float gain = masterGain.getNextValue();
            l[i] *= gain;
            r[i] *= gain;
            limiter.process(l[i], r[i]);
            inputPeak = std::max(inputPeak, std::max(std::abs(l[i]), std::abs(r[i])));
            const double ceil = fx.nextCeiling();
            minimumGain = std::min(minimumGain, outputLimiter.process(l[i], r[i], ceil));
            l[i] = flushDenormal(std::isfinite(l[i]) ? l[i] : 0.0f);
            r[i] = flushDenormal(std::isfinite(r[i]) ? r[i] : 0.0f);
            outputPeak = std::max(outputPeak, std::max(std::abs(l[i]), std::abs(r[i])));
        }
        // The limiter meters describe the final lookahead safety stage, including
        // the legacy compressor's makeup. Configurable FX bypass retains safety.
        fx.limiterInDb.store(FxMeter::db(inputPeak), std::memory_order_relaxed);
        fx.limiterOutDb.store(FxMeter::db(outputPeak), std::memory_order_relaxed);
        fx.limiterReductionDb.store((float)(-20.0 * std::log10(std::max(minimumGain, 1.0e-9))),
                                    std::memory_order_relaxed);
    }

    MasterFx fx;
    LegacyLimiter limiter;
    LookaheadLimiter outputLimiter;
    GainSmoother masterGain;
};

} // namespace seq
} // namespace fable
