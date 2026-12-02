// Anti-Goodhart, RTSan, and Tail-Latency DSP Audit Harness (Zone 1, no JUCE).
//
// Enforces the quantitative invariants defined in docs/dsp-spec.md across:
//   - WT-1 (Engine + Fx)
//   - BL-1 (BassEngine + BassFx)
//   - DR-1 (DrumEngine + DrumFx)
//   - Shared primitives (DelayLine, ParametricEq, WebCompressor, OttCompressor,
//     LookaheadLimiter, PlateReverb, LabFx, DriveOs2, PeakGuard)
//
// CLI flags:
//   --bench    run extended tail-latency pass (4000 blocks per instrument/rate)
//
// Exits non-zero if any Anti-Goodhart gate fails.
#include "../source/dsp/DriveOs.h"
#include "../source/dsp/Engine.h"
#include "../source/dsp/Fx.h"
#include "../source/dsp/LabFx.h"
#include "../source/dsp/ParametricEq.h"
#include "../source/dsp/Params.h"
#include "../source/dsp/PlateReverb.h"
#include "../source/dsp/Presets.h"
#include "../source/dsp/Wavetables.h"
#include "../source/bass/dsp/BassEngine.h"
#include "../source/bass/dsp/BassFx.h"
#include "../source/bass/dsp/BassParams.h"
#include "../source/bass/dsp/BassPatches.h"
#include "../source/drum/dsp/DrumEngine.h"
#include "../source/drum/dsp/DrumFx.h"
#include "../source/drum/dsp/DrumKits.h"
#include "../source/drum/dsp/DrumParams.h"
#include "../source/drum/dsp/DrumTables.h"
#include "../source/drum/dsp/SampledTables.gen.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

#if defined(__clang__) && defined(FABLE_RTSAN)
#  if defined(__has_cpp_attribute)
#    if __has_cpp_attribute(clang::nonblocking)
#      define FABLE_NONBLOCKING [[clang::nonblocking]]
#    else
#      define FABLE_NONBLOCKING
#    endif
#  else
#    define FABLE_NONBLOCKING
#  endif
#else
#  define FABLE_NONBLOCKING
#endif

#if defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#    define FABLE_UNDER_SANITIZER 1
#  endif
#endif
#if !defined(FABLE_UNDER_SANITIZER)
#  if defined(__SANITIZE_ADDRESS__) || defined(FABLE_RTSAN)
#    define FABLE_UNDER_SANITIZER 1
#  else
#    define FABLE_UNDER_SANITIZER 0
#  endif
#endif

using namespace fable;

namespace {

constexpr double kPi = 3.14159265358979323846;

int g_fail = 0;

void check(bool cond, const std::string& name, const std::string& detail = "") {
    printf("  [%s] %s%s\n", cond ? "PASS" : "FAIL", name.c_str(),
           detail.empty() ? "" : ("  -> " + detail).c_str());
    if (!cond) g_fail++;
}

std::string fmt(const char* pattern, double a) {
    char buf[128];
    snprintf(buf, sizeof(buf), pattern, a);
    return buf;
}

std::string fmt2(const char* pattern, double a, double b) {
    char buf[160];
    snprintf(buf, sizeof(buf), pattern, a, b);
    return buf;
}

std::string fmt3(const char* pattern, double a, double b, double c) {
    char buf[192];
    snprintf(buf, sizeof(buf), pattern, a, b, c);
    return buf;
}

// ---- Non-blocking audio-path wrappers (verified under -fsanitize=realtime) ----
void rtRenderWt1(Engine& eng, Fx& fx, float* L, float* R, int n) FABLE_NONBLOCKING {
    eng.render(L, R, n);
    fx.process(L, R, n);
}

void rtRenderWt1Engine(Engine& eng, float* L, float* R, int n) FABLE_NONBLOCKING {
    eng.render(L, R, n);
}

void rtProcessWt1Fx(Fx& fx, float* L, float* R, int n) FABLE_NONBLOCKING {
    fx.process(L, R, n);
}

void rtRenderBl1(BassEngine& eng, BassFx& fx, float* L, float* R, int n) FABLE_NONBLOCKING {
    eng.render(L, R, n);
    fx.process(L, R, n);
}

void rtRenderBl1Engine(BassEngine& eng, float* L, float* R, int n) FABLE_NONBLOCKING {
    eng.render(L, R, n);
}

void rtProcessBl1Fx(BassFx& fx, float* L, float* R, int n) FABLE_NONBLOCKING {
    fx.process(L, R, n);
}

void rtRenderDr1(DrumEngine& eng, float* outs[DR_NBUSES][2], int n) FABLE_NONBLOCKING {
    eng.render(outs, n);
}

void rtProcessDr1Fx(DrumFx& fx, float* L, float* R, int n) FABLE_NONBLOCKING {
    fx.process(L, R, n);
}

void rtProcessDelay(DelayLine& dl, const float* in, float* out, int n, double d) FABLE_NONBLOCKING {
    for (int i = 0; i < n; ++i) {
        dl.write(in[i]);
        out[i] = dl.readHermite(d);
    }
}

void rtProcessEq(ParametricEq& eq, float* L, float* R, int n) FABLE_NONBLOCKING {
    eq.process(L, R, n);
}

void rtProcessComp(WebCompressor& comp, float* L, float* R, int n, const float* key) FABLE_NONBLOCKING {
    comp.process(L, R, n, key);
}

void rtProcessOtt(OttCompressor& ott, float* L, float* R, int n) FABLE_NONBLOCKING {
    ott.process(L, R, n);
}

void rtProcessLimiter(LookaheadLimiter& lim, float* L, float* R, int n) FABLE_NONBLOCKING {
    for (int i = 0; i < n; ++i) lim.process(L[i], R[i]);
}

void rtProcessPlate(PlateReverb& plate, const float* in, float* outL, float* outR, int n) FABLE_NONBLOCKING {
    for (int i = 0; i < n; ++i) {
        plate.process((double)in[i]);
        outL[i] = (float)plate.outL;
        outR[i] = (float)plate.outR;
    }
}

void rtProcessLab(LabFx& lab, float* L, float* R, int n) FABLE_NONBLOCKING {
    for (int i = 0; i < n; ++i) lab.processSample(L[i], R[i]);
}

// ---- Shared helpers ----
std::vector<TablePtr> makeWtTables() {
    return sharedFactoryTables();
}

std::vector<TablePtr> makeDrumTables() {
    std::vector<TablePtr> t;
    for (auto& g : generateDrumTables()) t.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
    for (auto& g : generateTables()) t.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
    for (auto& g : generateSampledDrumTables()) t.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
    return t;
}

bool allFinite(const float* x, int n) {
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(x[i])) return false;
    return true;
}

double rmsRange(const float* x, int start, int count) {
    if (count <= 0) return 0.0;
    double s = 0.0;
    for (int i = 0; i < count; ++i) {
        const double v = (double)x[start + i];
        s += v * v;
    }
    return std::sqrt(s / (double)count);
}

double peakAbs(const float* x, int n) {
    double p = 0.0;
    for (int i = 0; i < n; ++i) p = std::max(p, std::fabs((double)x[i]));
    return p;
}

double blackmanHarris(int i, int N) {
    const double t = 2.0 * kPi * (double)i / (double)(N - 1);
    return 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2.0 * t) - 0.01168 * std::cos(3.0 * t);
}

std::vector<double> powerSpectrumBH(const float* x, int N) {
    std::vector<double> re((size_t)N), im((size_t)N, 0.0);
    for (int i = 0; i < N; ++i) re[(size_t)i] = (double)x[i] * blackmanHarris(i, N);
    fable::fft(re.data(), im.data(), N, false);
    std::vector<double> p((size_t)(N / 2));
    for (int k = 0; k < N / 2; ++k)
        p[(size_t)k] = re[(size_t)k] * re[(size_t)k] + im[(size_t)k] * im[(size_t)k];
    return p;
}

// Overflow-safe antiderivative of tanh(x): F1(x) = |x| + log(0.5 * (1 + exp(-2*|x|)))
inline double adaa1TanhF1(double x) {
    const double ax = std::fabs(x);
    return ax + std::log(0.5 * (1.0 + std::exp(-2.0 * ax)));
}

inline double adaa1Tanh(double x, double xp) {
    const double d = x - xp;
    if (std::fabs(d) < 1e-6) return std::tanh(0.5 * (x + xp));
    return (adaa1TanhF1(x) - adaa1TanhF1(xp)) / d;
}

ParamArray cleanFxParams(float masterVol = 0.5f) {
    auto p = defaultParams();
    p[FXEQ_ON] = 0.0f;
    p[FXOTT_ON] = 0.0f;
    p[FXCOMP_ON] = 0.0f;
    p[FXDRIVE_ON] = 0.0f;
    p[FXDRIVE_MIX] = 0.0f;
    p[FXCHORUS_ON] = 0.0f;
    p[FXDELAY_ON] = 0.0f;
    p[FXREVERB_ON] = 0.0f;
    p[FXCRUSH_ON] = 0.0f;
    p[FXRESO_ON] = 0.0f;
    p[FXSHIFT_ON] = 0.0f;
    p[FXSPRAY_ON] = 0.0f;
    p[FXGLITCH_ON] = 0.0f;
    p[MASTER_VOLUME] = masterVol;
    return p;
}

// 4-stage cascaded one-pole high-pass filter for click/slew analysis.
std::vector<double> highpass4(const std::vector<float>& x, double sr, double cutoffHz) {
    const double c = std::exp(-2.0 * kPi * cutoffHz / sr);
    std::vector<double> y(x.size());
    for (size_t i = 0; i < x.size(); ++i) y[i] = (double)x[i];
    for (int stage = 0; stage < 4; ++stage) {
        double px = 0.0, py = 0.0;
        for (double& v : y) {
            const double o = c * (py + v - px);
            px = v; py = o; v = o;
        }
    }
    return y;
}

// ============================================================================
// GATE 1: Single-Tone Aliasing (13,347 Hz & 15,000 Hz) + Two-Tone IMD
// ============================================================================
void runGate1AliasingAndImd() {
    printf("\n== Gate 1: Single-Tone Aliasing (13,347 / 15,000 Hz) & Two-Tone IMD (18.5 + 19.5 kHz) ==\n");
    constexpr double kSr = 48000.0;
    constexpr int kSettle = 4096;
    constexpr int kN = 16384;
    constexpr int kTotal = kSettle + kN;
    const double binHz = kSr / (double)kN;
    const double ampMinus1 = std::pow(10.0, -1.0 / 20.0); // -1 dBFS

    auto singleToneAliasDb = [&](const float* sig, double f0) {
        const auto p = powerSpectrumBH(sig, kN);
        std::vector<uint8_t> masked((size_t)(kN / 2), 0);
        for (int h = 1; h * f0 < kSr * 0.5; ++h) {
            const int c = (int)std::lround(h * f0 / binHz);
            for (int k = std::max(0, c - 12); k <= c + 12 && k < kN / 2; ++k) masked[(size_t)k] = 1;
        }
        const int c0 = (int)std::lround(f0 / binHz);
        double fundE = 0.0;
        for (int k = std::max(1, c0 - 12); k <= c0 + 12 && k < kN / 2; ++k) fundE += p[(size_t)k];
        double aliasE = 0.0;
        const int kMin = (int)std::ceil(20.0 / binHz);
        const int kMax = std::min(kN / 2 - 1, (int)std::floor(17500.0 / binHz));
        for (int k = kMin; k <= kMax; ++k)
            if (!masked[(size_t)k]) aliasE += p[(size_t)k];
        return 10.0 * std::log10(std::max(aliasE, 1e-30) / std::max(fundE, 1e-30));
    };

    // 1a. DriveOs2 (2x elliptic IIR + overflow-safe ADAA1 tanh) — mild in-voice drive=1.5
    const double freqs[2] = {13347.0, 15000.0};
    for (double f0 : freqs) {
        DriveOs2 os;
        os.reset();
        const double drive = 1.5;
        const double invTanh = 1.0 / std::tanh(drive);
        std::vector<float> y((size_t)kTotal, 0.0f);
        auto sat = [&](double a, double xp) {
            return adaa1Tanh(a * drive, xp * drive) * invTanh;
        };
        for (int i = 0; i < kTotal; ++i) {
            const double x = ampMinus1 * std::sin(2.0 * kPi * f0 * (double)i / kSr);
            y[(size_t)i] = (float)os.run(x, true, true, 1.0, 1.0, sat);
        }
        const double aDb = singleToneAliasDb(y.data() + kSettle, f0);
        check(aDb <= -60.0,
              "DriveOs2 single-tone alias @ " + fmt("%.0f Hz", f0),
              fmt("%.2f dB (limit <= -60.0 dB)", aDb));
    }

    // 1b. WT-1 Fx 8x Drive (79+33+17 tap Kaiser beta=8.5 + ADAA1) across SOFT, TAPE, HARD
    struct DriveModeSpec { const char* label; float type; double singleLimitDb; double imdLimitDb; };
    const DriveModeSpec modes[3] = {
        {"SOFT", 0.0f, -70.0, -60.0},
        {"TAPE", 1.0f, -65.0, -58.0},
        {"HARD", 2.0f, -55.0, -50.0},
    };
    for (const auto& m : modes) {
        for (double f0 : freqs) {
            Fx fx;
            fx.prepare(kSr);
            auto p = cleanFxParams(0.45f);
            p[FXDRIVE_ON] = 1.0f;
            p[FXDRIVE_AMT] = 0.40f;
            p[FXDRIVE_MIX] = 1.0f;
            p[FXDRIVE_TYPE] = m.type;
            p[FXDRIVE_TONE] = 0.0f;
            fx.setParams(p);
            fx.reset();

            std::vector<float> L((size_t)kTotal), R((size_t)kTotal);
            for (int i = 0; i < kTotal; ++i) {
                const float s = (float)(ampMinus1 * std::sin(2.0 * kPi * f0 * (double)i / kSr));
                L[(size_t)i] = R[(size_t)i] = s;
            }
            for (int pos = 0; pos < kTotal; pos += 128) {
                const int run = std::min(128, kTotal - pos);
                rtProcessWt1Fx(fx, L.data() + pos, R.data() + pos, run);
            }
            const double aDb = singleToneAliasDb(L.data() + kSettle, f0);
            check(aDb <= m.singleLimitDb,
                  std::string("Fx 8x Drive ") + m.label + " single-tone alias @ " + fmt("%.0f Hz", f0),
                  fmt2("%.2f dB (limit <= %.1f dB)", aDb, m.singleLimitDb));
        }
    }

    // 1c. Two-Tone IMD (18.433 kHz + 19.517 kHz @ -6 dBFS each — incommensurate
    // with fs=48 kHz so legitimate baseband IMD bins |p*f1 - q*f2| < fs/2 are
    // strictly disjoint from folded high-order alias bins).
    constexpr double f1 = 18433.0, f2 = 19517.0;
    const double ampMinus6 = std::pow(10.0, -6.0 / 20.0);

    auto measureTwoTone = [&](const float* sig, double& imdDb, double& foldedDb) {
        const auto p = powerSpectrumBH(sig, kN);
        std::vector<uint8_t> binKind((size_t)(kN / 2), 0); // 1 = carrier, 2 = baseband IMD
        auto markFreq = [&](double hz, uint8_t kind) {
            if (hz <= 0.0 || hz >= kSr * 0.5) return;
            const int c = (int)std::lround(hz / binHz);
            for (int k = std::max(0, c - 12); k <= c + 12 && k < kN / 2; ++k)
                if (binKind[(size_t)k] == 0) binKind[(size_t)k] = kind;
        };
        markFreq(f1, 1);
        markFreq(f2, 1);
        // Legitimate non-aliased baseband IMD products (difference tones |p*f1 - q*f2| < fN)
        for (int m = 1; m <= 16; ++m) {
            markFreq((double)m * (f2 - f1), 2);
            markFreq(f1 - (double)m * (f2 - f1), 2);
            markFreq(f2 + (double)m * (f2 - f1), 2);
        }
        double carrierE = 0.0, imdE = 0.0, foldE = 0.0;
        const int kMin = (int)std::ceil(20.0 / binHz);
        const int kMax = std::min(kN / 2 - 1, (int)std::floor(17500.0 / binHz));
        for (int k = 1; k < kN / 2; ++k) {
            if (binKind[(size_t)k] == 1) carrierE += p[(size_t)k];
            else if (binKind[(size_t)k] == 2) imdE += p[(size_t)k];
            else if (k >= kMin && k <= kMax) foldE += p[(size_t)k];
        }
        imdDb = 10.0 * std::log10(std::max(imdE, 1e-30) / std::max(carrierE, 1e-30));
        foldedDb = 10.0 * std::log10(std::max(foldE, 1e-30) / std::max(carrierE, 1e-30));
    };

    // DriveOs2 two-tone (mild in-voice drive=1.5)
    {
        DriveOs2 os;
        os.reset();
        const double drive = 1.5, invTanh = 1.0 / std::tanh(drive);
        auto sat = [&](double a, double xp) { return adaa1Tanh(a * drive, xp * drive) * invTanh; };
        std::vector<float> y((size_t)kTotal, 0.0f);
        for (int i = 0; i < kTotal; ++i) {
            const double t = (double)i / kSr;
            const double x = ampMinus6 * (std::sin(2.0 * kPi * f1 * t) + std::sin(2.0 * kPi * f2 * t));
            y[(size_t)i] = (float)os.run(x, true, true, 1.0, 1.0, sat);
        }
        double imdDb = 0.0, foldDb = 0.0;
        measureTwoTone(y.data() + kSettle, imdDb, foldDb);
        check(foldDb <= -50.0,
              "DriveOs2 two-tone IMD (18.433 + 19.517 kHz)",
              fmt2("foldedAlias=%.2f dB (limit <= -50.0 dB), basebandIMD=%.2f dB", foldDb, imdDb));
    }

    // Fx 8x Drive two-tone
    for (const auto& m : modes) {
        Fx fx;
        fx.prepare(kSr);
        auto p = cleanFxParams(0.45f);
        p[FXDRIVE_ON] = 1.0f;
        p[FXDRIVE_AMT] = 0.40f;
        p[FXDRIVE_MIX] = 1.0f;
        p[FXDRIVE_TYPE] = m.type;
        p[FXDRIVE_TONE] = 0.0f;
        fx.setParams(p);
        fx.reset();

        std::vector<float> L((size_t)kTotal), R((size_t)kTotal);
        for (int i = 0; i < kTotal; ++i) {
            const double t = (double)i / kSr;
            const float s = (float)(ampMinus6 * (std::sin(2.0 * kPi * f1 * t) + std::sin(2.0 * kPi * f2 * t)));
            L[(size_t)i] = R[(size_t)i] = s;
        }
        for (int pos = 0; pos < kTotal; pos += 128) {
            const int run = std::min(128, kTotal - pos);
            rtProcessWt1Fx(fx, L.data() + pos, R.data() + pos, run);
        }
        double imdDb = 0.0, foldDb = 0.0;
        measureTwoTone(L.data() + kSettle, imdDb, foldDb);
        check(foldDb <= m.imdLimitDb,
              std::string("Fx 8x Drive ") + m.label + " two-tone IMD (18.433 + 19.517 kHz)",
              fmt3("foldedAlias=%.2f dB (limit <= %.1f dB), basebandIMD=%.2f dB", foldDb, m.imdLimitDb, imdDb));
    }
}

// ============================================================================
// GATE 2: Dynamic Transfer-Curve Sweep (-60 dBFS to +18 dBFS, 3 dB steps)
// ============================================================================
void runGate2TransferCurve() {
    printf("\n== Gate 2: Dynamic Transfer-Curve Sweep (-60 to +18 dBFS, 3 dB steps, 1 kHz) ==\n");
    constexpr double kSr = 48000.0;
    constexpr double kFreq = 1000.0;
    constexpr int kSettle = 16800; // 350 ms
    constexpr int kMeas = 4800;    // 100 ms (exact 100 cycles of 1 kHz)
    constexpr int kTotal = kSettle + kMeas;

    // 2a. WebCompressor (self-keyed so autoGain is off, testing exact soft-knee ratio curve)
    {
        const float thrDb = -18.0f;
        const float ratio = 4.0f;
        double maxBelowErr = 0.0;
        double maxAboveErr = 0.0;
        double prevOutDb = -200.0;
        bool monotonic = true;
        bool allFin = true;

        for (int inDb = -60; inDb <= 18; inDb += 3) {
            WebCompressor comp(kSr);
            comp.setParams(true, thrDb, 0.002f, 0.10f, ratio);
            comp.setKey(true, 10.0f);

            const double amp = std::pow(10.0, (double)inDb / 20.0);
            std::vector<float> L((size_t)kTotal), R((size_t)kTotal), key((size_t)kTotal);
            for (int i = 0; i < kTotal; ++i) {
                const float s = (float)(amp * std::sin(2.0 * kPi * kFreq * (double)i / kSr));
                L[(size_t)i] = R[(size_t)i] = key[(size_t)i] = s;
            }
            for (int pos = 0; pos < kTotal; pos += 128) {
                const int run = std::min(128, kTotal - pos);
                rtProcessComp(comp, L.data() + pos, R.data() + pos, run, key.data() + pos);
            }
            allFin &= allFinite(L.data(), kTotal);
            const double outRms = rmsRange(L.data(), kSettle, kMeas);
            const double outDb = 20.0 * std::log10(std::max(outRms * std::sqrt(2.0), 1e-12));
            if (outDb <= prevOutDb - 1e-3) monotonic = false;
            prevOutDb = outDb;

            if (inDb <= -21) {
                maxBelowErr = std::max(maxBelowErr, std::fabs(outDb - (double)inDb));
            } else if (inDb >= -6) {
                const double over = (double)inDb - (double)thrDb;
                const double slope = 1.0 / (double)ratio - 1.0;
                const double expectedGr = slope * (over - 4.5);
                const double expectedOut = (double)inDb + expectedGr;
                maxAboveErr = std::max(maxAboveErr, std::fabs(outDb - expectedOut));
            }
        }
        check(allFin && monotonic && maxBelowErr <= 0.25 && maxAboveErr <= 0.75,
              "WebCompressor transfer curve (-60..+18 dBFS, 4:1 @ -18 dB)",
              fmt2("belowThrMaxErr=%.3f dB (<=0.25), aboveKneeMaxErr=%.3f dB (<=0.75)", maxBelowErr, maxAboveErr));
    }

    // 2b. Clean/Neutral Fx chain: +18 dBFS internal float headroom without premature clipping
    {
        double refGainDb = 0.0;
        double maxLinErr = 0.0;
        double gainAtPlus18 = 0.0;
        bool allFin = true;

        // First measure reference gain at -30 dBFS (MASTER_VOLUME = 0.18 keeps +18 dBFS below -1 dBFS limiter)
        auto runCleanLevel = [&](int inDb) {
            Fx fx;
            fx.prepare(kSr);
            auto p = cleanFxParams(0.18f);
            fx.setParams(p);
            fx.reset();
            const double amp = std::pow(10.0, (double)inDb / 20.0);
            std::vector<float> L((size_t)kTotal), R((size_t)kTotal);
            for (int i = 0; i < kTotal; ++i) {
                const float s = (float)(amp * std::sin(2.0 * kPi * kFreq * (double)i / kSr));
                L[(size_t)i] = R[(size_t)i] = s;
            }
            for (int pos = 0; pos < kTotal; pos += 128) {
                const int run = std::min(128, kTotal - pos);
                rtProcessWt1Fx(fx, L.data() + pos, R.data() + pos, run);
            }
            allFin &= allFinite(L.data(), kTotal);
            const double outRms = rmsRange(L.data(), kSettle, kMeas);
            const double outDb = 20.0 * std::log10(std::max(outRms * std::sqrt(2.0), 1e-12));
            return outDb - (double)inDb;
        };

        refGainDb = runCleanLevel(-30);
        for (int inDb = -60; inDb <= 18; inDb += 3) {
            const double gDb = runCleanLevel(inDb);
            maxLinErr = std::max(maxLinErr, std::fabs(gDb - refGainDb));
            if (inDb == 18) gainAtPlus18 = gDb - refGainDb;
        }
        check(allFin && maxLinErr <= 0.25,
              "Clean Fx internal float headroom (-60..+18 dBFS linearity)",
              fmt2("maxDev=%.3f dB (<=0.25), dev@+18dBFS=%.3f dB", maxLinErr, gainAtPlus18));
    }

    // 2c. Final output safety ceiling (-1 dBFS = 0.89125) on LookaheadLimiter & Fx
    {
        Fx fx;
        fx.prepare(kSr);
        auto p = cleanFxParams(0.70f);
        fx.setParams(p);
        fx.reset();
        const double amp = std::pow(10.0, 18.0 / 20.0);
        std::vector<float> L((size_t)kTotal), R((size_t)kTotal);
        for (int i = 0; i < kTotal; ++i) {
            const float s = (float)(amp * std::sin(2.0 * kPi * kFreq * (double)i / kSr));
            L[(size_t)i] = R[(size_t)i] = s;
        }
        for (int pos = 0; pos < kTotal; pos += 128) {
            const int run = std::min(128, kTotal - pos);
            rtProcessWt1Fx(fx, L.data() + pos, R.data() + pos, run);
        }
        const double pk = peakAbs(L.data() + 1024, kTotal - 1024);
        check(allFinite(L.data(), kTotal) && pk <= LookaheadLimiter::kCeiling + 1e-3 && pk > 0.5,
              "Fx output LookaheadLimiter ceiling (+18 dBFS input)",
              fmt2("peak=%.5f (ceiling=%.5f)", pk, LookaheadLimiter::kCeiling));
    }
}

// ============================================================================
// GATE 3: Slew-Rate & Modulation Click Detector
// ============================================================================
void runGate3SlewAndClicks() {
    printf("\n== Gate 3: Slew-Rate & Modulation Click Detector (440 Hz sine, HPF > 2 kHz) ==\n");
    constexpr double kSr = 48000.0;
    constexpr double kFreq = 440.0;
    constexpr int kBlk = 64;
    constexpr int kSettle = 4800; // 100 ms

    auto measureHpD2 = [&](const std::vector<float>& sig, int skipStart) {
        auto hp = highpass4(sig, kSr, 2000.0);
        double maxD2 = 0.0;
        for (size_t i = (size_t)std::max(2, skipStart); i < hp.size(); ++i) {
            const double d2 = std::fabs(hp[i] - 2.0 * hp[i - 1] + hp[i - 2]);
            maxD2 = std::max(maxD2, d2);
        }
        return maxD2;
    };

    // 3a. Continuous FX parameter sweeps (EQ freq/gain/Q, drive, delay, mix)
    {
        constexpr int kSweep = 19200; // 400 ms
        constexpr int kTotal = kSettle + kSweep;
        Fx fx;
        fx.prepare(kSr);
        auto p = cleanFxParams(0.5f);
        p[FXEQ_ON] = 1.0f; p[FXEQMON] = 1.0f; p[FXEQ_MFREQ] = 200.0f; p[FXEQ_MID] = -6.0f; p[FXEQMQ] = 0.7f;
        p[FXDRIVE_ON] = 1.0f; p[FXDRIVE_AMT] = 0.0f; p[FXDRIVE_MIX] = 0.0f;
        p[FXDELAY_ON] = 1.0f; p[FXDELAY_TIME] = 0.08f; p[FXDELAY_FB] = 0.25f; p[FXDELAY_MIX] = 0.0f;
        p[FXCHORUS_ON] = 1.0f; p[FXCHORUS_MIX] = 0.0f;
        p[FXREVERB_ON] = 1.0f; p[FXREVERB_MIX] = 0.0f;
        fx.setParams(p);
        fx.reset();

        std::vector<float> L((size_t)kTotal), R((size_t)kTotal);
        for (int i = 0; i < kTotal; ++i) {
            const float s = (float)(0.35 * std::sin(2.0 * kPi * kFreq * (double)i / kSr));
            L[(size_t)i] = R[(size_t)i] = s;
        }
        for (int pos = 0; pos < kTotal; pos += kBlk) {
            const int run = std::min(kBlk, kTotal - pos);
            if (pos >= kSettle) {
                const float u = std::min(1.0f, (float)(pos - kSettle) / (float)kSweep);
                p[FXEQ_MFREQ] = 200.0f * std::pow(20.0f, u); // 200 -> 4000 Hz
                p[FXEQ_MID] = -6.0f + 12.0f * u;
                p[FXEQMQ] = 0.7f + 3.3f * u;
                p[FXDRIVE_AMT] = 0.45f * u;
                p[FXDRIVE_MIX] = 0.50f * u;
                p[FXDELAY_TIME] = 0.08f + 0.17f * u;
                p[FXDELAY_MIX] = 0.40f * u;
                p[FXCHORUS_MIX] = 0.45f * u;
                p[FXREVERB_MIX] = 0.40f * u;
                fx.setParams(p);
            }
            rtProcessWt1Fx(fx, L.data() + pos, R.data() + pos, run);
        }
        const double maxD2 = measureHpD2(L, kSettle + 256);
        check(allFinite(L.data(), kTotal) && maxD2 <= 0.025,
              "Fx continuous param sweeps (EQ/drive/delay/chorus/reverb)",
              fmt("maxHpD2=%.5f (limit <= 0.02500)", maxD2));
    }

    // 3b. WT-1 Engine continuous filter cutoff sweep via paramTargets()
    {
        constexpr int kSweep = 19200;
        constexpr int kTotal = kSettle + kSweep;
        Engine eng;
        eng.prepare(kSr);
        eng.setTables(makeWtTables());
        auto p = defaultParams();
        p[paramIndex(OSCA_BASE, OSC_ON)] = 1.0f;
        p[paramIndex(OSCA_BASE, OSC_TABLE)] = 0.0f;
        p[paramIndex(OSCA_BASE, OSC_POS)] = 0.0f; // sine-like frame
        p[paramIndex(OSCA_BASE, OSC_UNISON)] = 1.0f;
        p[paramIndex(OSCB_BASE, OSC_ON)] = 0.0f;
        p[SUB_ON] = 0.0f;
        p[NOISE_ON] = 0.0f;
        p[paramIndex(FILTER1_BASE, FLT_ON)] = 1.0f;
        p[paramIndex(FILTER1_BASE, FLT_TYPE)] = 0.0f; // LP12
        p[paramIndex(FILTER1_BASE, FLT_CUTOFF)] = 250.0f;
        p[paramIndex(FILTER1_BASE, FLT_RES)] = 0.35f;
        p[paramIndex(FILTER1_BASE, FLT_ENV)] = 0.0f;
        p[ENV1_BASE] = 0.005f; p[ENV1_BASE + 2] = 1.0f; // sustain = 1
        eng.setParams(p);
        eng.noteOn(69, 0.8); // A4 = 440 Hz

        std::vector<float> L((size_t)kTotal, 0.0f), R((size_t)kTotal, 0.0f);
        for (int pos = 0; pos < kTotal; pos += kBlk) {
            const int run = std::min(kBlk, kTotal - pos);
            if (pos >= kSettle) {
                const float u = std::min(1.0f, (float)(pos - kSettle) / (float)kSweep);
                eng.paramTargets()[paramIndex(FILTER1_BASE, FLT_CUTOFF)] = 250.0f * std::pow(32.0f, u);
            }
            rtRenderWt1Engine(eng, L.data() + pos, R.data() + pos, run);
        }
        const double maxD2 = measureHpD2(L, kSettle + 256);
        check(allFinite(L.data(), kTotal) && maxD2 <= 0.025,
              "WT-1 Engine continuous filter cutoff sweep (250 -> 8000 Hz)",
              fmt("maxHpD2=%.5f (limit <= 0.02500)", maxD2));
    }

    // 3c. Discrete FX bypass & reverb-type toggles on live 440 Hz sine
    struct ToggleCase { const char* name; int pid; float v0; float v1; bool enableVerb; };
    const ToggleCase cases[] = {
        {"FXEQ_ON bypass toggle", FXEQ_ON, 0.0f, 1.0f, false},
        {"FXCOMP_ON bypass toggle", FXCOMP_ON, 0.0f, 1.0f, false},
        {"FXOTT_ON bypass toggle", FXOTT_ON, 0.0f, 1.0f, false},
        {"FXDRIVE_ON bypass toggle", FXDRIVE_ON, 0.0f, 1.0f, false},
        {"FXCHORUS_ON bypass toggle", FXCHORUS_ON, 0.0f, 1.0f, false},
        {"FXDELAY_ON bypass toggle", FXDELAY_ON, 0.0f, 1.0f, false},
        {"FXREVERB_ON bypass toggle", FXREVERB_ON, 0.0f, 1.0f, false},
        {"FXREVERB_TYPE (ROOM<->PLATE) toggle", FXREVERB_TYPE, 0.0f, 1.0f, true},
    };
    for (const auto& tc : cases) {
        constexpr int kSeg = 7200; // 150 ms per state
        constexpr int kTotal = kSettle + 3 * kSeg;
        Fx fx;
        fx.prepare(kSr);
        auto p = cleanFxParams(0.45f);
        p[FXEQ_LOW] = 3.0f; p[FXEQ_HIGH] = -3.0f;
        p[FXDRIVE_AMT] = 0.35f; p[FXDRIVE_MIX] = 0.5f;
        p[FXCHORUS_MIX] = 0.5f;
        p[FXDELAY_TIME] = 0.12f; p[FXDELAY_FB] = 0.35f; p[FXDELAY_MIX] = 0.4f;
        p[FXREVERB_SIZE] = 0.6f; p[FXREVERB_MIX] = 0.35f;
        if (tc.enableVerb) p[FXREVERB_ON] = 1.0f;
        p[tc.pid] = tc.v0;
        fx.setParams(p);
        fx.reset();

        std::vector<float> L((size_t)kTotal), R((size_t)kTotal);
        for (int i = 0; i < kTotal; ++i) {
            const float s = (float)(0.35 * std::sin(2.0 * kPi * kFreq * (double)i / kSr));
            L[(size_t)i] = R[(size_t)i] = s;
        }
        for (int pos = 0; pos < kTotal; pos += kBlk) {
            const int run = std::min(kBlk, kTotal - pos);
            if (pos >= kSettle && pos < kSettle + kSeg) p[tc.pid] = tc.v1;
            else if (pos >= kSettle + kSeg && pos < kSettle + 2 * kSeg) p[tc.pid] = tc.v0;
            else if (pos >= kSettle + 2 * kSeg) p[tc.pid] = tc.v1;
            fx.setParams(p);
            rtProcessWt1Fx(fx, L.data() + pos, R.data() + pos, run);
        }
        const double maxD2 = measureHpD2(L, kSettle);
        check(allFinite(L.data(), kTotal) && maxD2 <= 0.05,
              std::string("Fx discrete ") + tc.name,
              fmt("maxHpD2=%.5f (limit <= 0.05000)", maxD2));
    }
}

// ============================================================================
// GATE 4: Randomized Prime Block-Size Invariance
// ============================================================================
void runGate4BlockSizeInvariance() {
    printf("\n== Gate 4: Randomized Prime Block-Size Invariance (4096 vs {1,3,7,13,37,113,257,512}) ==\n");
    constexpr double kSr = 48000.0;
    constexpr int kN = 8192;
    constexpr int kPrimes[8] = {1, 3, 7, 13, 37, 113, 257, 512};

    // Deterministic broadband stimulus (multi-sine + xorshift noise)
    std::vector<float> stimL((size_t)kN), stimR((size_t)kN);
    Rng rng;
    for (int i = 0; i < kN; ++i) {
        const double t = (double)i / kSr;
        const double s = 0.25 * std::sin(2.0 * kPi * 173.0 * t)
                       + 0.15 * std::sin(2.0 * kPi * 1129.0 * t)
                       + 0.10 * (rng.next() * 2.0 - 1.0);
        stimL[(size_t)i] = (float)s;
        stimR[(size_t)i] = (float)(s * 0.85 + 0.08 * std::sin(2.0 * kPi * 613.0 * t));
    }

    auto makePrimeChunks = [&]() {
        std::vector<int> chunks;
        uint32_t s = 0x13579bdfu;
        int rem = kN;
        while (rem > 0) {
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            const int blk = std::min(rem, kPrimes[s & 7u]);
            chunks.push_back(blk);
            rem -= blk;
        }
        return chunks;
    };
    const auto primeChunks = makePrimeChunks();
    const std::vector<int> refChunks = {4096, 4096};

    auto maxDiff = [](const std::vector<float>& a, const std::vector<float>& b) {
        double m = 0.0;
        for (size_t i = 0; i < a.size(); ++i)
            m = std::max(m, std::fabs((double)a[i] - (double)b[i]));
        return m;
    };

    // 4a. DelayLine
    {
        auto run = [&](const std::vector<int>& chunks) {
            DelayLine dl;
            dl.prepare(2048);
            std::vector<float> out((size_t)kN, 0.0f);
            int pos = 0;
            for (int c : chunks) {
                rtProcessDelay(dl, stimL.data() + pos, out.data() + pos, c, 137.35);
                pos += c;
            }
            return out;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-6, "DelayLine prime block invariance", fmt("maxErr=%.3e (limit <= 1e-6)", d));
    }

    // 4b. ParametricEq
    {
        float eqP[21] = {
            1.0f,  4.0f, -3.5f, 900.0f, 3.0f,
            120.0f, 2400.0f, 6500.0f, 2.5f,
            0.707f, 0.0f, 1.0f,
            1.4f,   1.0f, 1.0f,
            1.8f,   1.0f, 1.0f,
            0.707f, 2.0f, 1.0f
        };
        auto run = [&](const std::vector<int>& chunks) {
            ParametricEq eq;
            eq.prepare(kSr);
            eq.setParams(eqP);
            auto L = stimL, R = stimR;
            int pos = 0;
            for (int c : chunks) {
                rtProcessEq(eq, L.data() + pos, R.data() + pos, c);
                pos += c;
            }
            return L;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-6, "ParametricEq prime block invariance", fmt("maxErr=%.3e (limit <= 1e-6)", d));
    }

    // 4c. WebCompressor
    {
        auto run = [&](const std::vector<int>& chunks) {
            WebCompressor comp(kSr);
            comp.setParams(true, -16.0f, 0.003f, 0.2f, 4.0f);
            auto L = stimL, R = stimR;
            int pos = 0;
            for (int c : chunks) {
                rtProcessComp(comp, L.data() + pos, R.data() + pos, c, nullptr);
                pos += c;
            }
            return L;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-6, "WebCompressor prime block invariance", fmt("maxErr=%.3e (limit <= 1e-6)", d));
    }

    // 4d. OttCompressor
    {
        auto run = [&](const std::vector<int>& chunks) {
            OttCompressor ott(kSr);
            ott.setParams(true, 0.55f, 1.0f, 1.0f, 1.0f);
            auto L = stimL, R = stimR;
            int pos = 0;
            for (int c : chunks) {
                rtProcessOtt(ott, L.data() + pos, R.data() + pos, c);
                pos += c;
            }
            return L;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-6, "OttCompressor prime block invariance", fmt("maxErr=%.3e (limit <= 1e-6)", d));
    }

    // 4e. LookaheadLimiter
    {
        auto run = [&](const std::vector<int>& chunks) {
            LookaheadLimiter lim;
            lim.prepare(kSr, 1.6);
            auto L = stimL, R = stimR;
            int pos = 0;
            for (int c : chunks) {
                rtProcessLimiter(lim, L.data() + pos, R.data() + pos, c);
                pos += c;
            }
            return L;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-6, "LookaheadLimiter prime block invariance", fmt("maxErr=%.3e (limit <= 1e-6)", d));
    }

    // 4f. PlateReverb
    {
        auto run = [&](const std::vector<int>& chunks) {
            PlateReverb plate;
            plate.prepare(kSr);
            plate.setParams(0.75, 0.45);
            std::vector<float> outL((size_t)kN), outR((size_t)kN);
            int pos = 0;
            for (int c : chunks) {
                rtProcessPlate(plate, stimL.data() + pos, outL.data() + pos, outR.data() + pos, c);
                pos += c;
            }
            return outL;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-6, "PlateReverb prime block invariance", fmt("maxErr=%.3e (limit <= 1e-6)", d));
    }

    // 4g. LabFx (CRUSH + RESO + SHIFT)
    {
        auto run = [&](const std::vector<int>& chunks) {
            LabFx lab;
            lab.prepare(kSr);
            LabSettings s;
            s.crushOn = true; s.crushBits = 8.0f; s.crushRate = 8000.0f; s.crushMix = 0.4f;
            s.resoOn = true; s.resoNote = 48.0f; s.resoDecay = 0.6f; s.resoMix = 0.35f;
            s.shiftOn = true; s.shiftHz = 45.0f; s.shiftFb = 0.3f; s.shiftMix = 0.35f;
            lab.setParams(s, 120.0);
            auto L = stimL, R = stimR;
            int pos = 0;
            for (int c : chunks) {
                rtProcessLab(lab, L.data() + pos, R.data() + pos, c);
                pos += c;
            }
            return L;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-6, "LabFx prime block invariance", fmt("maxErr=%.3e (limit <= 1e-6)", d));
    }

    // 4h. WT-1 Fx full chain (EQ + OTT + Comp + Drive + Chorus + Delay + Plate Reverb)
    {
        auto run = [&](const std::vector<int>& chunks) {
            Fx fx;
            fx.prepare(kSr);
            auto p = cleanFxParams(0.65f);
            p[FXEQ_ON] = 1.0f; p[FXEQ_LOW] = 2.0f; p[FXEQ_HIGH] = -2.0f;
            p[FXOTT_ON] = 1.0f; p[FXOTT_DEPTH] = 0.3f;
            p[FXCOMP_ON] = 1.0f; p[FXCOMP_THR] = -14.0f;
            p[FXDRIVE_ON] = 1.0f; p[FXDRIVE_AMT] = 0.3f; p[FXDRIVE_MIX] = 0.5f;
            p[FXCHORUS_ON] = 1.0f; p[FXCHORUS_MIX] = 0.3f;
            p[FXDELAY_ON] = 1.0f; p[FXDELAY_TIME] = 0.15f; p[FXDELAY_FB] = 0.4f; p[FXDELAY_MIX] = 0.35f;
            p[FXREVERB_ON] = 1.0f; p[FXREVERB_TYPE] = 1.0f; p[FXREVERB_SIZE] = 0.6f; p[FXREVERB_MIX] = 0.3f;
            fx.setParams(p);
            fx.reset();
            auto L = stimL, R = stimR;
            int pos = 0;
            for (int c : chunks) {
                rtProcessWt1Fx(fx, L.data() + pos, R.data() + pos, c);
                pos += c;
            }
            return L;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-5, "WT-1 Fx full chain prime block invariance", fmt("maxErr=%.3e (limit <= 1e-5)", d));
    }

    // 4i. WT-1 Engine (steady stationary sustain patch with deterministic PRNG)
    {
        auto tables = makeWtTables();
        auto p = defaultParams();
        p[paramIndex(OSCA_BASE, OSC_ON)] = 1.0f;
        p[paramIndex(OSCA_BASE, OSC_UNISON)] = 1.0f;
        p[paramIndex(OSCB_BASE, OSC_ON)] = 0.0f;
        p[SUB_ON] = 0.0f; p[NOISE_ON] = 0.0f;
        p[paramIndex(FILTER1_BASE, FLT_ON)] = 1.0f;
        p[paramIndex(FILTER1_BASE, FLT_CUTOFF)] = 1800.0f;
        p[paramIndex(FILTER1_BASE, FLT_ENV)] = 0.0f;
        p[ENV1_BASE] = 0.0001f; p[ENV1_BASE + 1] = 0.001f; p[ENV1_BASE + 2] = 1.0f;
        auto run = [&](const std::vector<int>& chunks) {
            Engine eng;
            eng.prepare(kSr);
            eng.setTables(tables);
            eng.setParams(p);
            eng.noteOn(48, 0.9);
            std::vector<float> L((size_t)kN, 0.0f), R((size_t)kN, 0.0f);
            // Settle attack identically before split so chunk-rate env differences don't mask audio invariance
            std::vector<float> wL(512), wR(512);
            rtRenderWt1Engine(eng, wL.data(), wR.data(), 512);
            int pos = 0;
            for (int c : chunks) {
                rtRenderWt1Engine(eng, L.data() + pos, R.data() + pos, c);
                pos += c;
            }
            return L;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-5, "WT-1 Engine prime block invariance", fmt("maxErr=%.3e (limit <= 1e-5)", d));
    }

    // 4j. BL-1 BassEngine (steady stationary sustain patch)
    {
        auto tables = makeWtTables();
        auto p = defaultBassParams();
        p[BL_OSC_UNISON] = 1.0f; p[BL_OSC_DETUNE] = 0.0f;
        p[BL_FLT_CUT] = 1600.0f; p[BL_FLT_ENV] = 0.0f; p[BL_LFO_DEPTH] = 0.0f;
        p[BL_AENV_ATT] = 0.001f; p[BL_AENV_DEC] = 0.001f; p[BL_AENV_SUS] = 1.0f;
        auto run = [&](const std::vector<int>& chunks) {
            BassEngine eng;
            eng.prepare(kSr);
            eng.setTables(tables);
            eng.setParams(p);
            eng.snapParams();
            eng.keyOn(0, BL_PLAIN_VEL, false);
            std::vector<float> wL(512), wR(512);
            rtRenderBl1Engine(eng, wL.data(), wR.data(), 512);
            std::vector<float> L((size_t)kN, 0.0f), R((size_t)kN, 0.0f);
            int pos = 0;
            for (int c : chunks) {
                rtRenderBl1Engine(eng, L.data() + pos, R.data() + pos, c);
                pos += c;
            }
            return L;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-5, "BL-1 BassEngine prime block invariance", fmt("maxErr=%.3e (limit <= 1e-5)", d));
    }

    // 4k. DR-1 DrumEngine (stationary sustained pad)
    {
        auto tables = makeDrumTables();
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_PENV_AMT)] = 0.0f;
        p[(size_t)dpid(0, DP_MOD1_AMT)] = 0.0f;
        p[(size_t)dpid(0, DP_MOD2_AMT)] = 0.0f;
        p[(size_t)dpid(0, DP_MOD3_AMT)] = 0.0f;
        p[(size_t)dpid(0, DP_MOD4_AMT)] = 0.0f;
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.0005f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 0.5f;
        p[(size_t)dpid(0, DP_NOISE_LEVEL)] = 0.0f;
        auto run = [&](const std::vector<int>& chunks) {
            DrumEngine eng;
            eng.prepare(kSr);
            eng.enablePadFx(true);
            eng.setTables(tables);
            eng.setParams(p);
            eng.trigger(0, 0.9f);
            std::vector<std::vector<float>> bufs((size_t)(DR_NBUSES * 2), std::vector<float>((size_t)kN, 0.0f));
            float* outs[DR_NBUSES][2];
            for (int b = 0; b < DR_NBUSES; ++b)
                for (int ch = 0; ch < 2; ++ch)
                    outs[b][ch] = bufs[(size_t)(b * 2 + ch)].data();
            rtRenderDr1(eng, outs, 512); // settle attack
            std::vector<float> outL((size_t)kN, 0.0f);
            int pos = 0;
            for (int c : chunks) {
                for (int b = 0; b < DR_NBUSES; ++b)
                    for (int ch = 0; ch < 2; ++ch)
                        outs[b][ch] = bufs[(size_t)(b * 2 + ch)].data();
                rtRenderDr1(eng, outs, c);
                std::copy(bufs[0].data(), bufs[0].data() + c, outL.data() + pos);
                pos += c;
            }
            return outL;
        };
        const double d = maxDiff(run(refChunks), run(primeChunks));
        check(d <= 1e-5, "DR-1 DrumEngine prime block invariance", fmt("maxErr=%.3e (limit <= 1e-5)", d));
    }
}

// ============================================================================
// GATE 5: Multi-SR + Impulse/10s Tail + NaN/Inf Containment + Denormal Ratio
// ============================================================================
void runGate5MultiSrChaosAndDenormals() {
    printf("\n== Gate 5: Multi-SR (44.1..192 kHz), Impulse/NaN Chaos & Denormal CPU Ratio ==\n");
    const double rates[5] = {44100.0, 48000.0, 88200.0, 96000.0, 192000.0};
    auto wtTables = makeWtTables();
    auto drTables = makeDrumTables();
    const auto& wtBank = factoryPresets();
    const auto& blBank = bassFactoryPatches();
    const auto& drKits = factoryKits();

    // 5a. Multi-sample-rate finite + PDC + n==0 safety across all 3 engines
    for (double sr : rates) {
        const int n = std::max(256, (int)(0.15 * sr));
        const int expLimLa = std::max(8, (int)std::lround(0.0015 * sr));

        // WT-1
        Engine wt; Fx wtFx;
        wt.prepare(sr); wtFx.prepare(sr);
        wt.setTables(wtTables);
        auto wp = applyPreset(wtBank[0]);
        wp[FXREVERB_ON] = 1.0f; wp[FXREVERB_TYPE] = 1.0f; wp[FXDELAY_ON] = 1.0f;
        wt.setParams(wp); wtFx.setParams(wp); wtFx.reset();
        wt.noteOn(60, 0.9);
        std::vector<float> L((size_t)n), R((size_t)n);
        rtRenderWt1(wt, wtFx, L.data(), R.data(), 0); // zero-length block check
        for (int pos = 0; pos < n; pos += 128)
            rtRenderWt1(wt, wtFx, L.data() + pos, R.data() + pos, std::min(128, n - pos));
        const bool wtOk = allFinite(L.data(), n) && allFinite(R.data(), n)
                       && rmsRange(L.data(), 0, n) > 1e-4
                       && wtFx.latencySamples() == kDriveLatency + expLimLa;

        // BL-1
        BassEngine bl; BassFx blFx;
        bl.prepare(sr); blFx.prepare(sr);
        bl.setTables(wtTables);
        auto bp = applyBassPatch(blBank[0]);
        bl.setParams(bp); bl.snapParams();
        blFx.setParams(bp); blFx.snapRamps();
        bl.keyOn(0, BL_ACCENT_VEL, true);
        rtRenderBl1(bl, blFx, L.data(), R.data(), 0);
        for (int pos = 0; pos < n; pos += 128)
            rtRenderBl1(bl, blFx, L.data() + pos, R.data() + pos, std::min(128, n - pos));
        const bool blOk = allFinite(L.data(), n) && allFinite(R.data(), n)
                       && rmsRange(L.data(), 0, n) > 1e-4
                       && blFx.latencySamples() == kDriveLatency + expLimLa;

        // DR-1
        DrumEngine dr;
        dr.prepare(sr);
        dr.enablePadFx(true);
        dr.setTables(drTables);
        dr.setParams(applyKit(drKits[0]));
        dr.trigger(0, 1.0f);
        std::vector<std::vector<float>> bufs((size_t)(DR_NBUSES * 2), std::vector<float>(128, 0.0f));
        float* outs[DR_NBUSES][2];
        for (int b = 0; b < DR_NBUSES; ++b)
            for (int c = 0; c < 2; ++c)
                outs[b][c] = bufs[(size_t)(b * 2 + c)].data();
        rtRenderDr1(dr, outs, 0);
        bool drFin = true;
        double drSumSq = 0.0;
        for (int pos = 0; pos < n; pos += 128) {
            const int run = std::min(128, n - pos);
            rtRenderDr1(dr, outs, run);
            for (int b = 0; b < DR_NBUSES; ++b) {
                drFin &= allFinite(outs[b][0], run) && allFinite(outs[b][1], run);
                for (int i = 0; i < run; ++i) drSumSq += (double)outs[b][0][i] * outs[b][0][i];
            }
        }
        const bool drOk = drFin && std::sqrt(drSumSq / (double)n) > 1e-4
                       && dr.latencySamples() == 2 * kDriveLatency + expLimLa;

        check(wtOk && blOk && drOk,
              "Multi-SR render + PDC + zero-block @ " + fmt("%.0f Hz", sr),
              fmt3("WT1_lat=%.0f, BL1_lat=%.0f, DR1_lat=%.0f",
                   (double)wtFx.latencySamples(), (double)blFx.latencySamples(), (double)dr.latencySamples()));
    }

    // 5b. 0 dBFS Dirac impulse + 10 s silence tail (48 kHz)
    {
        constexpr double kSr = 48000.0;
        constexpr int kTail = 480000; // 10 s
        Fx fx;
        fx.prepare(kSr);
        auto p = cleanFxParams(0.65f);
        p[FXEQ_ON] = 1.0f; p[FXEQ_MID] = 6.0f; p[FXEQMQ] = 8.0f;
        p[FXOTT_ON] = 1.0f; p[FXOTT_DEPTH] = 0.4f;
        p[FXCOMP_ON] = 1.0f;
        p[FXDRIVE_ON] = 1.0f; p[FXDRIVE_AMT] = 0.35f; p[FXDRIVE_MIX] = 0.5f;
        p[FXCHORUS_ON] = 1.0f; p[FXCHORUS_MIX] = 0.35f;
        p[FXDELAY_ON] = 1.0f; p[FXDELAY_TIME] = 0.25f; p[FXDELAY_FB] = 0.65f; p[FXDELAY_MIX] = 0.5f;
        p[FXREVERB_ON] = 1.0f; p[FXREVERB_TYPE] = 1.0f; p[FXREVERB_SIZE] = 0.8f; p[FXREVERB_MIX] = 0.5f;
        fx.setParams(p);
        fx.reset();

        std::vector<float> L(128, 0.0f), R(128, 0.0f);
        bool fin = true;
        double endSumSq = 0.0;
        int endCnt = 0;
        for (int pos = 0; pos < kTail; pos += 128) {
            const int run = std::min(128, kTail - pos);
            std::fill(L.begin(), L.begin() + run, 0.0f);
            std::fill(R.begin(), R.begin() + run, 0.0f);
            if (pos == 0) { L[0] = 1.0f; R[0] = 1.0f; }
            rtProcessWt1Fx(fx, L.data(), R.data(), run);
            fin &= allFinite(L.data(), run) && allFinite(R.data(), run);
            if (pos >= kTail - 24000) {
                for (int i = 0; i < run; ++i) { endSumSq += (double)L[(size_t)i] * L[(size_t)i]; endCnt++; }
            }
        }
        const double endRms = std::sqrt(endSumSq / std::max(1, endCnt));
        check(fin && endRms < 0.05,
              "0 dBFS Dirac impulse + 10 s silence tail (full WT-1 Fx + Plate)",
              fmt("endRms=%.3e", endRms) + (fin ? " (finite=true)" : " (NON-FINITE)"));
    }

    // 5c. NaN / +Inf / -Inf input containment & clean recovery
    {
        constexpr double kSr = 48000.0;
        auto checkContainment = [&](const char* label, auto&& procFn) {
            std::vector<float> L(256, 0.0f), R(256, 0.0f);
            L[10] = std::numeric_limits<float>::quiet_NaN();
            R[11] = std::numeric_limits<float>::infinity();
            L[12] = -std::numeric_limits<float>::infinity();
            procFn(L.data(), R.data(), 256);
            bool ok = allFinite(L.data(), 256) && allFinite(R.data(), 256);

            // Feed clean 440 Hz sine and confirm clean finite recovery
            std::vector<float> recL(1024), recR(1024);
            for (int i = 0; i < 1024; ++i) {
                const float s = (float)(0.25 * std::sin(2.0 * kPi * 440.0 * (double)i / kSr));
                recL[(size_t)i] = recR[(size_t)i] = s;
            }
            for (int pos = 0; pos < 1024; pos += 128)
                procFn(recL.data() + pos, recR.data() + pos, 128);
            ok &= allFinite(recL.data(), 1024) && allFinite(recR.data(), 1024);
            const double recRms = rmsRange(recL.data(), 256, 768);
            ok &= (recRms > 1e-3);
            check(ok, std::string("NaN/Inf input containment (") + label + ")",
                  fmt("recoveredRms=%.4f", recRms));
        };

        Fx wtFx; wtFx.prepare(kSr);
        auto wp = cleanFxParams(0.6f); wp[FXDELAY_ON] = 1.0f; wp[FXREVERB_ON] = 1.0f;
        wtFx.setParams(wp); wtFx.reset();
        checkContainment("WT-1 Fx", [&](float* L, float* R, int n) { rtProcessWt1Fx(wtFx, L, R, n); });

        BassFx blFx; blFx.prepare(kSr);
        auto bp = applyBassPatch(blBank[0]);
        blFx.setParams(bp); blFx.snapRamps();
        checkContainment("BL-1 BassFx", [&](float* L, float* R, int n) { rtProcessBl1Fx(blFx, L, R, n); });

        DrumFx drFx; drFx.prepare(kSr);
        auto dp = defaultDrumParams();
        drFx.setParams(dp, 0);
        checkContainment("DR-1 DrumFx", [&](float* L, float* R, int n) { rtProcessDr1Fx(drFx, L, R, n); });
    }

    // 5d. Denormal CPU ratio: active vs long silence tail on recursive stages (PlateReverb + ParametricEq)
    {
        constexpr double kSr = 48000.0;
        constexpr int kBlk = 128;
        constexpr int kActiveBlks = 1500;
        constexpr int kDecayBlks = 3500; // ~9.3 s silence tail driving recursive states deep toward 0

        PlateReverb plate;
        plate.prepare(kSr);
        plate.setParams(0.65, 0.5);

        ParametricEq eq;
        eq.prepare(kSr);
        float eqP[21] = {
            1.0f,  3.0f, -3.0f, 1000.0f, 3.0f,
            100.0f, 2500.0f, 6000.0f, 2.0f,
            0.707f, 0.0f, 1.0f,
            4.0f,   1.0f, 1.0f,
            4.0f,   1.0f, 1.0f,
            0.707f, 2.0f, 1.0f
        };
        eq.setParams(eqP);

        std::vector<float> activeIn(kBlk), zeroIn(kBlk, 0.0f), outL(kBlk), outR(kBlk);
        for (int i = 0; i < kBlk; ++i)
            activeIn[(size_t)i] = (float)(0.25 * std::sin(2.0 * kPi * 330.0 * (double)i / kSr));

        // Warmup
        for (int b = 0; b < 64; ++b) {
            rtProcessPlate(plate, activeIn.data(), outL.data(), outR.data(), kBlk);
            rtProcessEq(eq, outL.data(), outR.data(), kBlk);
        }

        volatile float sink = 0.0f;
        auto t0 = std::chrono::steady_clock::now();
        for (int b = 0; b < kActiveBlks; ++b) {
            rtProcessPlate(plate, activeIn.data(), outL.data(), outR.data(), kBlk);
            rtProcessEq(eq, outL.data(), outR.data(), kBlk);
            sink += outL[0];
        }
        auto t1 = std::chrono::steady_clock::now();

        // Feed zeros for kDecayBlks and time the second half (deep decay / potential subnormal zone)
        for (int b = 0; b < kDecayBlks / 2; ++b) {
            rtProcessPlate(plate, zeroIn.data(), outL.data(), outR.data(), kBlk);
            rtProcessEq(eq, outL.data(), outR.data(), kBlk);
        }
        auto t2 = std::chrono::steady_clock::now();
        for (int b = 0; b < kActiveBlks; ++b) {
            rtProcessPlate(plate, zeroIn.data(), outL.data(), outR.data(), kBlk);
            rtProcessEq(eq, outL.data(), outR.data(), kBlk);
            sink += outL[0];
        }
        auto t3 = std::chrono::steady_clock::now();
        (void)sink;

        const double activeUs = std::chrono::duration<double, std::micro>(t1 - t0).count() / kActiveBlks;
        const double silenceUs = std::chrono::duration<double, std::micro>(t3 - t2).count() / kActiveBlks;
        const double ratio = silenceUs / std::max(activeUs, 1e-6);
#if FABLE_UNDER_SANITIZER
        printf("  [INFO] Denormal silence/active CPU ratio (sanitizer build) -> active=%.2f us, silence=%.2f us, ratio=%.3fx\n",
               activeUs, silenceUs, ratio);
#else
        const double limit = std::getenv("CI") != nullptr ? 2.5 : 1.25;
        check(ratio < limit,
              "Denormal silence-tail vs active CPU ratio (PlateReverb + ParametricEq)",
              fmt3("active=%.2f us, silence=%.2f us, ratio=%.3fx (limit < 1.25x local / 2.50x CI)", activeUs, silenceUs, ratio));
#endif
    }
}

// ============================================================================
// GATE 6: Tail-Latency Benchmark (B = 64 @ 48 kHz & 96 kHz)
// ============================================================================
struct LatencyStats {
    double medianUs = 0.0;
    double p99Us = 0.0;
    double p999Us = 0.0;
    double maxUs = 0.0;
    int exceedances = 0;
};

LatencyStats computeLatencyStats(std::vector<double>& samplesUs, double budgetUs) {
    LatencyStats st;
    if (samplesUs.empty()) return st;
    for (double v : samplesUs)
        if (v > budgetUs) st.exceedances++;
    std::sort(samplesUs.begin(), samplesUs.end());
    auto pct = [&](double q) {
        const size_t idx = std::min(samplesUs.size() - 1, (size_t)std::floor(q * (double)(samplesUs.size() - 1)));
        return samplesUs[idx];
    };
    st.medianUs = pct(0.50);
    st.p99Us = pct(0.99);
    st.p999Us = pct(0.999);
    st.maxUs = samplesUs.back();
    return st;
}

void runGate6TailLatency(bool extendedBench) {
    constexpr int kBlk = 64;
    const int kBlocks = extendedBench ? 4000 : 1200;
    const double rates[2] = {48000.0, 96000.0};

    printf("\n== Gate 6: Tail-Latency Benchmark (B = %d, %d blocks%s) ==\n",
           kBlk, kBlocks, extendedBench ? ", --bench" : "");

    auto wtTables = makeWtTables();
    auto drTables = makeDrumTables();
    const auto& wtBank = factoryPresets();
    const auto& blBank = bassFactoryPatches();
    const auto& drKits = factoryKits();

    auto report = [&](const char* inst, double sr, const LatencyStats& st, double budgetUs) {
        const double p999Pct = 100.0 * st.p999Us / budgetUs;
        const double maxPct = 100.0 * st.maxUs / budgetUs;
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "med=%.1f us, p99=%.1f us, p99.9=%.1f us (%.1f%%), max=%.1f us (%.1f%%), over=%d (budget=%.1f us)",
                 st.medianUs, st.p99Us, st.p999Us, p999Pct, st.maxUs, maxPct, st.exceedances, budgetUs);
#if FABLE_UNDER_SANITIZER || !defined(NDEBUG)
        printf("  [INFO] %-5s @ %.0f Hz (non-Release/sanitizer) -> %s\n", inst, sr, detail);
#else
        const double medPct = 100.0 * st.medianUs / budgetUs;
        const double p99Pct = 100.0 * st.p99Us / budgetUs;
        const bool isCi = std::getenv("CI") != nullptr;
        const bool ok = extendedBench
            ? (st.exceedances == 0 && p999Pct < 20.0)
            : isCi
                ? (medPct < 35.0)
                : (medPct < 15.0 && p99Pct < 25.0);
        check(ok,
              std::string(inst) + " tail-latency @ " + fmt("%.0f Hz", sr),
              detail);
#endif
    };

    for (double sr : rates) {
        const double budgetUs = 1e6 * (double)kBlk / sr;
        std::vector<double> times((size_t)kBlocks, 0.0);
        std::vector<float> L(kBlk), R(kBlk);
        volatile float sink = 0.0f;

        // WT-1 (4-note chord + full FX)
        {
            Engine eng; Fx fx;
            eng.prepare(sr); fx.prepare(sr);
            eng.setTables(wtTables);
            auto p = applyPreset(wtBank[0]);
            p[FXEQ_ON] = 1.0f; p[FXDRIVE_ON] = 1.0f; p[FXDELAY_ON] = 1.0f; p[FXREVERB_ON] = 1.0f;
            eng.setParams(p); fx.setParams(p); fx.reset();
            eng.noteOn(48, 0.85); eng.noteOn(55, 0.8); eng.noteOn(60, 0.8); eng.noteOn(64, 0.75);
            for (int w = 0; w < 64; ++w) rtRenderWt1(eng, fx, L.data(), R.data(), kBlk);
            for (int b = 0; b < kBlocks; ++b) {
                auto t0 = std::chrono::steady_clock::now();
                rtRenderWt1(eng, fx, L.data(), R.data(), kBlk);
                auto t1 = std::chrono::steady_clock::now();
                times[(size_t)b] = std::chrono::duration<double, std::micro>(t1 - t0).count();
                sink += L[0];
            }
            report("WT-1", sr, computeLatencyStats(times, budgetUs), budgetUs);
        }

        // BL-1 (Engine + full BassFx)
        {
            BassEngine eng; BassFx fx;
            eng.prepare(sr); fx.prepare(sr);
            eng.setTables(wtTables);
            auto p = applyBassPatch(blBank[4]); // WAREHOUSE (unison + FX)
            eng.setParams(p); eng.snapParams();
            fx.setParams(p); fx.snapRamps();
            eng.keyOn(0, BL_ACCENT_VEL, true);
            for (int w = 0; w < 64; ++w) rtRenderBl1(eng, fx, L.data(), R.data(), kBlk);
            for (int b = 0; b < kBlocks; ++b) {
                if ((b % 64) == 0) eng.keyOn(b % 12, BL_ACCENT_VEL, true);
                auto t0 = std::chrono::steady_clock::now();
                rtRenderBl1(eng, fx, L.data(), R.data(), kBlk);
                auto t1 = std::chrono::steady_clock::now();
                times[(size_t)b] = std::chrono::duration<double, std::micro>(t1 - t0).count();
                sink += L[0];
            }
            report("BL-1", sr, computeLatencyStats(times, budgetUs), budgetUs);
        }

        // DR-1 (DrumEngine with pad FX enabled + active hits)
        {
            DrumEngine eng;
            eng.prepare(sr);
            eng.enablePadFx(true);
            eng.setTables(drTables);
            eng.setParams(applyKit(drKits[0]));
            std::vector<std::vector<float>> bufs((size_t)(DR_NBUSES * 2), std::vector<float>(kBlk, 0.0f));
            float* outs[DR_NBUSES][2];
            for (int bus = 0; bus < DR_NBUSES; ++bus)
                for (int c = 0; c < 2; ++c)
                    outs[bus][c] = bufs[(size_t)(bus * 2 + c)].data();
            eng.trigger(0, 1.0f); eng.trigger(2, 0.85f); eng.trigger(5, 0.7f);
            for (int w = 0; w < 64; ++w) rtRenderDr1(eng, outs, kBlk);
            for (int b = 0; b < kBlocks; ++b) {
                if ((b % 96) == 0) eng.trigger(0, 1.0f);
                if ((b % 48) == 24) eng.trigger(5, 0.7f);
                auto t0 = std::chrono::steady_clock::now();
                rtRenderDr1(eng, outs, kBlk);
                auto t1 = std::chrono::steady_clock::now();
                times[(size_t)b] = std::chrono::duration<double, std::micro>(t1 - t0).count();
                sink += bufs[0][0];
            }
            report("DR-1", sr, computeLatencyStats(times, budgetUs), budgetUs);
        }
        (void)sink;
    }
}

} // namespace

int main(int argc, char** argv) {
    bool extendedBench = false;
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--bench") == 0) extendedBench = true;

    printf("== FableSynth Zone 1 DSP Audit Harness ==\n");
#if defined(FABLE_RTSAN)
    printf("   Mode: Clang RealtimeSanitizer (FABLE_RTSAN=1, [[clang::nonblocking]] active)\n");
#endif
#if FABLE_UNDER_SANITIZER && !defined(FABLE_RTSAN)
    printf("   Mode: ASan/UBSan sanitizer build\n");
#endif

    runGate1AliasingAndImd();
    runGate2TransferCurve();
    runGate3SlewAndClicks();
    runGate4BlockSizeInvariance();
    runGate5MultiSrChaosAndDenormals();
    runGate6TailLatency(extendedBench);

    printf("\nDSP Audit Result: %s (%d failure%s)\n",
           g_fail ? "FAILED" : "ALL PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
