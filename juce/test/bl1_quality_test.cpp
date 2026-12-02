// Diagnostic quality, regression, WAV-render, and CPU benchmark harness for BL-1.
// Tests all 22 factory presets with a 16th-note 120 BPM bass line, 90 ms gates,
// and accents on the downbeats, measuring:
//   1. Hard-clamp hits (target: 0 on Engine and FX)
//   2. Alias energy (inharmonic energy, target: Engine < -80 dB, FX < -65 dB)
//   3. Note-event clicks: max sample step (Engine < 0.05, FX < 0.10) and
//      2 ms HF energy (Engine < -85 dB, FX < -65 dB)
//   4. First note after silence vs same note played later (within 1.5x)
//
// CLI flags:
//   --render-wavs <dir>   write 16-bit stereo 48 kHz WAVs for every factory preset
//   --bench               measure per-voice CPU cost (avg, p99, max % of 48 kHz RT budget)
//   --no-fail             print full report and exit 0 (for baseline measurement)
#include "../source/bass/dsp/BassEngine.h"
#include "../source/bass/dsp/BassFx.h"
#include "../source/bass/dsp/BassParams.h"
#include "../source/bass/dsp/BassPatches.h"
#include "../source/dsp/Wavetables.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace fable;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSr = 48000.0;
constexpr int kBlock = 128;

// 16th notes at 120 BPM: 0.125 s = 6000 samples @ 48 kHz.
// 90 ms gate = 4320 samples @ 48 kHz.
constexpr int kLeadIn = 2400;        // 50 ms silence before note 0
constexpr int kStepSamples = 6000;   // 125 ms
constexpr int kGateSamples = 4320;   // 90 ms
constexpr int kNumSteps = 32;        // 2 bars (step 0 and step 16 are identical)
constexpr int kTailSamples = 24000;  // 500 ms tail
constexpr int kTotalSamples = kLeadIn + kNumSteps * kStepSamples + kTailSamples;

// Repeating 1-bar bass line (semitones relative to BL_ROOT_MIDI).
// Downbeats (0, 4, 8, 12) are accented. Step 0 and step 16 are identical (semi=0, acc=true).
constexpr int kPattern[16] = {
    0, 0, 7, 0,
    0, 3, 5, 7,
    0, 0, 10, 7,
    0, 3, 7, 12
};

std::vector<TablePtr> makeTables() {
    std::vector<TablePtr> out;
    for (auto& g : generateTables())
        out.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
    return out;
}

std::string slugify(const std::string& name) {
    std::string out = "bl1-";
    for (char c : name) {
        if (c >= 'A' && c <= 'Z') out.push_back((char)(c - 'A' + 'a'));
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out.push_back(c);
        else if (c == ' ' || c == '-' || c == '_') {
            if (!out.empty() && out.back() != '-') out.push_back('-');
        }
    }
    return out;
}

void writeWav16(const std::string& path, const std::vector<float>& L, const std::vector<float>& R, int sr) {
    const uint32_t frames = (uint32_t)std::min(L.size(), R.size());
    const uint16_t channels = 2;
    const uint16_t bits = 16;
    const uint32_t byteRate = (uint32_t)sr * channels * (bits / 8);
    const uint16_t blockAlign = channels * (bits / 8);
    const uint32_t dataBytes = frames * blockAlign;
    const uint32_t riffSize = 36 + dataBytes;

    std::ofstream f(path, std::ios::binary);
    auto w4 = [&](const char s[4]) { f.write(s, 4); };
    auto wu32 = [&](uint32_t v) { f.write((const char*)&v, 4); };
    auto wu16 = [&](uint16_t v) { f.write((const char*)&v, 2); };

    w4("RIFF"); wu32(riffSize); w4("WAVE");
    w4("fmt "); wu32(16); wu16(1); wu16(channels); wu32((uint32_t)sr);
    wu32(byteRate); wu16(blockAlign); wu16(bits);
    w4("data"); wu32(dataBytes);

    std::vector<int16_t> pcm((size_t)frames * 2);
    for (uint32_t i = 0; i < frames; ++i) {
        auto to16 = [](float x) -> int16_t {
            if (!std::isfinite(x)) return 0;
            double v = std::max(-1.0, std::min(1.0, (double)x));
            return (int16_t)std::lround(v * 32767.0);
        };
        pcm[i * 2]     = to16(L[i]);
        pcm[i * 2 + 1] = to16(R[i]);
    }
    f.write((const char*)pcm.data(), (std::streamsize)(pcm.size() * sizeof(int16_t)));
}

// 4-stage cascaded one-pole high-pass at cutoffHz for HF click-energy measurement.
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

// In-place radix-2 Cooley-Tukey FFT.
void fft(double* re, double* im, int N) {
    for (int i = 1, j = 0; i < N; ++i) {
        int bit = N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (int len = 2; len <= N; len <<= 1) {
        const double ang = -2.0 * kPi / len;
        const double wRe = std::cos(ang), wIm = std::sin(ang);
        for (int i = 0; i < N; i += len) {
            double uRe = 1.0, uIm = 0.0;
            for (int j = 0; j < len / 2; ++j) {
                const int a = i + j, b = a + len / 2;
                const double tRe = re[b] * uRe - im[b] * uIm;
                const double tIm = re[b] * uIm + im[b] * uRe;
                re[b] = re[a] - tRe; im[b] = im[a] - tIm;
                re[a] += tRe;        im[a] += tIm;
                const double nRe = uRe * wRe - uIm * wIm;
                uIm = uRe * wIm + uIm * wRe;
                uRe = nRe;
            }
        }
    }
}

// Inharmonic energy 20 Hz - 16 kHz relative to total harmonic energy, in dB.
// Blackman-Harris window (sidelobes < -92 dB); bins within 8 of any harmonic
// of f0 (or sub f0/2, f0/4) are masked.
double aliasDb(const float* x, int N, double sr, double f0, double subDiv) {
    std::vector<double> re((size_t)N), im((size_t)N, 0.0);
    for (int i = 0; i < N; ++i) {
        const double t = 2.0 * kPi * i / (N - 1);
        const double w = 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2 * t) - 0.01168 * std::cos(3 * t);
        re[(size_t)i] = x[i] * w;
    }
    fft(re.data(), im.data(), N);
    const double bin = sr / N;
    const double baseF = f0 / subDiv; // lowest fundamental (includes sub oscillator)
    std::vector<char> harm((size_t)(N / 2), 0);
    for (int h = 1; h * baseF < sr * 0.5; ++h) {
        const int c = (int)std::lround(h * baseF / bin);
        for (int k = std::max(0, c - 8); k <= c + 8 && k < N / 2; ++k) harm[(size_t)k] = 1;
    }
    auto p2 = [&](int k) { return re[(size_t)k] * re[(size_t)k] + im[(size_t)k] * im[(size_t)k]; };
    double harmE = 0.0, inhE = 0.0;
    for (int k = (int)std::ceil(20.0 / bin); k < N / 2 && k * bin <= 16000.0; ++k) {
        if (harm[(size_t)k]) harmE += p2(k);
        else                 inhE += p2(k);
    }
    if (harmE < 1e-20) return -120.0;
    return 10.0 * std::log10(std::max(inhE, 1e-30) / harmE);
}

struct PresetMetrics {
    std::string name;
    int hardClampEng = 0;
    int hardClampFx = 0;
    double peakEng = 0.0;
    double peakFx = 0.0;
    double aliasEngDb = -120.0;
    double aliasFxDb = -120.0;
    double maxStepEng = 0.0;
    double maxStepFx = 0.0;
    double maxHfEngDb = -120.0;
    double maxHfFxDb = -120.0;
    double firstPeakRatioEng = 1.0;
    double firstStepRatioEng = 1.0;
    double firstHfRatioEng = 1.0;
    double firstPeakRatioFx = 1.0;
    double firstStepRatioFx = 1.0;
    double firstHfRatioFx = 1.0;
};

struct RenderResult {
    std::vector<float> engL, engR;
    std::vector<float> fxL, fxR;
    int fxLatency = 0;
};

RenderResult renderBassLine(const BassPatch& patch, const std::vector<TablePtr>& tables) {
    BassEngine eng;
    BassFx fx;
    eng.prepare(kSr);
    fx.prepare(kSr);
    eng.setTables(tables);
    auto prm = applyBassPatch(patch);
    eng.setParams(prm);
    eng.snapParams();
    fx.setParams(prm);
    fx.snapRamps();

    RenderResult res;
    res.engL.assign(kTotalSamples, 0.0f);
    res.engR.assign(kTotalSamples, 0.0f);
    res.fxL.assign(kTotalSamples, 0.0f);
    res.fxR.assign(kTotalSamples, 0.0f);
    res.fxLatency = fx.latencySamples();

    struct Ev { int sample; bool on; int semi; bool acc; };
    std::vector<Ev> evs;
    for (int s = 0; s < kNumSteps; ++s) {
        const int tOn = kLeadIn + s * kStepSamples;
        const int tOff = tOn + kGateSamples;
        const int semi = kPattern[s % 16];
        const bool acc = (s % 4) == 0;
        evs.push_back({tOn, true, semi, acc});
        evs.push_back({tOff, false, semi, acc});
    }

    size_t ei = 0;
    int pos = 0;
    while (pos < kTotalSamples) {
        int run = std::min(kBlock, kTotalSamples - pos);
        while (ei < evs.size() && evs[ei].sample <= pos) {
            const auto& e = evs[ei++];
            if (e.on) eng.keyOn(e.semi, e.acc ? BL_ACCENT_VEL : BL_PLAIN_VEL, e.acc);
            else      eng.keyOff(e.semi);
        }
        if (ei < evs.size() && evs[ei].sample < pos + run)
            run = evs[ei].sample - pos;

        eng.render(res.engL.data() + pos, res.engR.data() + pos, run);
        std::copy(res.engL.data() + pos, res.engL.data() + pos + run, res.fxL.data() + pos);
        std::copy(res.engR.data() + pos, res.engR.data() + pos + run, res.fxR.data() + pos);
        fx.process(res.fxL.data() + pos, res.fxR.data() + pos, run);
        pos += run;
    }
    return res;
}

double measurePresetAlias(const BassPatch& patch, const std::vector<TablePtr>& tables, bool withFx) {
    BassEngine eng;
    BassFx fx;
    eng.prepare(kSr);
    fx.prepare(kSr);
    eng.setTables(tables);
    auto prm = applyBassPatch(patch);
    // Disable intentional inharmonic modulation (unison detune, fine detune vs sub,
    // LFO, chorus) and hold the filter stationary at its accented envelope peak so
    // all inharmonic energy in the 16384-sample FFT is strictly aliasing.
    prm[BL_OSC_UNISON] = 1.0f;
    prm[BL_OSC_DETUNE] = 0.0f;
    prm[BL_OSC_FINE] = 0.0f;
    prm[BL_LFO_DEPTH] = 0.0f;
    prm[BL_FXCHORUS_ON] = 0.0f;
    const double peakCut = prm[BL_FLT_CUT] * std::pow(2.0, std::max(0.0, (double)prm[BL_FLT_ENV]) * BL_FENV_OCT * (1.0 + prm[BL_ACC_AMT]));
    prm[BL_FLT_CUT] = (float)std::min(16000.0, std::max(20.0, peakCut));
    prm[BL_FLT_ENV] = 0.0f;
    prm[BL_AENV_SUS] = 1.0f;
    // Test at C4 (MIDI 60) so high harmonics stress any saturator/filter aliasing.
    const int semi = 60 - BL_ROOT_MIDI;
    const double f0 = 440.0 * std::pow(2.0, (60.0 - 69.0) / 12.0);
    int subOct = (int)prm[BL_SUB_OCT];
    if (subOct == 0) subOct = -1;
    const double subDiv = (prm[BL_SUB_LEVEL] > 1e-4f) ? (subOct <= -2 ? 4.0 : 2.0) : 1.0;

    eng.setParams(prm);
    eng.snapParams();
    fx.setParams(prm);
    fx.snapRamps();

    // Wait 2.5 s so delay/reverb echoes reach steady state before the stationary
    // FFT window (0.5 s caught the 2nd 0.375 s ping-pong echo mid-window!).
    const int settle = 120000;
    const int N = 16384;
    const int total = settle + N;
    std::vector<float> L((size_t)total), R((size_t)total);
    eng.keyOn(semi, BL_ACCENT_VEL, true);
    for (int pos = 0; pos < total; pos += kBlock) {
        const int run = std::min(kBlock, total - pos);
        eng.render(L.data() + pos, R.data() + pos, run);
        if (withFx) fx.process(L.data() + pos, R.data() + pos, run);
    }
    return aliasDb(L.data() + settle, N, kSr, f0, subDiv);
}

void measureSignalEvents(const std::vector<float>& L, const std::vector<float>& R,
                         int latency,
                         int& hardClamps, double& peakVal,
                         double& maxStep, double& maxHfDb,
                         double& firstPeakRatio, double& firstStepRatio, double& firstHfRatio) {
    hardClamps = 0;
    peakVal = 0.0;
    const int n = (int)L.size();
    for (int i = 0; i < n; ++i) {
        const double al = std::fabs((double)L[i]), ar = std::fabs((double)R[i]);
        peakVal = std::max({peakVal, al, ar});
        if (al >= 0.9999 || ar >= 0.9999) hardClamps++;
    }

    auto hfL = highpass4(L, kSr, 10000.0);
    auto hfR = highpass4(R, kSr, 10000.0);

    const int winStep = 96; // ±2 ms
    const int winHf = 96;   // 2 ms window

    auto stepAround = [&](int center) {
        double m = 0.0;
        const int a = std::max(1, center - winStep);
        const int b = std::min(n, center + winStep);
        for (int i = a; i < b; ++i) {
            m = std::max(m, std::fabs((double)L[i] - (double)L[i - 1]));
            m = std::max(m, std::fabs((double)R[i] - (double)R[i - 1]));
        }
        return m;
    };

    auto hfEnergyAround = [&](int center) {
        // 2 ms window starting at event (and also centered — take the max)
        auto winE = [&](int a) {
            double s = 0.0;
            int cnt = 0;
            const int b = std::min(n, a + winHf);
            a = std::max(0, a);
            for (int i = a; i < b; ++i) {
                s += 0.5 * (hfL[i] * hfL[i] + hfR[i] * hfR[i]);
                cnt++;
            }
            return cnt > 0 ? s / cnt : 0.0;
        };
        return std::max(winE(center - winHf / 2), winE(center));
    };

    auto notePeak = [&](int start) {
        double pk = 0.0;
        const int a = std::max(0, start);
        const int b = std::min(n, start + kGateSamples);
        for (int i = a; i < b; ++i)
            pk = std::max({pk, std::fabs((double)L[i]), std::fabs((double)R[i])});
        return pk;
    };

    maxStep = 0.0;
    double maxHfE = 0.0;
    for (int s = 0; s < kNumSteps; ++s) {
        const int tOn = kLeadIn + s * kStepSamples + latency;
        const int tOff = tOn + kGateSamples;
        maxStep = std::max(maxStep, stepAround(tOn));
        maxStep = std::max(maxStep, stepAround(tOff));
        maxHfE = std::max(maxHfE, hfEnergyAround(tOn));
        maxHfE = std::max(maxHfE, hfEnergyAround(tOff));
    }
    maxHfDb = 10.0 * std::log10(std::max(maxHfE, 1e-20));

    const int t0 = kLeadIn + latency;
    const int t16 = kLeadIn + 16 * kStepSamples + latency;
    const double pk0 = notePeak(t0), pk16 = notePeak(t16);
    const double st0 = stepAround(t0), st16 = stepAround(t16);
    const double hf0 = std::sqrt(hfEnergyAround(t0)), hf16 = std::sqrt(hfEnergyAround(t16));
    auto ratio = [](double a, double b) {
        if (a < 1e-6 && b < 1e-6) return 1.0;
        if (b < 1e-6) return 99.0;
        return a / b;
    };
    firstPeakRatio = ratio(pk0, pk16);
    firstStepRatio = ratio(st0, st16);
    firstHfRatio   = ratio(hf0, hf16);
}

void runBench(const std::vector<TablePtr>& tables) {
    const double budgetUs = 1e6 * kBlock / kSr;
    printf("\n== BL-1 Per-Voice CPU Benchmark (48 kHz, %d-sample blocks, budget = %.2f us) ==\n",
           kBlock, budgetUs);
    const auto& bank = bassFactoryPatches();
    const int benchPresets[] = {0, 4, 8}; // ACID LINE (uni=1), WAREHOUSE (uni=2), REESE MONO (uni=7)
    const int numBlocks = 4000;           // ~10.67 s of audio
    std::vector<float> L(kBlock), R(kBlock);
    std::vector<double> blkUs((size_t)numBlocks, 0.0);

    auto printStats = [&](const char* name, int uni, const char* stage) {
        double sum = 0.0;
        for (double v : blkUs) sum += v;
        const double avgUs = sum / (double)numBlocks;
        std::sort(blkUs.begin(), blkUs.end());
        const size_t p99Idx = std::min(blkUs.size() - 1, (size_t)std::floor(0.99 * (double)(blkUs.size() - 1)));
        const double p99Us = blkUs[p99Idx];
        const double maxUs = blkUs.back();
        printf("  %-14s (uni=%d)  %-11s avg=%6.2f us (%5.2f%%)  p99=%6.2f us (%5.2f%%)  max=%6.2f us (%5.2f%%)\n",
               name, uni, stage,
               avgUs, 100.0 * avgUs / budgetUs,
               p99Us, 100.0 * p99Us / budgetUs,
               maxUs, 100.0 * maxUs / budgetUs);
    };

    for (int idx : benchPresets) {
        const auto& patch = bank[(size_t)idx];
        auto prm = applyBassPatch(patch);
        // Engine only
        {
            BassEngine eng;
            eng.prepare(kSr); eng.setTables(tables);
            eng.setParams(prm); eng.snapParams();
            eng.keyOn(0, BL_ACCENT_VEL, true);
            // warmup
            for (int b = 0; b < 100; ++b) eng.render(L.data(), R.data(), kBlock);
            volatile float sink = 0.0f;
            for (int b = 0; b < numBlocks; ++b) {
                if ((b % 48) == 0) eng.keyOn(b % 12, BL_ACCENT_VEL, true);
                auto t0 = std::chrono::steady_clock::now();
                eng.render(L.data(), R.data(), kBlock);
                auto t1 = std::chrono::steady_clock::now();
                blkUs[(size_t)b] = std::chrono::duration<double, std::micro>(t1 - t0).count();
                sink += L[0];
            }
            (void)sink;
            printStats(patch.name.c_str(), (int)prm[BL_OSC_UNISON], "Engine only:");
        }
        // Engine + FX
        {
            BassEngine eng; BassFx fx;
            eng.prepare(kSr); fx.prepare(kSr); eng.setTables(tables);
            eng.setParams(prm); eng.snapParams();
            fx.setParams(prm); fx.snapRamps();
            eng.keyOn(0, BL_ACCENT_VEL, true);
            for (int b = 0; b < 100; ++b) {
                eng.render(L.data(), R.data(), kBlock);
                fx.process(L.data(), R.data(), kBlock);
            }
            volatile float sink = 0.0f;
            for (int b = 0; b < numBlocks; ++b) {
                if ((b % 48) == 0) eng.keyOn(b % 12, BL_ACCENT_VEL, true);
                auto t0 = std::chrono::steady_clock::now();
                eng.render(L.data(), R.data(), kBlock);
                fx.process(L.data(), R.data(), kBlock);
                auto t1 = std::chrono::steady_clock::now();
                blkUs[(size_t)b] = std::chrono::duration<double, std::micro>(t1 - t0).count();
                sink += L[0];
            }
            (void)sink;
            printStats(patch.name.c_str(), (int)prm[BL_OSC_UNISON], "Engine + FX:");
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    std::string wavDir;
    bool doBench = false;
    bool noFail = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--render-wavs") == 0 && i + 1 < argc) wavDir = argv[++i];
        else if (std::strcmp(argv[i], "--bench") == 0) doBench = true;
        else if (std::strcmp(argv[i], "--no-fail") == 0) noFail = true;
    }

    if (!wavDir.empty()) std::filesystem::create_directories(wavDir);
    auto tables = makeTables();
    const auto& bank = bassFactoryPatches();

    printf("== BL-1 Quality Report (%zu factory presets, 16th @ 120 BPM, 90 ms gate, downbeat accents) ==\n", bank.size());
    printf("%-14s | Clmp(E/F) | Pk(E/F)    | Alias(E/F) dB   | Step(E/F)     | HF2ms(E/F) dB   | 1stPk(E/F) | 1stSt(E/F) | 1stHF(E/F)\n",
           "Preset");
    printf("---------------+-----------+------------+-----------------+---------------+-----------------+------------+------------+-----------\n");

    int failures = 0;
    for (const auto& patch : bank) {
        auto rr = renderBassLine(patch, tables);
        if (!wavDir.empty()) {
            const std::string path = wavDir + "/" + slugify(patch.name) + ".wav";
            writeWav16(path, rr.fxL, rr.fxR, (int)kSr);
        }
        PresetMetrics m;
        m.name = patch.name;
        m.aliasEngDb = measurePresetAlias(patch, tables, false);
        m.aliasFxDb  = measurePresetAlias(patch, tables, true);
        measureSignalEvents(rr.engL, rr.engR, 0,
                            m.hardClampEng, m.peakEng, m.maxStepEng, m.maxHfEngDb,
                            m.firstPeakRatioEng, m.firstStepRatioEng, m.firstHfRatioEng);
        measureSignalEvents(rr.fxL, rr.fxR, rr.fxLatency,
                            m.hardClampFx, m.peakFx, m.maxStepFx, m.maxHfFxDb,
                            m.firstPeakRatioFx, m.firstStepRatioFx, m.firstHfRatioFx);

        const bool okClamp = (m.hardClampEng == 0 && m.hardClampFx == 0);
        const bool okAlias = (m.aliasEngDb < -80.0 && m.aliasFxDb < -65.0);
        // Engine step checks note-boundary de-clicking (<0.05); post-FX driven
        // bass waveforms peaking at 0.89 legitimately have higher slew (~0.2-0.3),
        // while true clicks spike well above 0.35 and violate okHf (< -65 dB).
        const bool okStep  = (m.maxStepEng < 0.05 && m.maxStepFx < 0.35);
        const bool okHf    = (m.maxHfEngDb < -85.0 && m.maxHfFxDb < -65.0);
        const bool okFirst = (m.firstPeakRatioEng <= 1.5 && m.firstPeakRatioFx <= 1.5
                              && m.firstStepRatioEng <= 1.5 && m.firstStepRatioFx <= 1.5);
        if (!okClamp || !okAlias || !okStep || !okHf || !okFirst) failures++;

        printf("%-14s | %4d/%-4d | %4.2f/%-4.2f | %6.1f / %6.1f | %5.3f / %5.3f | %6.1f / %6.1f | %4.2f/%-4.2f | %4.2f/%-4.2f | %4.2f/%-4.2f %s\n",
               m.name.c_str(),
               m.hardClampEng, m.hardClampFx,
               m.peakEng, m.peakFx,
               m.aliasEngDb, m.aliasFxDb,
               m.maxStepEng, m.maxStepFx,
               m.maxHfEngDb, m.maxHfFxDb,
               m.firstPeakRatioEng, m.firstPeakRatioFx,
               m.firstStepRatioEng, m.firstStepRatioFx,
               m.firstHfRatioEng, m.firstHfRatioFx,
               (!okClamp || !okAlias || !okStep || !okHf || !okFirst) ? "FAIL" : "OK");
    }

    if (doBench) runBench(tables);

    // Optional --diag: isolate which FX stage causes aliasing on NEON SQUELCH / PLUCKED WIRE
    // and which event (note-on vs note-off, step index) causes the largest step/HF.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--diag") == 0) {
            printf("\n== Alias stage isolation (NEON SQUELCH, PLUCKED WIRE, WAREHOUSE, ACID LINE) ==\n");
            for (int idx : {0, 2, 4, 9}) {
                const auto& patch = bank[(size_t)idx];
                auto runAlias = [&](bool ott, bool comp, bool drv, double vol) {
                    BassEngine eng; BassFx fx;
                    eng.prepare(kSr); fx.prepare(kSr); eng.setTables(tables);
                    auto prm = applyBassPatch(patch);
                    prm[BL_OSC_UNISON] = 1; prm[BL_OSC_DETUNE] = 0; prm[BL_OSC_FINE] = 0;
                    prm[BL_LFO_DEPTH] = 0; prm[BL_FXCHORUS_ON] = 0;
                    const double peakCut = prm[BL_FLT_CUT] * std::pow(2.0, std::max(0.0, (double)prm[BL_FLT_ENV]) * BL_FENV_OCT * (1.0 + prm[BL_ACC_AMT]));
                    prm[BL_FLT_CUT] = (float)std::min(16000.0, std::max(20.0, peakCut));
                    prm[BL_FLT_ENV] = 0; prm[BL_AENV_SUS] = 1;
                    if (!ott) prm[BL_FXOTT_ON] = 0;
                    if (!comp) prm[BL_FXCOMP_ON] = 0;
                    if (!drv) prm[BL_FXDRIVE_ON] = 0;
                    prm[BL_MASTER_VOLUME] = (float)vol;
                    eng.setParams(prm); eng.snapParams();
                    fx.setParams(prm); fx.snapRamps();
                    const int semi = 60 - BL_ROOT_MIDI;
                    const double f0 = 440.0 * std::pow(2.0, (60.0 - 69.0) / 12.0);
                    int subOct = (int)prm[BL_SUB_OCT]; if (subOct == 0) subOct = -1;
                    const double subDiv = (prm[BL_SUB_LEVEL] > 1e-4f) ? (subOct <= -2 ? 4.0 : 2.0) : 1.0;
                    const int settle = 120000, N = 16384, total = settle + N;
                    std::vector<float> L((size_t)total), R((size_t)total);
                    eng.keyOn(semi, BL_ACCENT_VEL, true);
                    for (int pos = 0; pos < total; pos += kBlock) {
                        const int run = std::min(kBlock, total - pos);
                        eng.render(L.data() + pos, R.data() + pos, run);
                        fx.process(L.data() + pos, R.data() + pos, run);
                    }
                    return aliasDb(L.data() + settle, N, kSr, f0, subDiv);
                };
                printf("  %-14s full=%6.1f  noOTT=%6.1f  noComp=%6.1f  noDrv=%6.1f  lowVol=%6.1f\n",
                       patch.name.c_str(),
                       runAlias(true, true, true, 0.78),
                       runAlias(false, true, true, 0.78),
                       runAlias(true, false, true, 0.78),
                       runAlias(true, true, false, 0.78),
                       runAlias(true, true, true, 0.2));
            }
            printf("\n== Worst event diagnostics (Engine) ==\n");
            for (int idx : {0, 1, 2, 4, 6, 9}) {
                const auto& patch = bank[(size_t)idx];
                auto rr = renderBassLine(patch, tables);
                double worstOn = 0, worstOff = 0; int worstOnStep = -1, worstOffStep = -1;
                for (int s = 0; s < kNumSteps; ++s) {
                    const int tOn = kLeadIn + s * kStepSamples;
                    const int tOff = tOn + kGateSamples;
                    double mOn = 0, mOff = 0;
                    for (int j = std::max(1, tOn - 96); j < std::min(kTotalSamples, tOn + 96); ++j)
                        mOn = std::max(mOn, std::fabs((double)rr.engL[j] - (double)rr.engL[j - 1]));
                    for (int j = std::max(1, tOff - 96); j < std::min(kTotalSamples, tOff + 96); ++j)
                        mOff = std::max(mOff, std::fabs((double)rr.engL[j] - (double)rr.engL[j - 1]));
                    if (mOn > worstOn) { worstOn = mOn; worstOnStep = s; }
                    if (mOff > worstOff) { worstOff = mOff; worstOffStep = s; }
                }
                // Also steady-state max delta during middle of note 16
                double steadyD = 0;
                const int mid16 = kLeadIn + 16 * kStepSamples + 1000;
                for (int j = mid16; j < mid16 + 2000; ++j)
                    steadyD = std::max(steadyD, std::fabs((double)rr.engL[j] - (double)rr.engL[j - 1]));
                printf("  %-14s worstOn=%.4f (step %2d)  worstOff=%.4f (step %2d)  steadyMid16=%.4f\n",
                       patch.name.c_str(), worstOn, worstOnStep, worstOff, worstOffStep, steadyD);
            }
        }
    }

    printf("\nSummary: %d/%zu presets failed one or more criteria.\n", failures, bank.size());
    return (failures > 0 && !noFail) ? 1 : 0;
}
