#include "InstrumentEqChecks.h"
// Headless verification harness for the DR-1 drum DSP core (no JUCE).
// Mirrors test/engine_test.cpp's style; the lockstep reference is the web
// app under src/drum/ (params.ts, worklet-drum.js, drumtables.ts, kits.ts).
//
// Exits non-zero if any check fails.
#include <cstring>
#include "../source/drum/dsp/DrumParams.h"
#include "../source/drum/dsp/DrumTables.h"
#include "../source/drum/dsp/SampledTables.gen.h"
#include "../source/drum/dsp/OneShotSamples.gen.h"
#include "../source/drum/dsp/DrumEngine.h"
#include "../source/drum/dsp/DrumFx.h"
#include "../source/drum/dsp/DrumKits.h"
#include "../source/drum/dsp/DrumPatches.h"
#include "drive_os_check.h"

#include <cmath>
#include <cstdio>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>
#include <string>

using namespace fable;

static int g_fail = 0;
static void check(bool cond, const std::string& name, const std::string& detail = "") {
    printf("  [%s] %s%s\n", cond ? "PASS" : "FAIL", name.c_str(),
           detail.empty() ? "" : ("  -> " + detail).c_str());
    if (!cond) g_fail++;
}

static bool finite(const std::vector<float>& v) {
    for (float x : v) if (!std::isfinite(x)) return false;
    return true;
}
static double rms(const std::vector<float>& v, int start = 0) {
    double s = 0; int n = 0;
    for (int i = start; i < (int)v.size(); i++) { s += (double)v[i] * v[i]; n++; }
    return n ? std::sqrt(s / n) : 0;
}
static float peak(const std::vector<float>& v) {
    float p = 0; for (float x : v) p = std::max(p, std::abs(x)); return p;
}
// Sign changes in v[a..b) — a cheap pitch proxy for the pitch-env check.
static int crossings(const std::vector<float>& v, int a, int b) {
    int c = 0;
    for (int i = a + 1; i < b && i < (int)v.size(); i++)
        if ((v[i - 1] < 0.0f) != (v[i] < 0.0f)) c++;
    return c;
}
// Attack starts: samples where |x| exceeds thr after >= quiet quiet samples.
// The buffer start counts as quiet, so a hit at sample 0 is an onset.
static std::vector<int> onsets(const std::vector<float>& v, float thr = 1e-4f, int quiet = 1000) {
    std::vector<int> out;
    int q = quiet;
    for (int i = 0; i < (int)v.size(); i++) {
        if (std::fabs(v[i]) > thr) {
            if (q >= quiet) out.push_back(i);
            q = 0;
        } else {
            q++;
        }
    }
    return out;
}
static std::string onsetsStr(const std::vector<int>& o) {
    std::string s = "onsets:";
    for (int x : o) s += " " + std::to_string(x);
    return s;
}
static bool near(int a, int b, int tol) { return std::abs(a - b) <= tol; }

// ---- anti-aliasing measurement (kept in step with engine_test.cpp) -------
// A Hann window with a +/-6-bin mask leaks about -57 dB into the "alias" bins,
// so it scored a linear and a cubic Hermite read identically — it measured the
// window, not the engine. A 4-term Blackman-Harris window (-92 dB sidelobes)
// with a mask that widens where the harmonics crowd together puts the
// measurement floor below -100 dB, where the reads actually differ.
static double aliasFloorDb(const float* x, int N, double sr, double f0) {
    std::vector<double> re(N), im(N, 0.0);
    static const double a0 = 0.35875, a1 = 0.48829, a2 = 0.14128, a3 = 0.01168;
    for (int i = 0; i < N; i++) {
        const double t = 2 * M_PI * i / (N - 1);
        const double w = a0 - a1 * std::cos(t) + a2 * std::cos(2 * t) - a3 * std::cos(3 * t);
        re[i] = x[i] * w;
    }
    fft(re.data(), im.data(), N, false);
    auto mag2 = [&](int k) { return re[k] * re[k] + im[k] * im[k]; };

    double binHz = sr / N;
    const double spacing = f0 / binHz;
    int halfWin = (int)std::min(40.0, std::max(12.0, spacing / 2 - 4));
    int loBin = (int)(40 / binHz);   // ignore DC / sub-bass leakage
    std::vector<char> isHarm(N / 2, 0);
    for (int k = 1; k * f0 < sr * 0.5; k++) {
        int b = (int)std::round(k * f0 / binHz);
        for (int j = b - halfWin; j <= b + halfWin; j++)
            if (j >= 0 && j < N / 2) isHarm[j] = 1;
    }
    double harm = 0, alias = 0;
    for (int k = loBin; k < N / 2; k++) (isHarm[k] ? harm : alias) += mag2(k);
    if (harm <= 0) return 0;
    return 10 * std::log10(alias / harm);
}

// Windowed projection onto a single frequency — magnitude in dB. Used for
// relative harmonic measurements (both tones share the same window).
static double toneDb(const float* x, int N, double sr, double f) {
    double re = 0, im = 0;
    for (int i = 0; i < N; i++) {
        double w = 0.5 - 0.5 * std::cos(2 * M_PI * i / (N - 1)); // Hann
        double ph = 2 * M_PI * f * i / sr;
        re += x[i] * w * std::cos(ph);
        im -= x[i] * w * std::sin(ph);
    }
    return 20 * std::log10(std::sqrt(re * re + im * im) + 1e-30);
}

static std::vector<float> slice(const std::vector<float>& v, int a, int b) {
    return std::vector<float>(v.begin() + a, v.begin() + b);
}

// Full DR-1 table list: 4 drum tables followed by the 6 WT-1 procedural
// tables (matches DRUM_TABLE_NAMES). Built once — the pyramids are shared.
static const std::vector<TablePtr>& allTables() {
    static const std::vector<TablePtr> tabs = [] {
        std::vector<TablePtr> out;
        for (auto& t : generateDrumTables())
            out.push_back(std::make_shared<const GeneratedTable>(std::move(t)));
        for (auto& t : generateTables())
            out.push_back(std::make_shared<const GeneratedTable>(std::move(t)));
        for (auto& t : generateSampledDrumTables())
            out.push_back(std::make_shared<const GeneratedTable>(std::move(t)));
        return out;
    }();
    return tabs;
}

// Render n samples into all 5 stereo buses; returns 10 buffers indexed
// [bus*2 + ch]. render() zero-fills, so fresh vectors arrive untouched.
static std::vector<std::vector<float>> renderBuses(DrumEngine& e, int n) {
    std::vector<std::vector<float>> bufs(DR_NBUSES * 2);
    float* outs[DR_NBUSES][2];
    for (int b = 0; b < DR_NBUSES; b++)
        for (int c = 0; c < 2; c++) {
            bufs[b * 2 + c].assign(n, 0.0f);
            outs[b][c] = bufs[b * 2 + c].data();
        }
    e.render(outs, n);
    return bufs;
}
static std::vector<float> renderMain(DrumEngine& e, int n) {
    return renderBuses(e, n)[0];   // MAIN L
}

// Drive: 2x oversampled saturator. Steady PRIME tone on pad 0 with the filter
// drive stage in the signal path; both checks run through the real engine.
static std::vector<float> renderDriveTone(double sr, int table, int ftype, float cut, float drive,
                                          float level, double f0) {
    auto _de3 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de3; e.prepare(sr); e.setTables(allTables());
    auto p = defaultDrumParams();
    auto S = [&](int f, float v) { p[dpid(0, f)] = v; };
    S(DP_OSCA_TABLE, (float)table); S(DP_OSCA_POS, table == 4 ? 0.8f : 0.5f);
    S(DP_OSCA_FINE, 0); S(DP_OSCA_PHASE, 0); S(DP_OSCA_UNISON, 1); S(DP_OSCA_DETUNE, 0);
    S(DP_OSCA_LEVEL, level); S(DP_OSCB_LEVEL, 0); S(DP_NOISE_LEVEL, 0); S(DP_RING_MIX, 0);
    S(DP_PENV_AMT, 0); S(DP_AENV_ATT, 0); S(DP_AENV_HOLD, 10); S(DP_LVL, 1); S(DP_PAN, 0);
    for (int s = 0; s < 4; s++) S(DP_MOD1_SRC + 3 * s, 0);
    S(DP_FLT_ON, 1); S(DP_FLT_TYPE, (float)ftype); S(DP_FLT_RES, 0.3f);
    S(DP_FLT_DRIVE, drive); S(DP_FLT_CUT, cut);
    S(DP_OSCA_TUNE, (float)(69 + 12 * std::log2(f0 / 440.0) - DR_BASE_NOTE));
    e.setParams(p); e.trigger(0, 1.0f);
    const int N = 32768, skip = 4096;
    std::vector<float> out;
    for (int at = 0; at < N + skip; at += 128) {
        const auto b = renderMain(e, 128);
        out.insert(out.end(), b.begin(), b.end());
    }
    return std::vector<float>(out.begin() + skip, out.end());
}

static void checkDriveOversampling() {
    printf("\n== DR-1 drive: 2x oversampled saturator, aliasing and dry/wet alignment ==\n");
    // Full drive at 523 Hz: the folded products stay far below the old
    // first-order ADAA at the base rate (about -58 dB).
    struct Case { double sr; int table; int ftype; float cut; double limit; const char* name; };
    for (Case c : {Case{48000.0, 4, 0, 20000.0f, -80.0, "PRIME LP12 open"}, Case{48000.0, 4, 3, 300.0f, -80.0, "PRIME HP12"},
                   Case{44100.0, 4, 0, 20000.0f, -76.0, "PRIME LP12 open"}, Case{44100.0, 4, 3, 300.0f, -76.0, "PRIME HP12"},
                   Case{48000.0, 3, 1, 20000.0f, -85.0, "GRIT LP24 open"}}) {
        const auto y = renderDriveTone(c.sr, c.table, c.ftype, c.cut, 1.0f, 1.0f, 523.25);
        const double db = driveos_check::inharmonicDb(y.data(), (int)y.size(), c.sr, 523.25);
        check(db < c.limit, std::string("drive 1 alias < ") + std::to_string((int)c.limit) + " dB, " + c.name
              + " @ " + std::to_string((int)c.sr) + " Hz", std::to_string(db) + " dB");
    }
    // Dry/wet alignment: at a level where tanh is linear, a half-mixed drive
    // (0.05 = mix 0.5) is a pure gain on the drive-0 signal. A dry path that
    // missed the oversampler delay would notch every 4 kHz.
    for (double sr : {48000.0, 44100.0}) {
        const auto off = renderDriveTone(sr, 4, 0, 20000.0f, 0.0f, 0.02f, 130.81);
        const auto on = renderDriveTone(sr, 4, 0, 20000.0f, 0.05f, 0.02f, 130.81);
        const double rip = driveos_check::gainRippleDb(off.data(), on.data(), (int)off.size(), sr, 130.81);
        check(rip < 0.1, "drive mix 0.5 adds no comb filtering @ " + std::to_string((int)sr) + " Hz",
              std::to_string(rip) + " dB residual");
    }
}

// Review regressions: oscillator owners outlive callback boundaries and fades,
// including retrigger tails, and the final destruction stays off audio.
static void checkDrumTableLifetime() {
    for (int block : {1, 16, 128}) {
        bool inRender = false, freedOnAudio = false;
        int frees = 0;
        auto makeTable = [&] {
            auto* t = new GeneratedTable();
            t->frames = 1; t->mips = 11; t->size = SIZE;
            t->data.resize((size_t)t->mips * SIZE);
            for (int m = 0; m < t->mips; ++m)
                for (int i = 0; i < SIZE; ++i)
                    t->data[(size_t)m * SIZE + i] = 0.5f * std::sin(2 * M_PI * i / SIZE);
            return TablePtr(t, [&](const GeneratedTable* p) {
                freedOnAudio |= inRender; ++frees; delete p;
            });
        };
        auto _de4 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de4; e.prepare(48000);
        auto params = defaultDrumParams();
        params[dpid(0, DP_AENV_ATT)] = 0;
        params[dpid(0, DP_AENV_HOLD)] = 2;
        params[dpid(0, DP_OSCB_LEVEL)] = 0;
        e.setParams(params);
        auto old = makeTable();
        const std::weak_ptr<const GeneratedTable> oldWeak = old;
        e.setTables({old}); old.reset();
        e.trigger(0, 1);
        renderMain(e, 128);
        auto next = makeTable();
        e.setTables({next});
        check(!oldWeak.expired(), "table cache survives replacement between callbacks", std::to_string(block));
        inRender = true; auto out = renderMain(e, block); inRender = false;
        e.setTables({next});
        check(!oldWeak.expired(), "outgoing table stays pinned during a short-block fade", std::to_string(block));
        // This copies both incoming and outgoing oscillator states to a tail.
        e.trigger(0, 1);
        e.setTables({next});
        check(!oldWeak.expired(), "retrigger tail keeps outgoing table alive", std::to_string(block));
        bool ok = finite(out);
        for (int n = 0; n < 1024; n += block) {
            inRender = true; out = renderMain(e, block); inRender = false;
            ok &= finite(out);
            e.setTables({next}); // aggressively reclaim after every tiny callback
        }
        check(ok && oldWeak.expired() && frees == 1 && !freedOnAudio,
              "faded table is reclaimed only by the publisher", std::to_string(block));
    }
}

static void checkDrumMipSafety() {
    // Mip 7 contains harmonic eight; mip 8 and coarser must exclude it.
    // At 3.5 kHz that fine harmonic would fold from 28 kHz to 20 kHz.
    auto t = std::make_shared<GeneratedTable>();
    t->frames = 1; t->mips = 11; t->size = SIZE;
    t->data.resize((size_t)t->mips * SIZE);
    for (int mip = 0; mip < 8; ++mip)
        for (int i = 0; i < SIZE; ++i)
            t->data[(size_t)mip * SIZE + i] = 0.8f * std::sin(16 * M_PI * i / SIZE);
    auto params = defaultDrumParams();
    params[dpid(0, DP_OSCA_TABLE)] = 0;
    params[dpid(0, DP_OSCA_DETUNE)] = 0;
    params[dpid(0, DP_OSCB_LEVEL)] = 0;
    params[dpid(0, DP_NOISE_LEVEL)] = 0;
    params[dpid(0, DP_RING_MIX)] = 0;
    params[dpid(0, DP_FLT_ON)] = 0;
    params[dpid(0, DP_PENV_AMT)] = 0;
    params[dpid(0, DP_AENV_ATT)] = 0;
    params[dpid(0, DP_AENV_HOLD)] = 10;
    auto tune = [](double freq) { return (float)(69 + 12 * std::log2(freq / 440.0) - DR_BASE_NOTE); };
    for (double freq : {2700.0, 2999.0, 3010.0, 3500.0, 5000.0}) {
        auto _de5 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de5; e.prepare(48000); e.setTables({t});
        params[dpid(0, DP_OSCA_TUNE)] = tune(freq);
        e.setParams(params); e.trigger(0, 1);
        const auto out = renderMain(e, 4096);
        check(finite(out) && (freq < 2800 ? rms(out) > 0.01 : peak(out) < 1e-7),
              "mip transition excludes harmonic eight before Nyquist", std::to_string(freq));
    }
    // Rapid up/down ramps through several mips retain phase continuity and
    // recover the safe fine table on the downward return.
    auto _de6 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de6; e.prepare(48000); e.setTables({t});
    params[dpid(0, DP_OSCA_TUNE)] = tune(2700);
    e.setParams(params); e.trigger(0, 1);
    auto before = renderMain(e, 1024);
    e.setParam(dpid(0, DP_OSCA_TUNE), tune(5000));
    auto up = renderMain(e, 512);
    e.setParam(dpid(0, DP_OSCA_TUNE), tune(2700));
    auto down = renderMain(e, 1024);
    check(finite(up) && finite(down) && rms(down, 128) > 0.01
              && rms(up, 128) < 0.001 && peak(up) < 0.3,
          "fast mip sweeps are bounded and recover the finer table");
}

static void checkDrumLongDelayGate() {
    for (bool group : {false, true}) {
        DrumFx fx; fx.prepare(48000);
        auto params = defaultDrumParams();
        auto id = [group](int field) { return group ? dgfx(field) : dpid(0, field); };
        for (int field : {DP_FXCOMP_ON, DP_FXDRIVE_ON, DP_FXCHORUS_ON, DP_FXREVERB_ON})
            params[id(field)] = 0;
        params[id(DP_FXDELAY_ON)] = 1;
        params[id(DP_FXDELAY_TIME)] = 0.9f;
        params[id(DP_FXDELAY_FB)] = 0.8f;
        params[id(DP_FXDELAY_MIX)] = 0.8f;
        auto set = [&] { if (group) fx.setGroupParams(params); else fx.setParams(params, 0); };
        set(); fx.reset(); // settle the time before exciting the line
        std::vector<float> L(48000 * 3), R(L.size());
        for (int i = 0; i < 2400; ++i)
            L[i] = R[i] = 0.3f * std::sin(2 * M_PI * 1000 * i / 48000);
        bool prematurelyIdle = false;
        for (int i = 0; i < (int)L.size(); i += 128) {
            fx.process(L.data() + i, R.data() + i, std::min(128, (int)L.size() - i));
            if (i < 43200) prematurelyIdle |= fx.isIdle();
        }
        check(!prematurelyIdle && rms(slice(L, 43200, 46000)) > 0.01
                  && rms(slice(R, 86400, 89200)) > 0.001,
              "900 ms delay survives quiet gap and ping-pong feedback", group ? "group" : "pad");
        // Feedback eventually decays, so the optimization still engages.
        float zeroL[128]{}, zeroR[128]{};
        for (int i = 0; i < 48000 * 60 && !fx.isIdle(); i += 128) {
            std::fill_n(zeroL, 128, 0); std::fill_n(zeroR, 128, 0);
            fx.process(zeroL, zeroR, 128);
        }
        check(fx.isIdle(), "delay chain eventually gates after repeats decay", group ? "group" : "pad");
    }
}

// Finding K1: a pitched-up one-shot must not fold energy back below 16 kHz.
// The pad's sample layer (envelope held flat, device FX off) is compared with
// an ideal band-limited resampler of the source PCM (Kaiser sinc, 32 zero
// crossings per side, cutoff 0.4375 of the output rate) times the same linear
// envelope. Per-bin least-squares gain removes the chain's own linear response,
// so what remains is energy uncorrelated with the ideal signal: alias.
static double besselI0(double x) {
    double sum = 1, term = 1;
    for (int k = 1; k < 80; ++k) {
        term *= (x / (2 * k)) * (x / (2 * k));
        sum += term;
        if (term < 1e-18 * sum) break;
    }
    return sum;
}
static std::vector<float> idealOneShot(const DrumOneShot& s, double semis, double sr, int n, int* validLen) {
    const int last = s.length - 1;
    const double ast = ((double)s.sampleRate / sr) * std::pow(2.0, semis / 12.0);
    const double fc = std::min(0.5, 0.4375 / ast), beta = 9.0;
    const int zc = 32;
    const double half = zc / (2 * fc), norm = besselI0(beta);
    std::vector<float> y((size_t)n, 0.0f);
    int valid = 0;
    for (int m = 0; m < n; ++m) {
        const double pos = m * ast;
        if (pos > last) break;
        valid = m + 1;
        double acc = 0, ws = 0;
        for (int k = (int)std::ceil(pos - half); k <= (int)std::floor(pos + half); ++k) {
            const double x = (k - pos) * 2 * fc, r = x / zc;
            if (std::fabs(r) >= 1) continue;
            const double g = (x == 0 ? 1.0 : std::sin(M_PI * x) / (M_PI * x)) *
                             besselI0(beta * std::sqrt(1 - r * r)) / norm;
            acc += g * s.data[std::max(0, std::min(last, k))];
            ws += g;
        }
        y[(size_t)m] = (float)(acc / ws / 32768.0);
    }
    *validLen = valid;
    return y;
}
// Worst band energy (250 Hz..16 kHz) and the 250 Hz..1 kHz band of the
// gain-compensated residual, both in dB re the reference's total energy.
static void aliasBandsDb(const std::vector<float>& x, const std::vector<float>& ref, double sr,
                         double& worst, double& low) {
    const int N = 1024, SB = 2, NS = N / 2 / SB;
    static const double E[] = {250, 1000, 2000, 4000, 8000, 12000, 16000};
    std::vector<double> xrR(NS, 0), xrI(NS, 0), rr(NS, 0), xx(NS, 0);
    double total = 1e-30;
    const size_t L = std::min(x.size(), ref.size());
    for (size_t s = 256; s + N <= L - 256; s += N / 2) {
        std::vector<double> a(N), ai(N, 0), b(N), bi(N, 0);
        for (int i = 0; i < N; ++i) {
            const double w = 0.5 - 0.5 * std::cos(2 * M_PI * i / (N - 1));
            a[i] = x[s + i] * w;
            b[i] = ref[s + i] * w;
        }
        fft(a.data(), ai.data(), N, false);
        fft(b.data(), bi.data(), N, false);
        for (int k = 1; k < N / 2; ++k) {
            const int q = k / SB;
            xrR[q] += a[k] * b[k] + ai[k] * bi[k];
            xrI[q] += ai[k] * b[k] - a[k] * bi[k];
            rr[q] += b[k] * b[k] + bi[k] * bi[k];
            xx[q] += a[k] * a[k] + ai[k] * ai[k];
            total += b[k] * b[k] + bi[k] * bi[k];
        }
    }
    double band[6] = {0, 0, 0, 0, 0, 0};
    for (int q = 0; q < NS; ++q) {
        const double f = (q * SB + SB / 2) * sr / N;
        const double res = std::max(0.0, xx[q] - (xrR[q] * xrR[q] + xrI[q] * xrI[q]) / std::max(rr[q], 1e-30));
        for (int k = 0; k < 6; ++k)
            if (f >= E[k] && f < E[k + 1]) band[k] += res;
    }
    worst = -999;
    for (int k = 0; k < 6; ++k) worst = std::max(worst, 10 * std::log10(std::max(band[k], 1e-30) / total));
    low = 10 * std::log10(std::max(band[0], 1e-30) / total);
}
static void checkDrumSampleAlias() {
    const auto& bank = drumOneShots();
    const int idx = 2;   // 808CH: a bright closed hat, the worst fold-back case
    check(bank.size() > (size_t)idx && std::string(bank[(size_t)idx].name) == "808CH",
          "one-shot 2 is the 808CH hat");
    for (double sr : {44100.0, 48000.0}) {
        for (double semis : {7.0, 12.0}) {
            auto p = defaultDrumParams();
            auto S = [&](int f, float v) { p[(size_t)dpid(0, f)] = v; };
            S(DP_OSCA_LEVEL, 0); S(DP_NOISE_LEVEL, 0); S(DP_RING_MIX, 0); S(DP_FLT_ON, 0);
            S(DP_PENV_AMT, 0); S(DP_OSCB_TABLE, (float)idx); S(DP_OSCB_POS, 0);
            S(DP_OSCB_TUNE, (float)semis); S(DP_OSCB_FINE, 0); S(DP_OSCB_LEVEL, 1);
            S(DP_OSCB_DETUNE, 1); S(DP_OSCB_PHASE, 0); S(DP_LVL, 1);
            S(DP_AENV_ATT, 0); S(DP_AENV_HOLD, 0.25f); S(DP_AENV_DEC, 4.0f); S(DP_AENV_CURVE, 0);
            for (int s = 0; s < 4; ++s) S(DP_MOD1_SRC + 3 * s, 0);
            for (int f : {DP_FXDRIVE_ON, DP_FXCOMP_ON, DP_FXCHORUS_ON, DP_FXDELAY_ON,
                          DP_FXREVERB_ON, DP_FXOTT_ON}) {
                S(f, 0);
                p[(size_t)dgfx(f)] = 0;
            }
            auto _de7 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de7;
            e.prepare(sr);
            e.setTables(allTables());
            e.setParams(p);
            e.trigger(0, 1.0f);
            const int n = (int)(sr * 0.3);
            const auto out = renderMain(e, n);
            int valid = 0;
            auto ref = idealOneShot(bank[(size_t)idx], semis, sr, n, &valid);
            for (int m = 0; m < n; ++m) {   // the same linear envelope, hold then ramp
                const double td = m - 1.0 - 0.25 * sr;
                ref[(size_t)m] *= (float)(m < 1 ? m : (td < 0 ? 1.0 : 1.0 - td / (4.0 * sr)));
            }
            const int cap = std::min(valid, n);
            double worst = 0, low = 0;
            aliasBandsDb(std::vector<float>(out.begin(), out.begin() + cap),
                         std::vector<float>(ref.begin(), ref.begin() + cap), sr, worst, low);
            const std::string tag = std::to_string((int)sr) + " Hz +" + std::to_string((int)semis) + " st";
            check(worst < -65.0, "808CH " + tag + " alias below -65 dB, 250 Hz-16 kHz", std::to_string(worst));
            check(low < -65.0, "808CH " + tag + " alias below -65 dB, 250 Hz-1 kHz", std::to_string(low));
        }
    }
}

int main() {
    checkDrumSampleAlias();
    checkDriveOversampling();
    checkDrumTableLifetime();
    checkDrumMipSafety();
    checkDrumLongDelayGate();
    check(instrumentEqChecks<fable::DrumFx>([](auto& fx, double sr, bool on, float gain) {
        auto p = fable::defaultDrumParams();
        for (const auto& d : fable::drumParamInfo())
            if (d.pid.find("fx.") != std::string::npos && d.pid.size() >= 3 && d.pid.substr(d.pid.size() - 3) == ".on")
                p[(size_t)d.id] = 0;
        const int base = fable::dpid(7, 0);
        p[(size_t)(base + fable::DP_FXEQ_ON)] = on ? 1.f : 0.f;
        p[(size_t)(base + fable::DP_FXEQ_MID)] = gain;
        p[(size_t)(base + fable::DP_FXEQ_MFREQ)] = 1000;
        fx.prepare(sr);
        fx.setParams(p, 7);
    }), "four-band EQ: neutral/bypass, +/-6 dB response and stereo isolation at three sample rates");
    using namespace fable;
    // Silence unused-helper warnings until later tasks use them. Explicit
    // function-pointer casts: newer glibc exposes a global ::finite, which
    // makes a bare `(void)finite` ambiguous.
    (void)static_cast<bool (*)(const std::vector<float>&)>(&finite);
    (void)static_cast<double (*)(const std::vector<float>&, int)>(&rms);
    (void)static_cast<float (*)(const std::vector<float>&)>(&peak);

    printf("\n== 1. DrumParams ==\n");
    check(DPAD_NFIELDS == 126, "126 per-pad fields including dynamics, drive, Lab and side-chain controls");
    check(DR_NUM_PARAMS == DR_NPADS * DPAD_NFIELDS + 3 + (DPAD_NFIELDS - DP_FXDRIVE_ON),
          "per-pad params plus transport and group-strip globals");
    const auto& info = drumParamInfo();
    check((int)info.size() == DR_NUM_PARAMS, "info covers all params");
    check(info[dpid(0, DP_OSCA_TABLE)].pid == "pad0.oscA.table", "pad0 table pid");
    check(info[dpid(3, DP_FLT_CUT)].pid == "pad3.flt.cut", "pad3 cut pid");
    check(info[DG_SEQ_BPM].pid == "seq.bpm", "bpm pid");
    check(info[dpid(0, DP_FXREVERB_MIX)].pid == "pad0.fx.reverb.mix", "pad FX pid");
    check(info[dpid(15, DP_FXDELAY_MIX)].pid == "pad15.fx.delay.mix", "last pad FX namespace");
    check(info[dgfx(DP_FXDELAY_MIX)].pid == "fx.delay.mix", "group-strip FX pid");
    auto d = defaultDrumParams();
    check(d[DG_SEQ_BPM] == 126.0f, "bpm default 126");
    check(d[dpid(5, DP_OSCA_LEVEL)] == 0.75f && d[dpid(5, DP_OSCB_LEVEL)] == 0.0f, "osc level defaults");
    check(d[dpid(0, DP_AENV_DEC)] == 0.24f && d[dpid(0, DP_LVL)] == 0.8f, "env/lvl defaults");
    check(d[dpid(0, DP_FXCOMP_ON)] == 1.0f && d[dpid(0, DP_FXREVERB_ON)] == 1.0f, "comp+reverb default on");
    check(d[dgfx(DP_FXOTT_ON)] == 1.0f && d[dgfx(DP_FXCOMP_ON)] == 1.0f
          && d[dgfx(DP_FXDRIVE_ON)] == 1.0f && d[dgfx(DP_FXREVERB_ON)] == 0.0f,
          "group strip starts with OTT, comp and soft drive");
    check(drumIdFromString("pad15.out") == dpid(15, DP_OUT), "idFromString");
    check(legacyDrumFxField("fx.delay.mix") == DP_FXDELAY_MIX, "legacy FX migration lookup");
    check(drumIdFromString("nope") == -1, "unknown id -> -1");
    // log-curve mapping identical to web: flt.cut min 20 max 20000, norm 0.5 -> sqrt(20*20000)
    const auto& cut = info[dpid(0, DP_FLT_CUT)];
    check(std::abs(normToValue(cut, 0.5f) - std::sqrt(20.0f * 20000.0f)) < 1.0f, "log curve midpoint");

    printf("\n== 2. Drum tables ==\n");
    auto dt = generateDrumTables();
    check(dt.size() == 4, "4 drum tables");
    check(generateSampledDrumTables().size() == 5, "5 sampled drum tables");
    check(drumOneShots().size() == 52 && drumOneShots()[0].length == 22051
          && drumOneShots()[4].length == 110251
          && std::string(drumOneShots()[5].name) == "808BD"
          && std::string(drumOneShots()[15].name) == "808HT"
          && std::string(drumOneShots()[16].name) == "UZU BD1"
          && std::string(drumOneShots()[31].name) == "UZU MOD"
          && std::string(drumOneShots()[32].name) == "CC0 IMPACT KICK"
          && std::string(drumOneShots()[40].name) == "CC0 IMPACT CY"
          && std::string(drumOneShots()[41].name) == "CC0 BOUNCE KICK 1"
          && std::string(drumOneShots()[51].name) == "CC0 BOUNCE CY",
          "52 raw one-shots preserve 808/UZU order and append both CC0 banks");
    check(allTables().size() == 15, "15 tables total (4 drum + 6 synth + 5 sampled)");
    check(dt[0].name == "THUD" && dt[1].name == "CRACK" && dt[2].name == "TINE" && dt[3].name == "GRIT", "names/order");
    // Web-reference overall peaks (vitest run of src/drum/engine/drumtables.ts):
    // buildUserTable normalizes each frame's mip 0 to 0.92; coarser mips share
    // that frame scale, so band-truncation overshoot can exceed 0.92.
    const float kWebPeaks[] = { 1.073356f, 0.922846f, 0.941088f, 1.245046f };
    for (int ti = 0; ti < (int)dt.size(); ti++) {
        auto& t = dt[ti];
        check(t.frames == FRAMES && t.size == SIZE && t.mips == MIPS, t.name + " geometry");
        check(finite(t.data) && (int)t.data.size() == t.frames * t.mips * t.size, t.name + " data valid");
        float pk0 = 0;  // peak over mip-0 slices only — the normalization target
        for (int f = 0; f < t.frames; f++)
            for (int i = 0; i < t.size; i++)
                pk0 = std::max(pk0, std::abs(t.data[(f * t.mips + 0) * t.size + i]));
        check(std::abs(pk0 - 0.92f) < 1e-4f, t.name + " mip0 normalized to 0.92", std::to_string(pk0));
        float pk = peak(t.data);
        check(std::abs(pk - kWebPeaks[ti]) < 2e-3f, t.name + " overall peak matches web", std::to_string(pk));
    }

    printf("\n== 3. DrumEngine voice path ==\n");
    {
        auto _de8 = std::make_unique<DrumEngine>(); DrumEngine& eng = *_de8; eng.prepare(48000);
        eng.setTables(allTables());

        // silence without a trigger
        check(rms(renderMain(eng, 24000)) < 1e-6, "silent before trigger");

        // trigger produces audio; hit flags + viz publish
        eng.selectPad(0);
        eng.trigger(0, 1.0f);
        check(eng.consumeHits() == 1u, "hit flag set for pad 0");
        check(eng.consumeHits() == 0u, "hit flags consumed");
        auto head = renderMain(eng, 4800);
        check(finite(head) && rms(head) > 1e-4, "pad 0 trigger produces audio",
              "rms=" + std::to_string(rms(head)));
        check(eng.vizEnv > 0.0f && eng.vizA >= 0.0f, "viz publishes active pad",
              "env=" + std::to_string(eng.vizEnv) + " a=" + std::to_string(eng.vizA));

        // OSC B's stable parameter slots now drive the raw sample player.
        eng.panic();
        eng.setParam(dpid(0, DP_OSCA_LEVEL), 0.0f);
        eng.setParam(dpid(0, DP_OSCB_TABLE), 3.0f); // 808OH
        eng.setParam(dpid(0, DP_OSCB_LEVEL), 1.0f);
        eng.setParam(dpid(0, DP_AENV_DEC), 1.0f);
        eng.trigger(0, 1.0f);
        auto sampled = renderMain(eng, 12000);
        check(finite(sampled) && rms(sampled) > 1e-4 && eng.vizB >= 0.0f,
              "sample player is audible, finite, and publishes playhead",
              "rms=" + std::to_string(rms(sampled)));
        eng.setParam(dpid(0, DP_OSCB_LEVEL), 0.0f);
        eng.panic(); eng.trigger(0, 1.0f);
        check(rms(renderMain(eng, 2400)) < 1e-8, "sample level zero is an exact bypass");

        // Restore the default pad before the remaining oscillator checks.
        eng.setParams(defaultDrumParams());

        // accent louder than plain (v2l default 0.6)
        eng.panic(); eng.trigger(1, DR_PLAIN_VEL);  double rp = rms(renderMain(eng, 12000));
        eng.panic(); eng.trigger(1, DR_ACCENT_VEL); double ra = rms(renderMain(eng, 12000));
        check(ra > rp * 1.05, "accent > plain", std::to_string(ra) + " vs " + std::to_string(rp));

        // amp env: one-shot AHD decays to silence (default dec 0.24 s)
        eng.panic(); eng.trigger(0, 1.0f); renderMain(eng, 48000);
        check(rms(renderMain(eng, 48000)) < 1e-5, "voice ends after AHD");

        // pitch env: +24 st -> higher zero-crossing rate early vs late
        eng.setParam(dpid(2, DP_PENV_AMT), 24.0f);
        eng.setParam(dpid(2, DP_PENV_DEC), 0.2f);
        eng.setParam(dpid(2, DP_AENV_DEC), 2.0f);
        eng.panic(); eng.trigger(2, 1.0f);
        auto pev = renderMain(eng, 16000);
        int early = crossings(pev, 0, 2400), late = crossings(pev, 12000, 14400);
        check(early * 2 > late * 3, "pitch env raises early pitch",
              std::to_string(early) + " vs " + std::to_string(late));

        // filter: LP at 100 Hz kills a +24 st osc
        eng.setParam(dpid(3, DP_OSCA_TUNE), 24.0f);
        eng.panic(); eng.trigger(3, 1.0f); double rOff = rms(renderMain(eng, 12000));
        eng.setParam(dpid(3, DP_FLT_ON), 1.0f);
        eng.setParam(dpid(3, DP_FLT_CUT), 100.0f);
        eng.panic(); eng.trigger(3, 1.0f); double rOn = rms(renderMain(eng, 12000));
        check(rOn < rOff * 0.5 && rOff > 1e-4, "LP 100 Hz attenuates",
              std::to_string(rOn) + " vs " + std::to_string(rOff));

        // mod matrix: MOD ENV -> CUTOFF (amt -1 = -5 octaves) changes the output
        eng.setParam(dpid(6, DP_FLT_ON), 1.0f);
        eng.setParam(dpid(6, DP_FLT_CUT), 2000.0f);
        eng.setParam(dpid(6, DP_MOD1_SRC), 1.0f);   // MOD ENV
        eng.setParam(dpid(6, DP_MOD1_DST), 4.0f);   // CUTOFF
        eng.panic(); eng.trigger(6, 1.0f); auto m0 = renderMain(eng, 12000);
        eng.setParam(dpid(6, DP_MOD1_AMT), -1.0f);
        eng.panic(); eng.trigger(6, 1.0f); auto m1 = renderMain(eng, 12000);
        double dsum = 0;
        for (int i = 0; i < 12000; i++) { double d = (double)m0[i] - m1[i]; dsum += d * d; }
        check(std::sqrt(dsum / 12000) > 1e-4, "mod env -> cutoff moves filter",
              std::to_string(std::sqrt(dsum / 12000)));

        // fixed-Hz ring carrier creates a substantially different, finite
        // sideband spectrum while the default MIX=0 path remains dry.
        auto _de1a = std::make_unique<DrumEngine>(), _de1b = std::make_unique<DrumEngine>(); DrumEngine &dryRing = *_de1a, &wetRing = *_de1b;
        dryRing.prepare(48000); wetRing.prepare(48000);
        dryRing.setTables(allTables()); wetRing.setTables(allTables());
        wetRing.setParam(dpid(0, DP_RING_FREQ), 731.0f);
        wetRing.setParam(dpid(0, DP_RING_MIX), 1.0f);
        dryRing.trigger(0, 1.0f); wetRing.trigger(0, 1.0f);
        auto dryMetal = renderMain(dryRing, 12000);
        auto wetMetal = renderMain(wetRing, 12000);
        double ringDelta = 0;
        for (int i = 0; i < 12000; ++i)
            ringDelta += std::abs((double)dryMetal[(size_t)i] - wetMetal[(size_t)i]);
        check(finite(wetMetal) && peak(wetMetal) < 2.0f && ringDelta / 12000 > 0.005,
              "ring mod creates finite metallic sidebands", std::to_string(ringDelta / 12000));

        // choke: pads 4+5 in group 1; triggering 5 silences 4's long tail
        eng.panic();
        eng.setParam(dpid(4, DP_CHOKE), 1.0f); eng.setParam(dpid(5, DP_CHOKE), 1.0f);
        eng.setParam(dpid(4, DP_AENV_DEC), 2.0f);
        eng.trigger(4, 1.0f); renderMain(eng, 4800);
        eng.trigger(5, 1.0f);
        eng.setParam(dpid(5, DP_OSCA_LEVEL), 0.0f);   // mute 5 so we only hear 4's tail
        auto tail = renderMain(eng, 4800);
        check(rms(tail, 2400) < 1e-4, "choke silences group peer",
              std::to_string(rms(tail, 2400)));
    }
    {
        // determinism: two identical engines produce identical output (seeded Rng)
        auto _de2a = std::make_unique<DrumEngine>(), _de2b = std::make_unique<DrumEngine>(); DrumEngine &e1 = *_de2a, &e2 = *_de2b; e1.prepare(48000); e2.prepare(48000);
        e1.setTables(allTables()); e2.setTables(allTables());
        e1.trigger(0, 1); e2.trigger(0, 1);
        auto o1 = renderMain(e1, 12000), o2 = renderMain(e2, 12000);
        bool same = true;
        for (int i = 0; i < 12000; i++) if (o1[i] != o2[i]) { same = false; break; }
        check(same, "deterministic render (seeded RNG)");
    }
    {
        // NaN/denormal scan: all 16 pads at once, 2 s, every bus finite + bounded
        auto _de9 = std::make_unique<DrumEngine>(); DrumEngine& ne = *_de9; ne.prepare(48000); ne.setTables(allTables());
        for (int i = 0; i < DR_NPADS; i++) ne.trigger(i, 1.0f);
        check(ne.consumeHits() == 0xFFFFu, "all 16 hit flags set");
        auto bufs = renderBuses(ne, 96000);
        bool ok = true; float pk = 0;
        for (auto& b : bufs) { ok = ok && finite(b); pk = std::max(pk, peak(b)); }
        check(ok && pk < 4.0f, "16-pad render finite + bounded", "peak=" + std::to_string(pk));
    }
    {
        // anti-aliasing: GRIT (worst case) at +24 st, no filter/noise -> mips wired
        auto _de10 = std::make_unique<DrumEngine>(); DrumEngine& ae = *_de10; ae.prepare(48000); ae.setTables(allTables());
        ae.setParam(dpid(0, DP_OSCA_TABLE), 3.0f);    // GRIT
        ae.setParam(dpid(0, DP_OSCA_TUNE), 24.0f);
        ae.setParam(dpid(0, DP_OSCA_DETUNE), 0.0f);
        ae.setParam(dpid(0, DP_AENV_DEC), 4.0f);      // long tail for a clean FFT
        ae.setParam(dpid(0, DP_AENV_CURVE), 0.0f);
        ae.trigger(0, 1.0f);
        auto ab = renderMain(ae, 48000);
        double f0 = 440.0 * std::pow(2.0, (60 + 24 - 69) / 12.0);
        double fdb = aliasFloorDb(ab.data() + 4800, 32768, 48000, f0);
        // -85 dB, the same bound the WT-1 check holds. The -55 dB it used to
        // assert was set for the leakage-limited metric above; with the window
        // and mask fixed this measures -102.8 dB, so the margin is ~18 dB.
        check(fdb < -85.0, "GRIT +24st alias floor < -85 dB", std::to_string(fdb) + " dB");
    }
    {
        // Pad inserts and the post-mix group strip are independent. A pad's
        // drive changes only its own voice; `fx.drive` follows the summed bus.
        auto clean = defaultDrumParams();
        for (int field = DP_FXDRIVE_ON; field < DPAD_NFIELDS; ++field)
            clean[(size_t)dgfx(field)] = defaultDrumParams()[(size_t)dgfx(field)];
        clean[(size_t)dgfx(DP_FXDRIVE_ON)] = 0;
        clean[(size_t)dgfx(DP_FXCOMP_ON)] = 0;
        clean[(size_t)dgfx(DP_FXCHORUS_ON)] = 0;
        clean[(size_t)dgfx(DP_FXDELAY_ON)] = 0;
        clean[(size_t)dgfx(DP_FXREVERB_ON)] = 0;
        clean[(size_t)dgfx(DP_FXOTT_ON)] = 0;
        auto silentPadFx = clean;
        silentPadFx[(size_t)dpid(1, DP_FXDRIVE_ON)] = 1;
        silentPadFx[(size_t)dpid(1, DP_FXDRIVE_AMT)] = 1;
        auto selectedPadFx = clean;
        selectedPadFx[(size_t)dpid(0, DP_FXDRIVE_ON)] = 1;
        selectedPadFx[(size_t)dpid(0, DP_FXDRIVE_AMT)] = 1;
        auto activeGroupFx = clean;
        activeGroupFx[(size_t)dgfx(DP_FXDRIVE_ON)] = 1;
        activeGroupFx[(size_t)dgfx(DP_FXDRIVE_AMT)] = 1;

        auto run = [&](const DrumParamArray& params) {
            auto _de11 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de11; e.prepare(48000); e.enablePadFx(true);
            e.setTables(allTables()); e.setParams(params); e.trigger(0, 1.0f);
            return renderMain(e, 4096);
        };
        const auto a = run(clean), b = run(silentPadFx), c = run(selectedPadFx), d = run(activeGroupFx);
        double unrelatedDiff = 0, padDiff = 0, groupDiff = 0;
        for (size_t i = 0; i < a.size(); ++i) {
            unrelatedDiff += std::abs((double)a[i] - b[i]);
            padDiff += std::abs((double)a[i] - c[i]);
            groupDiff += std::abs((double)a[i] - d[i]);
        }
        check(unrelatedDiff < 1e-9 && padDiff > 0.1 && groupDiff > 0.1,
              "pad inserts and group strip remain independent",
              "other=" + std::to_string(unrelatedDiff) + " pad=" + std::to_string(padDiff)
                + " group=" + std::to_string(groupDiff));
    }

    {
        auto clean = defaultDrumParams();
        for (int pad = -1; pad < DR_NPADS; ++pad)
            for (int field : { DP_FXCOMP_ON, DP_FXOTT_ON, DP_FXDRIVE_ON, DP_FXCHORUS_ON, DP_FXDELAY_ON, DP_FXREVERB_ON })
                clean[(size_t)(pad < 0 ? dgfx(field) : dpid(pad, field))] = 0;
        const auto run = [&](const DrumParamArray& params) {
            auto _de12 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de12; e.prepare(48000); e.enablePadFx(true);
            e.setTables(allTables()); e.setParams(params); e.trigger(0, 0.4f);
            return renderMain(e, 8192);
        };
        const auto dry = run(clean);
        for (int field : { DP_FXCRUSH_ON, DP_FXRESO_ON, DP_FXSHIFT_ON, DP_FXSPRAY_ON }) {
            auto selected = clean, other = clean, group = clean;
            selected[(size_t)dpid(0, field)] = 1;
            other[(size_t)dpid(1, field)] = 1;
            group[(size_t)dgfx(field)] = 1;
            const auto wet = run(selected), untouched = run(other), summed = run(group);
            double diff = 0, otherDiff = 0, groupDiff = 0; bool finite = true;
            for (size_t i = 0; i < dry.size(); ++i) {
                diff += std::abs((double)dry[i] - wet[i]);
                otherDiff += std::abs((double)dry[i] - untouched[i]);
                groupDiff += std::abs((double)dry[i] - summed[i]);
                finite = finite && std::isfinite(wet[i]) && std::abs(wet[i]) <= 0.891251f;
            }
            check(diff > 0.01 && otherDiff < 1e-9 && groupDiff > 0.01 && finite,
                  "Lab insert changes its pad and group independently: " + std::to_string(field),
                  "pad=" + std::to_string(diff) + " other=" + std::to_string(otherDiff)
                    + " group=" + std::to_string(groupDiff) + " finite=" + std::to_string(finite));
        }
    }

    printf("\n== 4. Sequencer ==\n");
    {
        // timing: bpm 120 @ 48k -> 6000-sample steps; pad0 on steps 0 (accent) and 4
        auto _de13 = std::make_unique<DrumEngine>(); DrumEngine& se = *_de13; se.prepare(48000); se.setTables(allTables());
        std::vector<uint8_t> pats(DR_NPATTERNS * DR_NPADS * DR_STEPS, 0);
        auto pidx = [](int pat, int padI, int step) {
            return pat * DR_NPADS * DR_STEPS + padI * DR_STEPS + step;
        };
        pats[pidx(0, 0, 0)] = 2;
        pats[pidx(0, 0, 4)] = 1;
        se.setPatterns(pats.data(), (int)pats.size());
        se.setParam(DG_SEQ_BPM, 120.0f);
        se.setParam(DG_MASTER_SWING, 0.0f);
        se.setParam(dpid(0, DP_AENV_DEC), 0.02f);   // short blips -> measurable onsets
        se.setParam(dpid(1, DP_AENV_DEC), 0.02f);
        check(!se.isPlaying() && se.currentStep() == -1, "stopped by default");
        se.play();
        check(se.isPlaying(), "isPlaying after play()");
        auto sout = renderMain(se, 48000);
        auto on = onsets(sout);
        check(on.size() == 2 && near(on[0], 0, 64) && near(on[1], 24000, 64),
              "bpm 120: onsets at steps 0 and 4", onsetsStr(on));
        check(se.currentStep() == 7, "currentStep after 8 steps",
              std::to_string(se.currentStep()));

        // swing 1 delays odd steps by 0.667 * 6000: pad on step 1 fires at 6000+4002
        std::fill(pats.begin(), pats.end(), 0);
        pats[pidx(0, 0, 1)] = 1;
        se.setPatterns(pats.data(), (int)pats.size());
        se.setParam(DG_MASTER_SWING, 1.0f);
        se.play();
        sout = renderMain(se, 18000);
        on = onsets(sout);
        check(on.size() == 1 && near(on[0], 10002, 64),
              "swing 1 delays odd step by 0.667*dur", onsetsStr(on));

        // chain [0,1]: bar 1 = empty pattern A, bar 2 = pattern B (pad1 step 0)
        std::fill(pats.begin(), pats.end(), 0);
        pats[pidx(1, 1, 0)] = 2;
        se.setPatterns(pats.data(), (int)pats.size());
        se.setParam(DG_MASTER_SWING, 0.0f);
        const int chainAB[2] = { 0, 1 };
        se.setChain(chainAB, 2);
        se.play();
        check(se.currentPattern() == 0, "chain starts at pattern A");
        sout = renderMain(se, 16 * 6000 + 12000);
        on = onsets(sout);
        check(on.size() == 1 && near(on[0], 96000, 64),
              "chain advances to pattern B in bar 2", onsetsStr(on));
        check(se.currentPattern() == 1, "currentPattern reports chain[1]");

        // stop(): no further steps fire; step query resets
        se.stop();
        check(!se.isPlaying() && se.currentStep() == -1, "stop resets step to -1");
        check(rms(renderMain(se, 24000)) < 1e-6, "silent after stop");

        // bpm override 240 (beyond the 60..200 param clamp) -> 3000-sample steps
        std::fill(pats.begin(), pats.end(), 0);
        pats[pidx(0, 0, 0)] = 2;
        pats[pidx(0, 0, 4)] = 1;
        se.setPatterns(pats.data(), (int)pats.size());
        const int chainA[1] = { 0 };
        se.setChain(chainA, 1);
        se.setBpmOverride(240.0);
        se.play();
        sout = renderMain(se, 24000);
        on = onsets(sout);
        check(on.size() == 2 && near(on[0], 0, 64) && near(on[1], 12000, 64),
              "bpm override 240 halves the step", onsetsStr(on));

        // clearing the override (<= 0) restores DG_SEQ_BPM timing
        se.setBpmOverride(0.0);
        se.play();
        sout = renderMain(se, 48000);
        on = onsets(sout);
        check(on.size() == 2 && near(on[1], 24000, 64),
              "override <= 0 restores param bpm", onsetsStr(on));
        se.stop();
    }
    {
        auto _de14 = std::make_unique<DrumEngine>(); DrumEngine& pe = *_de14; pe.prepare(48000); pe.setTables(allTables());
        std::vector<uint8_t> pats(1024, 0); pats[1] = 1;
        pe.setPatterns(pats.data(), (int)pats.size()); pe.setParam(DG_SEQ_BPM, 120);
        pe.play(); renderMain(pe, 7040); check(pe.consumeHits() == 1, "ordinary slot fires before swing edit");
        pe.setParam(DG_MASTER_SWING, 1);
        DrumRhythm rhythm; rhythm.lanes[0].enabled = true; rhythm.lanes[0].steps = 15;
        pe.setDrumRhythm(&rhythm); renderMain(pe, 4000);
        check(pe.consumeHits() == 0, "enabling GRID after swing edit cannot replay a fired ordinary slot");
        rhythm.lanes[0].steps = 14; pe.setDrumRhythm(&rhythm); renderMain(pe, 200);
        check(pe.consumeHits() == 0, "GRID step-count edits retain the next event cursor");
    }
    {
        auto run = [&](bool poly) {
            auto _de15 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de15; e.prepare(48000); e.setTables(allTables()); e.setParam(DG_SEQ_BPM, 120);
            e.setParam(dpid(0, DP_CHOKE), 1); e.setParam(dpid(1, DP_CHOKE), 1);
            std::vector<uint8_t> pats(1024, 0); pats[0] = 1; pats[16] = 1;
            e.setPatterns(pats.data(), (int)pats.size());
            DrumRhythm rhythm; rhythm.lanes[0].enabled = true; rhythm.lanes[0].steps = 3;
            rhythm.lanes[0].mode = DrumRhythmMode::fit;
            if (poly) e.setDrumRhythm(&rhythm);
            e.play(); return renderMain(e, 512);
        };
        check(run(false) == run(true), "coincident POLY and ordinary choke hits match ascending pad order");
    }
    {
        auto _de16 = std::make_unique<DrumEngine>(); DrumEngine& micro = *_de16; micro.prepare(48000); micro.setTables(allTables());
        std::vector<uint8_t> pats(1024, 0); pats[1] = 1; pats[256] = 1;
        micro.setPatterns(pats.data(), (int)pats.size()); const int chain[] = {0, 1}; micro.setChain(chain, 2);
        micro.setParam(DG_SEQ_BPM, 120); micro.setParam(DG_MASTER_SWING, 0);
        DrumRhythm rhythm; auto& lane = rhythm.lanes[0]; lane.micro = true; lane.delayMs = 10;
        lane.stepDelayMs[1] = 15; lane.stepDelayMs[16] = -50;
        micro.setDrumRhythm(&rhythm); micro.play();
        const auto before = renderMain(micro, 7200);
        check(micro.consumeHits() == 0 && finite(before), "micro engine does not fire a delayed hit on the grid");
        renderMain(micro, 1); check(micro.consumeHits() == 1, "micro engine fires combined +25 ms offset at sample 7200");
        renderMain(micro, 94080 - 7201); check(micro.consumeHits() == 0, "micro engine waits for early next-bar hit");
        renderMain(micro, 1); check(micro.consumeHits() == 1, "micro engine anticipates next bar at sample 94080");
    }
    {
        // A byte-only sequence update must not rewind an active POLY clock.
        auto _de17 = std::make_unique<DrumEngine>(); DrumEngine& pe = *_de17; pe.prepare(48000); pe.setTables(allTables());
        std::vector<uint8_t> pats(DR_NPATTERNS * DR_NPADS * DR_STEPS, 0);
        auto pidx = [](int pat, int padI, int step) {
            return pat * DR_NPADS * DR_STEPS + padI * DR_STEPS + step;
        };
        pats[pidx(0, 0, 0)] = 1;
        pe.setPatterns(pats.data(), (int)pats.size());
        pe.setParam(DG_SEQ_BPM, 120.0f);
        pe.setParam(dpid(0, DP_AENV_DEC), 0.02f);
        DrumRhythm rhythm;
        rhythm.lanes[0].enabled = true;
        rhythm.lanes[0].sourceBar = 0;
        rhythm.lanes[0].steps = 1;
        rhythm.lanes[0].rotation = 0;
        rhythm.lanes[0].mode = DrumRhythmMode::grid;
        pe.setDrumRhythm(&rhythm);
        pe.play();
        renderMain(pe, 7000);
        const auto firstHits = pe.consumeHits();
        pe.setPatterns(pats.data(), (int)pats.size());
        pe.setDrumRhythm(&rhythm); // same snapshot: preserve the cursor
        renderMain(pe, 1000);
        const auto secondHits = pe.consumeHits();
        check((firstHits & 1u) != 0 && secondHits == 0,
              "byte-only POLY edit preserves the running cursor",
              "first=" + std::to_string(firstHits) + " second=" + std::to_string(secondHits));
    }
    {
        // A live tempo change keeps the current event at the transport frame
        // and only changes the spacing of future POLY events.
        auto _de18 = std::make_unique<DrumEngine>(); DrumEngine& te = *_de18; te.prepare(48000); te.setTables(allTables());
        std::vector<uint8_t> pats(DR_NPATTERNS * DR_NPADS * DR_STEPS, 0);
        auto pidx = [](int pat, int padI, int step) {
            return pat * DR_NPADS * DR_STEPS + padI * DR_STEPS + step;
        };
        for (int s = 0; s < DR_STEPS; ++s) pats[pidx(0, 0, s)] = 1;
        te.setPatterns(pats.data(), (int)pats.size());
        te.setParam(DG_SEQ_BPM, 120.0f);
        te.setParam(DG_MASTER_SWING, 0.0f);
        te.setParam(dpid(0, DP_AENV_DEC), 0.02f);
        DrumRhythm rhythm;
        rhythm.lanes[0].enabled = true;
        rhythm.lanes[0].sourceBar = 0;
        rhythm.lanes[0].steps = DR_STEPS;
        rhythm.lanes[0].mode = DrumRhythmMode::grid;
        te.setDrumRhythm(&rhythm);
        te.play();
        // Change tempo between grid events, so the next event is unambiguously
        // in the new mapping rather than exactly on the render boundary.
        const auto first = renderMain(te, 93000);
        te.setBpmOverride(180.0);
        const auto second = renderMain(te, 12000);
        auto firstOn = onsets(first);
        auto secondOn = onsets(second);
        check(firstOn.size() == 16 && secondOn.size() >= 3
                  && near(secondOn[0], 2000, 64)
                  && near(secondOn[1], 6000, 64)
                  && near(secondOn[2], 10000, 64),
              "native POLY live tempo preserves phase and retimes future events",
              "first=" + onsetsStr(firstOn) + " second=" + onsetsStr(secondOn));
    }
    {
        // The odd swung event is 0.2 samples before this render boundary but
        // rounds onto it. nextEvent() has already advanced its cursor, so a
        // tempo edit must remap the cached event rather than discard it.
        auto _de19 = std::make_unique<DrumEngine>(); DrumEngine& te = *_de19; te.prepare(48000); te.setTables(allTables());
        std::vector<uint8_t> pats(DR_NPATTERNS * DR_NPADS * DR_STEPS, 0);
        auto pidx = [](int pat, int padI, int step) {
            return pat * DR_NPADS * DR_STEPS + padI * DR_STEPS + step;
        };
        for (int s = 0; s < DR_STEPS; ++s) pats[pidx(0, 0, s)] = 1;
        te.setPatterns(pats.data(), (int)pats.size());
        te.setParam(DG_SEQ_BPM, 120.0f);
        te.setParam(DG_MASTER_SWING, 0.0999f);
        te.setParam(dpid(0, DP_AENV_DEC), 0.002f);
        DrumRhythm rhythm;
        rhythm.lanes[0].enabled = true;
        rhythm.lanes[0].steps = DR_STEPS;
        rhythm.lanes[0].mode = DrumRhythmMode::grid;
        te.setDrumRhythm(&rhythm);
        te.play();
        renderMain(te, 6400);
        te.setBpmOverride(180.0);
        const auto after = onsets(renderMain(te, 5000));
        check(after.size() >= 2 && near(after[0], 0, 2) && near(after[1], 3733, 2),
              "boundary tempo edit preserves cached POLY event",
              onsetsStr(after));
    }
    {
        // A previous live retime leaves a non-zero scheduler anchor. Restart
        // must establish a fresh sample-zero anchor so POLY and ordinary lanes
        // both fire their first step at the new transport origin.
        auto _de20 = std::make_unique<DrumEngine>(); DrumEngine& re = *_de20; re.prepare(48000); re.setTables(allTables());
        std::vector<uint8_t> pats(DR_NPATTERNS * DR_NPADS * DR_STEPS, 0);
        auto pidx = [](int pat, int padI, int step) {
            return pat * DR_NPADS * DR_STEPS + padI * DR_STEPS + step;
        };
        for (int s = 0; s < DR_STEPS; ++s) {
            pats[pidx(0, 0, s)] = 1; // POLY, MAIN
            pats[pidx(0, 1, s)] = 1; // ordinary, AUX 1
        }
        re.setPatterns(pats.data(), (int)pats.size());
        re.setParam(DG_SEQ_BPM, 120.0f);
        re.setParam(dpid(0, DP_AENV_DEC), 0.002f);
        re.setParam(dpid(1, DP_AENV_DEC), 0.002f);
        re.setParam(dpid(1, DP_OUT), 1.0f);
        DrumRhythm rhythm;
        rhythm.lanes[0].enabled = true;
        rhythm.lanes[0].steps = DR_STEPS;
        rhythm.lanes[0].mode = DrumRhythmMode::grid;
        re.setDrumRhythm(&rhythm);
        re.play();
        renderMain(re, 93000);
        re.setBpmOverride(180.0);
        renderMain(re, 1000); // applies the live retime and its non-zero anchor
        re.stop();
        re.play();
        const auto restarted = renderBuses(re, 512);
        const auto polyOn = onsets(restarted[0]);
        const auto ordinaryOn = onsets(restarted[2]);
        check(!polyOn.empty() && !ordinaryOn.empty()
                  && near(polyOn[0], 0, 2) && near(ordinaryOn[0], 0, 2),
              "stop/play rebases POLY scheduler after live tempo edit",
              "poly=" + onsetsStr(polyOn) + " ordinary=" + onsetsStr(ordinaryOn));
    }
    {
        // Change both controls between steps. The ordinary clock's remaining
        // samples must be rescheduled to the same new swung beat as POLY.
        auto _de21 = std::make_unique<DrumEngine>(); DrumEngine& me = *_de21; me.prepare(48000); me.setTables(allTables());
        std::vector<uint8_t> pats(DR_NPATTERNS * DR_NPADS * DR_STEPS, 0);
        auto pidx = [](int pat, int padI, int step) {
            return pat * DR_NPADS * DR_STEPS + padI * DR_STEPS + step;
        };
        for (int s = 0; s < DR_STEPS; ++s) {
            pats[pidx(0, 0, s)] = 1; // POLY, MAIN
            pats[pidx(0, 1, s)] = 1; // ordinary, AUX 1
        }
        me.setPatterns(pats.data(), (int)pats.size());
        me.setParam(DG_SEQ_BPM, 120.0f);
        me.setParam(DG_MASTER_SWING, 0.2f);
        me.setParam(dpid(0, DP_AENV_DEC), 0.002f);
        me.setParam(dpid(1, DP_AENV_DEC), 0.002f);
        me.setParam(dpid(1, DP_OUT), 1.0f);
        DrumRhythm rhythm;
        rhythm.lanes[0].enabled = true;
        rhythm.lanes[0].steps = DR_STEPS;
        rhythm.lanes[0].mode = DrumRhythmMode::grid;
        me.setDrumRhythm(&rhythm);
        me.play();
        renderMain(me, 13000);
        me.setBpmOverride(180.0);
        me.setParam(DG_MASTER_SWING, 0.6f);
        const auto after = renderBuses(me, 10000);
        const auto polyOn = onsets(after[0]);
        const auto ordinaryOn = onsets(after[2]);
        check(polyOn.size() >= 2 && ordinaryOn.size() >= 2
                  && near(polyOn[0], ordinaryOn[0], 2)
                  && near(polyOn[1], ordinaryOn[1], 2)
                  && near(polyOn[0], 4934, 2),
              "mid-step BPM/swing edit keeps ordinary and POLY lanes aligned",
              "poly=" + onsetsStr(polyOn) + " ordinary=" + onsetsStr(ordinaryOn));
    }
    {
        // multi-out: pad 0 routed to AUX 2 lands on bus 2 only; MAIN stays silent
        auto _de22 = std::make_unique<DrumEngine>(); DrumEngine& me = *_de22; me.prepare(48000); me.setTables(allTables());
        me.setParam(dpid(0, DP_OUT), 2.0f);
        me.trigger(0, 1.0f);
        auto bufs = renderBuses(me, 12000);
        check(rms(bufs[2 * 2 + 0]) > 1e-4 && rms(bufs[2 * 2 + 1]) > 1e-4,
              "pad routed to AUX 2", "rmsL=" + std::to_string(rms(bufs[2 * 2 + 0])));
        double leak = 0;
        for (int b = 0; b < DR_NBUSES; b++) {
            if (b == 2) continue;
            leak = std::max(leak, rms(bufs[b * 2 + 0]));
            leak = std::max(leak, rms(bufs[b * 2 + 1]));
        }
        check(leak < 1e-6, "other buses silent (incl. MAIN)", std::to_string(leak));
    }

    printf("\n== 4b. Host transport lock ==\n");
    {
        // Host-locked mode: setHostTransport(ppq, bpm, playing) per block drives
        // the sequencer from song position — the internal play() is not used.
        auto _de23 = std::make_unique<DrumEngine>(); DrumEngine& he = *_de23; he.prepare(48000); he.setTables(allTables());
        std::vector<uint8_t> pats(DR_NPATTERNS * DR_NPADS * DR_STEPS, 0);
        auto pidx = [](int pat, int padI, int step) {
            return pat * DR_NPADS * DR_STEPS + padI * DR_STEPS + step;
        };
        // Render in host mode: feed ppq block-by-block like a DAW would.
        // Returns MAIN L. blockSize deliberately not a divisor of step lengths.
        auto renderHost = [](DrumEngine& e, double startPpq, double bpm, int total,
                             bool playing = true, int block = 480) {
            std::vector<float> acc; acc.reserve((size_t)total);
            double ppq = startPpq;
            const double ppqPerSample = bpm / 60.0 / 48000.0;
            int done = 0;
            while (done < total) {
                int n = std::min(block, total - done);
                e.setHostTransport(ppq, bpm, playing);
                std::vector<float> bufs[DR_NBUSES][2];
                float* outs[DR_NBUSES][2];
                for (int b = 0; b < DR_NBUSES; b++)
                    for (int c = 0; c < 2; c++) {
                        bufs[b][c].assign((size_t)n, 0.0f);
                        outs[b][c] = bufs[b][c].data();
                    }
                e.render(outs, n);
                acc.insert(acc.end(), bufs[0][0].begin(), bufs[0][0].end());
                ppq += n * ppqPerSample;
                done += n;
            }
            return acc;
        };

        pats[pidx(0, 0, 0)] = 2;
        pats[pidx(0, 0, 4)] = 1;
        he.setPatterns(pats.data(), (int)pats.size());
        he.setParam(DG_MASTER_SWING, 0.0f);
        he.setParam(dpid(0, DP_AENV_DEC), 0.02f);
        he.setParam(dpid(1, DP_AENV_DEC), 0.02f);

        // 1. host playing drives steps without play(); bpm 120 -> 6000-sample steps
        auto hout = renderHost(he, 0.0, 120.0, 48000);
        auto hon = onsets(hout);
        check(hon.size() == 2 && near(hon[0], 0, 64) && near(hon[1], 24000, 64),
              "host-locked: steps 0 and 4 from ppq", onsetsStr(hon));
        check(he.isPlaying(), "isPlaying true while host plays");

        // 2. host stop: sequencer stops, step resets
        auto hstop = renderHost(he, 2.0, 120.0, 24000, /*playing=*/false);
        check(onsets(hstop).empty(), "no steps while host stopped");
        check(!he.isPlaying() && he.currentStep() == -1, "host stop resets step");

        // 3. position lock: starting at ppq 0.9 puts step 4 (ppq 1.0) at sample 2400
        auto hmid = renderHost(he, 0.9, 120.0, 12000);
        auto hmon = onsets(hmid);
        check(hmon.size() == 1 && near(hmon[0], 2400, 64),
              "host-locked: mid-bar start lands step 4 at ppq 1.0", onsetsStr(hmon));
        renderHost(he, 3.9, 120.0, 4800, false);   // stop + let tails die

        // 4. swing in host mode: odd step 1 at ppq 0.25 + 1*0.667*0.25 = 0.41675
        std::fill(pats.begin(), pats.end(), 0);
        pats[pidx(0, 0, 1)] = 1;
        he.setPatterns(pats.data(), (int)pats.size());
        he.setParam(DG_MASTER_SWING, 1.0f);
        auto hsw = renderHost(he, 0.0, 120.0, 18000);
        auto hswon = onsets(hsw);
        check(hswon.size() == 1 && near(hswon[0], 10002, 64),
              "host-locked swing delays odd step", onsetsStr(hswon));
        he.setParam(DG_MASTER_SWING, 0.0f);
        renderHost(he, 5.0, 120.0, 4800, false);

        // 5. chain position derives from the bar index: chain {0,1}, pattern B
        //    has pad1 at step 0 -> starting at bar 1 (ppq 4.0) fires it at 0
        std::fill(pats.begin(), pats.end(), 0);
        pats[pidx(1, 1, 0)] = 2;
        he.setPatterns(pats.data(), (int)pats.size());
        const int chAB[2] = { 0, 1 };
        he.setChain(chAB, 2);
        auto hbar = renderHost(he, 4.0, 120.0, 12000);
        auto hbon = onsets(hbar);
        check(hbon.size() == 1 && near(hbon[0], 0, 64),
              "chain pattern from host bar index", onsetsStr(hbon));
        check(he.currentPattern() == 1, "currentPattern follows host bar");
        renderHost(he, 8.0, 120.0, 4800, false);

        // 6. loop wrap: jumping back to ppq 4.0 re-fires the step, exactly once
        auto hloop1 = renderHost(he, 4.0, 120.0, 6000);
        auto hloop2 = renderHost(he, 4.0, 120.0, 6000);   // host looped back
        check(onsets(hloop1).size() == 1 && onsets(hloop2).size() == 1,
              "loop jump resyncs without double-fire");
        renderHost(he, 8.0, 120.0, 4800, false);

        // 7. host playing suppresses the internal transport: play() then host
        //    start + stop leaves the sequencer stopped (host owns the clock)
        const int chA[1] = { 0 };
        he.setChain(chA, 1);
        std::fill(pats.begin(), pats.end(), 0);
        pats[pidx(0, 0, 0)] = 2;
        he.setPatterns(pats.data(), (int)pats.size());
        he.play();
        renderHost(he, 0.0, 120.0, 12000);                 // host takes over
        renderHost(he, 0.25 * 12000 / 24000.0 + 0.5, 120.0, 4800, false);
        check(!he.isPlaying(), "host stop leaves sequencer stopped despite prior play()");
        check(onsets(renderHost(he, 1.0, 120.0, 24000, false)).empty(),
              "internal clock does not free-run after host stop");

        // play() pressed WHILE the host is rolling is ignored too — the host
        // owns the transport for as long as it reports playing
        renderHost(he, 0.0, 120.0, 4800);
        he.play();
        renderHost(he, 0.1 + 0.0, 120.0, 100, false);   // host stops
        check(!he.isPlaying(),
              "play() during host roll does not arm the internal clock");

        // 8. pre-roll: negative ppq fires nothing until the song start
        auto hpre = renderHost(he, -0.5, 120.0, 24000);
        auto hpon = onsets(hpre);
        check(hpon.size() == 1 && near(hpon[0], 12000, 64),
              "negative ppq waits for song start", onsetsStr(hpon));
    }

    printf("\n== 5. DrumFx ==\n");
    const double fsr = 48000.0;
    // Every DrumFx test starts from all-stages-off (comp + reverb default ON).
    auto fxOff = [] {
        auto p = defaultDrumParams();
        p[dpid(0, DP_FXDRIVE_ON)] = 0; p[dpid(0, DP_FXCOMP_ON)] = 0; p[dpid(0, DP_FXCHORUS_ON)] = 0;
        p[dpid(0, DP_FXDELAY_ON)] = 0; p[dpid(0, DP_FXREVERB_ON)] = 0;
        return p;
    };
    {
        // passthrough-ish: stages off, volume 0.78 -> gain = 0.78^2*1.6 times the
        // WebAudio-spec limiter makeup ((1/c(1))^0.6 at thr -8 dB ratio 14),
        // matching Fx.cpp / the web DynamicsCompressor limiter. Finding D1
        // moved that gain/DC/limiter tail out of DrumFx into DrumBusOut, so the
        // level is the same but takes both stages.
        DrumFx fx; fx.prepare(fsr);
        fx.setParams(fxOff(), 0);
        DrumBusOut bus; bus.prepare(fsr);
        bus.setParams(fxOff());
        int n = (int)fsr;
        std::vector<float> L(n), R(n);
        for (int i = 0; i < n; i++)
            L[i] = R[i] = 0.1f * (float)std::sin(2 * M_PI * 1000.0 * i / fsr);
        double inRms = rms(L, n / 2);
        fx.process(L.data(), R.data(), n);
        bus.process(L.data(), R.data(), n);
        double c1 = std::pow(1.0 / 0.398, 1.0 / 14.0 - 1.0);
        double expect = 0.78 * 0.78 * 1.6 * std::pow(1.0 / c1, 0.6);
        double got = rms(L, n / 2) / inRms;
        check(finite(L) && std::abs(got - expect) < expect * 0.03,
              "stages off: gain = vol^2 * 1.6 * limiter makeup",
              std::to_string(got) + " vs " + std::to_string(expect));
    }
    {
        // comp reduces crest factor: slow AM sine (0.04..0.34), thr -30 dB
        auto renderAm = [&](bool compOn) {
            DrumFx fx; fx.prepare(fsr);
            auto p = fxOff();
            if (compOn) {
                p[dpid(0, DP_FXCOMP_ON)] = 1;
                p[dpid(0, DP_FXCOMP_THR)] = -30.0f;
                p[dpid(0, DP_FXCOMP_GAIN)] = 0.0f;
            }
            fx.setParams(p, 0);
            int n = (int)(4 * fsr);
            std::vector<float> L(n), R(n);
            for (int i = 0; i < n; i++) {
                double t = i / fsr;
                double a = 0.19 + 0.15 * std::sin(2 * M_PI * 2.0 * t);
                L[i] = R[i] = (float)(a * std::sin(2 * M_PI * 500.0 * t));
            }
            fx.process(L.data(), R.data(), n);
            return slice(L, (int)fsr, n);   // skip smoother settle
        };
        auto amOff = renderAm(false), amOn = renderAm(true);
        double crOff = peak(amOff) / rms(amOff), crOn = peak(amOn) / rms(amOn);
        check(finite(amOn) && crOn < crOff * 0.9, "comp reduces crest factor",
              std::to_string(crOn) + " vs " + std::to_string(crOff));
    }
    {
        // drive on amt 1 mix 1: sine in -> 3rd harmonic rises above -40 dB rel f0
        double f0 = 200.0 * fsr / 32768.0;   // FFT-bin aligned, ~293 Hz
        auto thd3 = [&](bool driveOn) {
            DrumFx fx; fx.prepare(fsr);
            auto p = fxOff();
            if (driveOn) {
                p[dpid(0, DP_FXDRIVE_ON)] = 1;
                p[dpid(0, DP_FXDRIVE_AMT)] = 1.0f;
                p[dpid(0, DP_FXDRIVE_MIX)] = 1.0f;
            }
            fx.setParams(p, 0);
            int n = 2 * (int)fsr;
            std::vector<float> L(n), R(n);
            for (int i = 0; i < n; i++)
                L[i] = R[i] = 0.3f * (float)std::sin(2 * M_PI * f0 * i / fsr);
            fx.process(L.data(), R.data(), n);
            const float* tail = L.data() + (n - 32768);
            return toneDb(tail, 32768, fsr, 3 * f0) - toneDb(tail, 32768, fsr, f0);
        };
        double h3Clean = thd3(false), h3Drive = thd3(true);
        check(h3Clean < -60.0, "clean sine has no 3rd harmonic", std::to_string(h3Clean) + " dB");
        check(h3Drive > -40.0, "drive amt 1 adds 3rd harmonic > -40 dB", std::to_string(h3Drive) + " dB");
    }
    {
        // delay on: burst in -> echo lands at fx.delay.time (default 0.36 s)
        DrumFx fx; fx.prepare(fsr);
        auto p = fxOff();
        p[dpid(0, DP_FXDELAY_ON)] = 1;   // time 0.36, fb 0.35, mix 0.15 defaults
        fx.setParams(p, 0);
        std::vector<float> z((int)fsr, 0.0f), z2 = z;
        fx.process(z.data(), z2.data(), (int)z.size());   // settle time smoother
        int n = 24000;
        std::vector<float> L(n, 0.0f), R(n, 0.0f);
        for (int i = 0; i < 128; i++)
            L[i] = R[i] = 0.5f * (float)std::sin(2 * M_PI * 1000.0 * i / fsr);
        fx.process(L.data(), R.data(), n);
        auto quiet = slice(L, 10000, 16000);
        auto echo = slice(L, 16900, 17700);   // 0.36 s * 48k = 17280
        check(finite(L) && rms(echo) > 1e-5 && rms(echo) > 10 * rms(quiet),
              "delay echo at 0.36 s",
              "echo=" + std::to_string(rms(echo)) + " pre=" + std::to_string(rms(quiet)));
    }
    {
        // reverb on: burst in -> audible tail at 1 s, decayed away by 6 s
        DrumFx fx; fx.prepare(fsr);
        auto p = fxOff();
        p[dpid(0, DP_FXREVERB_ON)] = 1;
        p[dpid(0, DP_FXREVERB_SIZE)] = 0.8f;
        p[dpid(0, DP_FXREVERB_MIX)] = 0.5f;
        fx.setParams(p, 0);
        std::vector<float> z(24000, 0.0f), z2 = z;
        fx.process(z.data(), z2.data(), (int)z.size());
        int n = (int)(6.5 * fsr);
        std::vector<float> L(n, 0.0f), R(n, 0.0f);
        for (int i = 0; i < 240; i++)
            L[i] = R[i] = 0.8f * (float)std::sin(2 * M_PI * 1000.0 * i / fsr);
        fx.process(L.data(), R.data(), n);
        double tail1 = rms(slice(L, (int)fsr, (int)(1.2 * fsr)));
        double tail6 = rms(slice(L, (int)(6.0 * fsr), (int)(6.3 * fsr)));
        check(finite(L) && tail1 > 1e-6, "reverb tail alive at 1 s", std::to_string(tail1));
        check(tail6 < tail1 * 0.02, "reverb tail decayed by 6 s",
              std::to_string(tail6) + " vs " + std::to_string(tail1));
    }
    {
        // stress: every stage on, extreme settings, 2 s noise -> finite + bounded
        DrumFx fx; fx.prepare(fsr);
        auto p = defaultDrumParams();
        p[DG_MASTER_VOLUME] = 1.0f;
        p[dpid(0, DP_FXDRIVE_ON)] = 1;  p[dpid(0, DP_FXDRIVE_AMT)] = 1.0f;  p[dpid(0, DP_FXDRIVE_MIX)] = 1.0f;
        p[dpid(0, DP_FXCOMP_ON)] = 1;   p[dpid(0, DP_FXCOMP_THR)] = -40.0f; p[dpid(0, DP_FXCOMP_GAIN)] = 12.0f;
        p[dpid(0, DP_FXCHORUS_ON)] = 1; p[dpid(0, DP_FXCHORUS_RATE)] = 8.0f;
        p[dpid(0, DP_FXCHORUS_DEPTH)] = 1.0f; p[dpid(0, DP_FXCHORUS_MIX)] = 1.0f;
        p[dpid(0, DP_FXDELAY_ON)] = 1;  p[dpid(0, DP_FXDELAY_TIME)] = 0.02f;
        p[dpid(0, DP_FXDELAY_FB)] = 0.92f; p[dpid(0, DP_FXDELAY_MIX)] = 1.0f;
        p[dpid(0, DP_FXREVERB_ON)] = 1; p[dpid(0, DP_FXREVERB_SIZE)] = 1.0f; p[dpid(0, DP_FXREVERB_MIX)] = 1.0f;
        fx.setParams(p, 0);
        int n = 2 * (int)fsr;
        std::vector<float> L(n), R(n);
        uint32_t seed = 0x12345678u;
        for (int i = 0; i < n; i++) {
            seed = seed * 1664525u + 1013904223u;
            float w = (float)((double)seed / 4294967296.0 * 2.0 - 1.0);
            L[i] = 0.8f * w;
            seed = seed * 1664525u + 1013904223u;
            R[i] = 0.8f * (float)((double)seed / 4294967296.0 * 2.0 - 1.0);
        }
        fx.process(L.data(), R.data(), n);
        check(finite(L) && finite(R) && peak(L) < 4.0f && peak(R) < 4.0f,
              "all stages on: 2 s noise finite + bounded",
              "peak=" + std::to_string(std::max(peak(L), peak(R))));
    }

    printf("\n== 5b. Clicks and the summed-bus ceiling (D1-D3) ==\n");
    // Max sample-to-sample step in [a, b) — the click detector. A discontinuity
    // shows up here as a delta far above the signal's own slew rate.
    auto maxStep = [](const std::vector<float>& v, int a, int b) {
        double m = 0;
        a = std::max(1, a); b = std::min((int)v.size(), b);
        for (int i = a; i < b; i++) m = std::max(m, std::abs((double)v[i] - v[i - 1]));
        return m;
    };
    {
        // D2: retriggering a sounding pad must not cut it in one sample. The
        // new hit has a 50 ms attack, so at the retrigger instant it adds
        // almost nothing and the only thing that can move is the old voice.
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.05f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 0.5f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 2.0f;
        p[(size_t)dpid(0, DP_FLT_ON)] = 0;
        // Start a quarter cycle in: with the default phase 0 the table value at
        // the trigger point is a zero crossing, which hides the very cut this
        // test is looking for.
        p[(size_t)dpid(0, DP_OSCA_PHASE)] = 0.25f;
        auto _de24 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de24; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
        e.trigger(0, 1.0f);
        auto before = renderMain(e, 12000);          // 0.25 s: attack done, holding
        e.trigger(0, 1.0f);                          // retrigger
        auto after = renderMain(e, 4800);
        std::vector<float> join(before.end() - 8, before.end());
        join.insert(join.end(), after.begin(), after.begin() + 240);
        const double base = maxStep(before, 6000, 12000);
        const double atHit = maxStep(join, 1, (int)join.size()); // fade ~1.5 ms = 72
        check(base > 1e-5 && atHit < base * 4.0,
              "retrigger does not click (D2)",
              "step=" + std::to_string(atHit) + " baseline=" + std::to_string(base));
    }
    {
        // Retrigger collision: hits 2 and 3 land inside one choke fade and the
        // parked tail is still louder than hit 2. Hit 3 must fade hit 2 out,
        // not restart it in place. The reference omits hit 3: an accepted
        // retrigger whose own choke fade sets the step bound. Same scenario as
        // worklet-drum.test.ts.
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.001f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 0.25f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 2.0f;
        p[(size_t)dpid(0, DP_FLT_ON)] = 0;
        p[(size_t)dpid(0, DP_OSCA_PHASE)] = 0.25f;
        p[(size_t)dpid(0, DP_OSCA_TUNE)] = -24.0f;
        auto collide = [&](bool third) {
            auto _de25 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de25; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
            e.trigger(0, 1.0f);
            auto join = renderMain(e, 12000);            // 0.25 s: holding
            join.erase(join.begin(), join.end() - 8);
            e.trigger(0, 1.0f);                          // hit 2: hit 1 -> tail slot
            auto gap = renderMain(e, 12);                // tail still louder than hit 2
            if (third) e.trigger(0, 1.0f);               // hit 3: collides with the fade
            auto after = renderMain(e, 4800);
            join.insert(join.end(), gap.begin(), gap.end());
            join.insert(join.end(), after.begin(), after.end());
            return maxStep(join, 1, (int)join.size());
        };
        const double single = collide(false), atHit = collide(true);
        check(single > 1e-5 && atHit <= single * 1.1,
              "retrigger collision inside one fade does not click",
              "step=" + std::to_string(atHit) + " reference=" + std::to_string(single));

        // Normal retriggers (30 ms and 250 ms apart) never use the collision
        // fade slot: FNV-1a over the float bits, pinned before it was added.
        auto _de26 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de26; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
        uint32_t h = 0x811c9dc5u;
        for (int n : {12000, 1440, 240}) {
            e.trigger(0, 1.0f);
            auto b = renderBuses(e, n);
            for (int c = 0; c < 2; c++)
                for (float x : b[(size_t)c]) {
                    uint32_t u; std::memcpy(&u, &x, sizeof u);
                    h = (h ^ u) * 0x01000193u;
                }
        }
        char hex[16]; snprintf(hex, sizeof hex, "%08x", h);
        check(h == 0x9a3886b1u, "normal retriggers bit-identical to pre-fix engine",
              std::string("hash=") + hex);
    }
    {
        // D3: the amp envelope has to reach 0, not stop at e^-4.5 (-40 dB).
        // Fully exponential curve, no filter, so the decay end is the only
        // candidate discontinuity in the buffer.
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.005f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 0.0f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 0.2f;
        p[(size_t)dpid(0, DP_AENV_CURVE)] = 1.0f;
        p[(size_t)dpid(0, DP_FLT_ON)] = 0;
        auto _de27 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de27; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
        e.trigger(0, 1.0f);
        auto v = renderMain(e, 24000);
        const int endAt = (int)((0.005 + 0.2) * 48000);
        const double atEnd = maxStep(v, endAt - 4, endAt + 6);
        const double base = maxStep(v, endAt - 2000, endAt - 100);
        check(atEnd < base * 1.5,
              "amp envelope ends without a step (D3)",
              "step=" + std::to_string(atEnd) + " baseline=" + std::to_string(base));
    }
    {
        // Filter-type switch: with the 3 ms type crossfade in runFilter the
        // change stays inside the signal's own slew rate. Without it the jump
        // was 0.058 — larger than the waveform's peak — because the SVF output
        // tap changed in one sample.
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.01f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 1.0f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 1.0f;
        p[(size_t)dpid(0, DP_FLT_ON)] = 1;
        p[(size_t)dpid(0, DP_FLT_TYPE)] = 0;      // LP12
        p[(size_t)dpid(0, DP_FLT_CUT)] = 800.0f;
        auto _de28 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de28; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
        e.trigger(0, 1.0f);
        auto before = renderMain(e, 12000);
        e.setParam(dpid(0, DP_FLT_TYPE), 2.0f);   // -> BP
        auto after = renderMain(e, 2400);
        std::vector<float> join(before.end() - 8, before.end());
        join.insert(join.end(), after.begin(), after.begin() + 64);
        const double base = maxStep(before, 6000, 12000);
        const double atSwitch = maxStep(join, 1, (int)join.size());
        check(base > 1e-6 && atSwitch < base * 2.0,
              "filter-type switch does not click",
              "step=" + std::to_string(atSwitch) + " baseline=" + std::to_string(base));
    }
    {
        // D4: an interior START/END on the sample layer used to be a hard cut
        // at both ends. The edges now fade over DR_SAMPLE_FADE, so the samples
        // immediately inside each edge sit far below the body of the hit. The
        // amp attack is 1 sample here, so the sample layer's own fade is the
        // only thing shaping the first samples.
        const auto& shot = drumOneShots()[3];        // 808OH
        const double pStart = 0.30, pEnd = 0.55;
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_OSCA_LEVEL)] = 0.0f;
        p[(size_t)dpid(0, DP_NOISE_LEVEL)] = 0.0f;
        p[(size_t)dpid(0, DP_OSCB_TABLE)] = 3.0f;
        p[(size_t)dpid(0, DP_OSCB_LEVEL)] = 1.0f;
        p[(size_t)dpid(0, DP_OSCB_POS)] = (float)pStart;
        p[(size_t)dpid(0, DP_OSCB_DETUNE)] = (float)pEnd;
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.0f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 2.0f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 1.0f;
        p[(size_t)dpid(0, DP_FLT_ON)] = 0;
        auto _de29 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de29; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
        e.trigger(0, 1.0f);
        auto v = renderMain(e, 48000);
        // The layer stops after (end - start) source samples at this read rate.
        const double step = (double)shot.sampleRate / 48000.0;
        const int stop = (int)(((pEnd - pStart) * (shot.length - 1)) / step);
        const double body = rms(slice(v, 1000, 2000));
        const double atStart = rms(slice(v, 0, 8));
        const double atStop = rms(slice(v, stop - 8, stop));
        check(finite(v) && body > 1e-3 && atStart < body * 0.3 && atStop < body * 0.3,
              "sample layer START/END edges are faded, not cut (D4)",
              "start=" + std::to_string(atStart) + " stop=" + std::to_string(atStop)
              + " body=" + std::to_string(body));
    }
    {
        // D1: sixteen pads, pad FX on, master volume at 1 -> the summed MAIN bus
        // must respect the limiter's -1 dBFS ceiling. Before the per-bus output
        // stage each pad was limited on its own and the sum had no ceiling.
        auto p = defaultDrumParams();
        p[DG_MASTER_VOLUME] = 1.0f;
        for (int i = 0; i < DR_NPADS; i++) {
            p[(size_t)dpid(i, DP_LVL)] = 1.0f;
            p[(size_t)dpid(i, DP_OUT)] = 0.0f;             // everything on MAIN
            p[(size_t)dpid(i, DP_CHOKE)] = 0.0f;
            p[(size_t)dpid(i, DP_FXCOMP_ON)] = 1.0f;
            p[(size_t)dpid(i, DP_FXCOMP_GAIN)] = 12.0f;    // push the bus hard
            p[(size_t)dpid(i, DP_FXREVERB_ON)] = 1.0f;
        }
        auto _de30 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de30; e.prepare(48000); e.enablePadFx(true);
        e.setTables(allTables()); e.setParams(p);
        std::vector<float> mainL, mainR;
        for (int rep = 0; rep < 8; rep++) {
            for (int i = 0; i < DR_NPADS; i++) e.trigger(i, 1.0f);
            auto bufs = renderBuses(e, 6000);
            mainL.insert(mainL.end(), bufs[0].begin(), bufs[0].end());
            mainR.insert(mainR.end(), bufs[1].begin(), bufs[1].end());
        }
        const float ceiling = (float)LookaheadLimiter::kCeiling;
        const float pk = std::max(peak(mainL), peak(mainR));
        check(finite(mainL) && finite(mainR) && pk <= ceiling * 1.001f,
              "16 pads with FX stay under the bus ceiling (D1)",
              "peak=" + std::to_string(pk) + " ceiling=" + std::to_string(ceiling));
        check(pk > ceiling * 0.5f, "the D1 ceiling test actually drives the bus",
              "peak=" + std::to_string(pk));
    }

    printf("\n== 5c. Automation, discrete switches, table safety, FX gate (J1-J3, D8) ==\n");
    // Click ratio for a discrete switch: the largest sample-to-sample step
    // inside the crossfade window, divided by the largest step the signal takes
    // on its own on either side of it. A hard switch scores far above 1; a
    // crossfade keeps the change inside the signal's own slew rate. Both sides
    // count, because the incoming sound can be louder or brighter than the
    // outgoing one and would otherwise set the baseline on its own.
    const int kFadeSamples = (int)(0.003 * 48000);   // DR_SWITCH_FADE
    auto switchRatio = [&](const std::vector<float>& before,
                           const std::vector<float>& after) {
        std::vector<float> join(before.end() - 4, before.end());
        join.insert(join.end(), after.begin(), after.begin() + kFadeSamples + 16);
        const double base =
            std::max(maxStep(before, (int)before.size() / 2, (int)before.size()),
                     maxStep(after, kFadeSamples + 32, (int)after.size()));
        const double step = maxStep(join, 1, (int)join.size());
        return base > 1e-9 ? step / base : 0.0;
    };
    {
        // J1: the plugin copies every APVTS atomic into params() once per host
        // block, so an automated knob used to step once per block. At a 1024
        // sample buffer that is a 46.875 Hz staircase, and it shows up as a
        // line at that rate (and its harmonics) in the output's power envelope.
        // The engine now smooths between params() and the DSP, so the only
        // remaining update cadence is the <=128-sample render chunk (375 Hz).
        const int hostBlock = 1024;
        const double blockRate = 48000.0 / hostBlock;      // 46.875 Hz
        auto sweepEnvelope = [&](int blocks) {
            auto p = defaultDrumParams();
            p[(size_t)dpid(0, DP_OSCA_TABLE)] = 3.0f;       // GRIT: plenty of harmonics
            p[(size_t)dpid(0, DP_OSCA_LEVEL)] = 0.9f;
            p[(size_t)dpid(0, DP_AENV_ATT)] = 0.0f;
            p[(size_t)dpid(0, DP_AENV_HOLD)] = 20.0f;       // flat amp: cutoff is the only mover
            p[(size_t)dpid(0, DP_AENV_DEC)] = 1.0f;
            p[(size_t)dpid(0, DP_NOISE_LEVEL)] = 0.0f;
            p[(size_t)dpid(0, DP_FLT_ON)] = 1.0f;
            p[(size_t)dpid(0, DP_FLT_TYPE)] = 0.0f;         // LP12
            p[(size_t)dpid(0, DP_FLT_RES)] = 0.9f;          // a resonant peak makes a step loud
            p[(size_t)dpid(0, DP_FLT_CUT)] = 400.0f;
            auto _de31 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de31; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
            e.trigger(0, 1.0f);
            std::vector<float> out;
            for (int b = 0; b < blocks; b++) {
                // Exactly what DrumProcessor::processBlock does: one write into
                // params() per host block, then render the whole block.
                const double u = (double)b / (blocks - 1);
                e.params()[(size_t)dpid(0, DP_FLT_CUT)] =
                    (float)(400.0 * std::pow(4000.0 / 400.0, u));
                auto blk = renderMain(e, hostBlock);
                out.insert(out.end(), blk.begin(), blk.end());
            }
            // Power envelope: a cutoff step moves the output level, so the
            // staircase lands as a tone in |x|^2.
            std::vector<float> env(out.size());
            for (size_t i = 0; i < out.size(); i++) env[i] = out[i] * out[i];
            return env;
        };
        // 47 blocks ~ 1 s of sweep; analyse a 32768-sample window inside it.
        auto env = sweepEnvelope(47);
        const int N = 32768;
        const int at = 4096;
        // Line strength at f relative to the median of the bins around it.
        auto lineDb = [&](double f) {
            std::vector<double> re(N), im(N, 0.0);
            for (int i = 0; i < N; i++) {
                const double t = 2 * M_PI * i / (N - 1);
                const double w = 0.35875 - 0.48829 * std::cos(t)
                               + 0.14128 * std::cos(2 * t) - 0.01168 * std::cos(3 * t);
                re[i] = env[(size_t)(at + i)] * w;
            }
            fft(re.data(), im.data(), N, false);
            auto mag = [&](int k) { return std::sqrt(re[k] * re[k] + im[k] * im[k]); };
            const double binHz = 48000.0 / N;
            const int b = (int)std::round(f / binHz);
            double pk = 0;
            for (int k = b - 2; k <= b + 2; k++) pk = std::max(pk, mag(k));
            std::vector<double> around;
            // Low-frequency bins have fewer than 60 valid neighbours below
            // them. Never read a negative FFT bin (caught by the ASan run).
            for (int k = std::max(0, b - 60); k <= std::min(N / 2 - 1, b + 60); k++)
                if (std::abs(k - b) > 6) around.push_back(mag(k));
            std::sort(around.begin(), around.end());
            const double med = around[around.size() / 2];
            return 20 * std::log10((pk + 1e-30) / (med + 1e-30));
        };
        double worst = -200;
        std::string which;
        for (int h = 1; h <= 4; h++) {
            const double db = lineDb(h * blockRate);
            if (db > worst) { worst = db; which = std::to_string(h) + "x"; }
        }
        // With the block-rate hold this reads +69 dB over the local floor. With
        // the ramp it reads +2 to +4 dB — the envelope's own numerical noise,
        // which moves by a dB or two between runs because the render buffers
        // land at different alignments. 15 dB separates the two beyond doubt.
        check(worst < 15.0,
              "J1: no block-rate line in an automated cutoff sweep",
              "worst=" + std::to_string(worst) + " dB at " + which + " " +
              std::to_string(blockRate) + " Hz");
    }
    {
        // J2: selecting another OSC A table mid-note used to swap the read in
        // one sample, exactly the class of click the filter-type crossfade
        // already removed. How big that step is depends on where in the cycle
        // the switch lands, so sweep the switch instant across a full period
        // and take the worst case. Same click detector as the filter test.
        auto tableSwitchWorst = [&](int fromTable, int toTable) {
            auto p = defaultDrumParams();
            p[(size_t)dpid(0, DP_AENV_ATT)] = 0.01f;
            p[(size_t)dpid(0, DP_AENV_HOLD)] = 1.0f;
            p[(size_t)dpid(0, DP_AENV_DEC)] = 1.0f;
            p[(size_t)dpid(0, DP_FLT_ON)] = 0;
            p[(size_t)dpid(0, DP_NOISE_LEVEL)] = 0.0f;
            p[(size_t)dpid(0, DP_OSCB_LEVEL)] = 0.0f;
            p[(size_t)dpid(0, DP_OSCA_LEVEL)] = 1.0f;
            p[(size_t)dpid(0, DP_OSCA_UNISON)] = 1.0f;
            p[(size_t)dpid(0, DP_PENV_AMT)] = 0.0f;
            p[(size_t)dpid(0, DP_OSCA_TUNE)] = -12.0f;   // 130 Hz: a 369-sample period
            p[(size_t)dpid(0, DP_OSCA_TABLE)] = (float)fromTable;
            double worst = 0, baseAt = 1;
            for (int k = 0; k < 24; k++) {
                auto _de32 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de32; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
                e.trigger(0, 1.0f);
                auto before = renderMain(e, 12000 + k * 16);   // one sub-block apart
                e.setParam(dpid(0, DP_OSCA_TABLE), (float)toTable);
                auto after = renderMain(e, 1200);
                worst = std::max(worst, switchRatio(before, after));
            }
            (void)baseAt;
            return worst;
        };
        const double thudToTine = tableSwitchWorst(0, 2);
        check(thudToTine < 2.0, "J2: OSC A table switch does not click",
              "worst step/slew = " + std::to_string(thudToTine));
    }
    {
        // J2: the same for the sample slot. Selecting another one-shot used to
        // restart the player at START in one sample, jumping from wherever the
        // outgoing sample was to wherever the incoming one begins.
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_OSCA_LEVEL)] = 0.0f;
        p[(size_t)dpid(0, DP_NOISE_LEVEL)] = 0.0f;
        p[(size_t)dpid(0, DP_OSCB_TABLE)] = 5.0f;      // 808BD: low and tonal
        p[(size_t)dpid(0, DP_OSCB_LEVEL)] = 1.0f;
        p[(size_t)dpid(0, DP_OSCB_TUNE)] = -12.0f;     // half rate: a small slew
        p[(size_t)dpid(0, DP_OSCB_POS)] = 0.05f;
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.01f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 2.0f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 1.0f;
        p[(size_t)dpid(0, DP_FLT_ON)] = 0;
        p[(size_t)dpid(0, DP_PENV_AMT)] = 0.0f;
        double worst = 0;
        for (int k = 0; k < 24; k++) {
            auto _de33 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de33; e.prepare(48000); e.setTables(allTables()); e.setParams(p);
            e.trigger(0, 1.0f);
            auto before = renderMain(e, 6000 + k * 16);
            e.setParam(dpid(0, DP_OSCB_TABLE), 0.0f);   // -> 808BD alt
            auto after = renderMain(e, 1200);
            worst = std::max(worst, switchRatio(before, after));
        }
        check(worst < 2.0, "J2: sample-slot switch does not click",
              "worst step/slew = " + std::to_string(worst));
    }
    {
        // J3: publish new table sets from the message thread while the audio
        // thread renders. Two invariants: the audio thread never sees a torn or
        // freed set (the render stays finite and keeps sounding), and no table
        // is ever DESTROYED on the audio thread. The custom deleter below
        // records which thread each destruction ran on.
        //
        // Under the old scheme (atomic_load on a shared_ptr, a single retired_
        // slot) the audio thread's snapshot holds a reference for the whole
        // render call, so two publishes inside one render drop the last
        // message-thread reference and the free lands on the audio thread when
        // the snapshot dies. Long render calls plus cheap synthetic tables make
        // that window wide enough to hit within a second.
        auto makeTinyTable = [](int seedIdx) {
            auto* g = new GeneratedTable();
            g->name = "J3";
            g->frames = 1;
            g->mips = 4;
            g->size = SIZE;
            g->data.assign((size_t)(g->frames * g->mips * g->size), 0.0f);
            for (int m = 0; m < g->mips; m++)
                for (int i = 0; i < g->size; i++)
                    g->data[(size_t)(m * g->size + i)] =
                        0.5f * (float)std::sin(2 * M_PI * (i + seedIdx) / g->size);
            return g;
        };
        std::atomic<bool> stop{false};
        std::atomic<int> freedOnAudio{0}, freedTotal{0}, publishes{0};
        std::atomic<bool> allFinite{true}, everSounded{false};
        std::atomic<bool> audioIdSet{false};
        std::thread::id audioId;

        auto _de34 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de34; e.prepare(48000);
        e.setTables({TablePtr(makeTinyTable(0))});
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_OSCA_TABLE)] = 0.0f;
        p[(size_t)dpid(0, DP_OSCB_LEVEL)] = 0.0f;
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.0f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 10.0f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 1.0f;
        e.setParams(p);

        std::thread audio([&] {
            audioId = std::this_thread::get_id();
            audioIdSet.store(true);
            while (!stop.load()) {
                e.trigger(0, 1.0f);
                for (int k = 0; k < 8; k++) {
                    auto b = renderMain(e, 8192);   // long calls: a wide window
                    if (!finite(b)) allFinite.store(false);
                    if (rms(b) > 1e-5) everSounded.store(true);
                }
            }
        });
        while (!audioIdSet.load()) { /* spin until the worker publishes its id */ }
        // Publish in pairs: the second publish is what used to drop the last
        // message-thread reference to a set the audio thread may still hold.
        for (int iter = 0; iter < 3000; iter++) {
            e.setTables({TablePtr(makeTinyTable(iter), [&](const GeneratedTable* g) {
                freedTotal.fetch_add(1);
                if (std::this_thread::get_id() == audioId) freedOnAudio.fetch_add(1);
                delete g;
            })});
            e.setTables({TablePtr(makeTinyTable(iter), [&](const GeneratedTable* g) {
                freedTotal.fetch_add(1);
                if (std::this_thread::get_id() == audioId) freedOnAudio.fetch_add(1);
                delete g;
            })});
            publishes.fetch_add(2);
        }
        stop.store(true);
        audio.join();
        e.setTables(allTables());   // drop the last instrumented set
        check(allFinite.load() && everSounded.load(),
              "J3: concurrent setTables keeps the render finite and sounding");
        check(freedTotal.load() > 0 && freedOnAudio.load() == 0,
              "J3: no table set is ever freed on the audio thread",
              "publishes=" + std::to_string(publishes.load()) +
              " freed=" + std::to_string(freedTotal.load()) +
              " onAudio=" + std::to_string(freedOnAudio.load()));
    }
    {
        // J3: an instance that is loaded but never renders — a bypassed plugin,
        // or a stopped transport in a host that skips processBlock — must still
        // reclaim. Its epoch never advances, so the distance rule alone would
        // hold every retired set forever and repeated table imports would pile
        // up. drainRetiredTables short-circuits on an even (quiescent) epoch.
        std::atomic<int> alive{0};
        {
            auto _de35 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de35; e.prepare(48000);
            for (int iter = 0; iter < 200; iter++) {
                auto* g = new GeneratedTable();
                g->name = "J3idle"; g->frames = 1; g->mips = 1; g->size = SIZE;
                g->data.assign((size_t)SIZE, 0.0f);
                alive.fetch_add(1);
                e.setTables({TablePtr(g, [&](const GeneratedTable* t) {
                    alive.fetch_add(-1); delete t;
                })});
            }
            // 200 publishes with no render at all: at most the live set may
            // still be held. Anything more means retired sets are accumulating.
            check(alive.load() <= 1,
                  "J3: a never-rendered instance still reclaims retired tables",
                  "still alive after 200 publishes: " + std::to_string(alive.load()));
        }
        check(alive.load() == 0, "J3: destroying the engine frees the live set",
              "alive=" + std::to_string(alive.load()));
    }
    {
        // D8: the FX gate must never truncate a tail. A 6 s reverb tail is the
        // hardest case: the chain is fed for 20 ms and then rings for seconds
        // with the pad voice long dead. Walk 100 ms windows and require the
        // decay to stay smooth until it passes below the gate threshold — a
        // gate that fired early shows up as a window collapsing to nothing.
        auto p = defaultDrumParams();
        p[(size_t)dgfx(DP_FXDRIVE_ON)] = 0;
        p[(size_t)dgfx(DP_FXCOMP_ON)] = 0;
        p[(size_t)dgfx(DP_FXCHORUS_ON)] = 0;
        p[(size_t)dgfx(DP_FXDELAY_ON)] = 0;
        p[(size_t)dgfx(DP_FXREVERB_ON)] = 1;
        p[(size_t)dgfx(DP_FXREVERB_SIZE)] = 1.0f;   // longest tail
        p[(size_t)dgfx(DP_FXREVERB_MIX)] = 1.0f;
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.001f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 0.01f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 0.01f;       // 20 ms of input, then silence
        auto _de36 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de36; e.prepare(48000); e.enablePadFx(true);
        e.setTables(allTables()); e.setParams(p);
        e.trigger(0, 1.0f);
        std::vector<double> win;
        std::vector<int> active;
        for (int k = 0; k < 120; k++) {                // 12 s in 100 ms windows
            auto b = renderMain(e, 4800);
            win.push_back(rms(b));
            active.push_back(e.activeFxChains());
        }
        // Windows 1.. are pure tail. Require a smooth decay while the tail is
        // still above the gate's own -100 dBFS threshold.
        bool smooth = true; int badAt = -1; double badRatio = 1;
        for (size_t k = 2; k < win.size(); k++) {
            if (win[k - 1] < 1e-5) break;              // below the gate threshold
            const double ratio = win[k] / win[k - 1];
            if (ratio < 0.4) { smooth = false; badAt = (int)k; badRatio = ratio; break; }
        }
        check(win[1] > 1e-4, "D8: the gate test actually produces a long tail",
              "w1=" + std::to_string(win[1]));
        check(smooth, "D8: the FX gate does not truncate a reverb tail",
              badAt < 0 ? "smooth to the floor"
                        : ("window " + std::to_string(badAt) + " ratio "
                           + std::to_string(badRatio)));
        // The fifteen silent chains gate off within the 250 ms hold, leaving
        // only the one that is actually ringing.
        check(active[5] == 1, "D8: only the sounding pad's chain keeps running",
              "active=" + std::to_string(active[5]));
        // Safety invariant: a chain is never gated while it is still audible.
        bool neverCutAudible = true; int cutAt = -1;
        for (size_t k = 0; k < win.size(); k++)
            if (win[k] > 1e-4 && active[k] < 1) { neverCutAudible = false; cutAt = (int)k; }
        check(neverCutAudible, "D8: no chain is gated while its tail is audible",
              cutAt < 0 ? "" : ("window " + std::to_string(cutAt)));
    }
    {
        // D8: un-gating must not click. Let every chain gate off, then hit the
        // pad again and check the attack has no step beyond its own slew rate.
        auto p = defaultDrumParams();
        p[(size_t)dpid(0, DP_AENV_ATT)] = 0.05f;
        p[(size_t)dpid(0, DP_AENV_HOLD)] = 0.2f;
        p[(size_t)dpid(0, DP_AENV_DEC)] = 0.2f;
        auto _de37 = std::make_unique<DrumEngine>(); DrumEngine& e = *_de37; e.prepare(48000); e.enablePadFx(true);
        e.setTables(allTables()); e.setParams(p);
        e.trigger(0, 1.0f);
        auto first = renderMain(e, 48000);            // hit, then 1 s to settle
        for (int k = 0; k < 4; k++) renderMain(e, 48000);   // 4 s of silence: all gated
        check(e.activeFxChains() == 0, "D8: all chains gated after 5 s of silence",
              "active=" + std::to_string(e.activeFxChains()));
        e.trigger(0, 1.0f);
        auto again = renderMain(e, 12000);
        const double base = maxStep(first, 2400, 12000);
        const double atWake = maxStep(again, 1, 4800);
        check(finite(again) && atWake < base * 2.0,
              "D8: re-engaging a gated chain does not click",
              "step=" + std::to_string(atWake) + " baseline=" + std::to_string(base));
    }

    printf("\n== 6. DrumKits ==\n");
    {
        const auto& kits = factoryKits();
        check(kits.size() == 23, "23 factory kits");
        check(kits[0].name == "TR-VOID" && kits[1].name == "ROOM ONE" && kits[2].name == "BITCRUSH",
              "original kit names/order stay stable");
        check(kits[3].name == "808 CLASSIC" && kits[11].name == "LIVE ROOM" && kits[12].name == "UZU"
              && kits[13].name == "808+UZU HYBRID",
              "expanded kit bank names/order");
        check(kits[14].name == "NEON GRID" && kits[15].name == "ACID CAVE"
              && kits[16].name == "BOOM BAP" && kits[17].name == "PIRATE RADIO",
              "authored kit bank names/order");
        check(kits[18].name == "CC0 IMPACT", "CC0 factory kit is appended");
        check(kits[19].name == "CC0 BOUNCE", "second CC0 factory kit is appended");
        check(kits[20].name == "CC0 WAREHOUSE" && kits[21].name == "CC0 DEEP HOUSE"
              && kits[22].name == "CC0 BASS RUSH", "three CC0 style kits are appended");
        bool dryFactoryDrums = true;
        for (const auto& kit : kits) {
            const auto params = applyKit(kit);
            dryFactoryDrums &= params[dgfx(DP_FXREVERB_ON)] == 0.0f
                && params[dgfx(DP_FXREVERB_MIX)] == 0.0f;
            for (int i = 0; i < DR_NPADS; ++i)
                if (i < 2 || kit.padNames[(size_t)i].rfind("KICK", 0) == 0)
                    dryFactoryDrums &= params[dpid(i, DP_FXREVERB_ON)] == 0.0f
                        && params[dpid(i, DP_FXREVERB_MIX)] == 0.0f;
        }
        check(dryFactoryDrums, "factory kits keep drum buses and bass drums dry");
        auto classic = applyKit(kits[3]);
        check(classic[dpid(0, DP_OSCB_TABLE)] == 5
              && classic[dpid(8, DP_OSCB_TABLE)] == 13
              && classic[dpid(10, DP_OSCB_TABLE)] == 15
              && classic[dpid(14, DP_OSCB_TABLE)] == 8,
              "808 CLASSIC maps new kick, tom, and percussion samples");
        auto uzu = applyKit(kits[12]);
        check(uzu[dpid(0, DP_OSCB_TABLE)] == 16
              && uzu[dpid(15, DP_OSCB_TABLE)] == 31
              && uzu[dpid(0, DP_OSCA_LEVEL)] == 0
              && std::abs(uzu[dpid(0, DP_OSCB_LEVEL)] - 0.92f) < 1.0e-6f,
              "UZU factory kit maps all 16 imported one-shots");
        auto hybrid = applyKit(kits[13]);
        check(hybrid[dpid(0, DP_OSCB_TABLE)] == 16
              && hybrid[dpid(15, DP_OSCB_TABLE)] == 31
              && hybrid[dpid(0, DP_OSCA_LEVEL)] > 0
              && hybrid[dpid(0, DP_OSCB_LEVEL)] > 0,
              "hybrid kit keeps oscillator and sample layers active");
        auto impact = applyKit(kits[18]);
        check(impact[dpid(0, DP_OSCB_TABLE)] == 32
              && impact[dpid(15, DP_OSCB_TABLE)] == 40
              && impact[dpid(15, DP_OSCB_PHASE)] == 1
              && impact[dpid(5, DP_CHOKE)] == 1 && impact[dpid(6, DP_CHOKE)] == 1,
              "CC0 IMPACT maps the appended shared sample bank");
        auto bounce = applyKit(kits[19]);
        check(bounce[dpid(0, DP_OSCB_TABLE)] == 41
              && bounce[dpid(13, DP_OSCB_TABLE)] == 43
              && bounce[dpid(15, DP_OSCB_TABLE)] == 51,
              "CC0 BOUNCE maps the expanded shared sample bank");
        auto house = applyKit(kits[21]);
        auto rush = applyKit(kits[22]);
        check(house[DG_SEQ_BPM] == 122.0f && house[dgfx(DP_FXDELAY_ON)] == 1.0f
              && rush[dpid(1, DP_OSCB_TABLE)] == 44.0f,
              "CC0 style kit parameters map correctly");

        // MINIMAL drives only its kicks and toms, at 50% wet (kits.ts
        // minimalParams()). The untouched pads must stay dry, or the whole kit
        // clips instead of just its low end.
        auto minimal = applyKit(kits[9]);
        bool drivenPads = true, dryPads = true;
        for (int i = 0; i < DR_NPADS; ++i) {
            const bool wantDriven = i == 0 || i == 1 || i == 8 || i == 9 || i == 10;
            const bool on = minimal[dpid(i, DP_FXDRIVE_ON)] > 0.5f;
            if (on != wantDriven) { (wantDriven ? drivenPads : dryPads) = false; continue; }
            if (wantDriven && std::abs(minimal[dpid(i, DP_FXDRIVE_MIX)] - 0.5f) > 1.0e-6f)
                drivenPads = false;
        }
        check(kits[9].name == "MINIMAL", "kit 9 is MINIMAL");
        check(drivenPads, "MINIMAL drives kicks and toms at 50% mix");
        check(dryPads, "MINIMAL leaves every other pad undriven");

        // The off-beat 3/11 pokes live on TOM LO, not PERC 1, across every kit
        // sharing the TR-VOID grid (kits 0..13; 14+ author their own patterns).
        // Mirrors DrumKits.cpp patIdx(), which is file-local to that TU.
        const auto stepsFor = [](const DrumKit& k, int padI) {
            std::vector<int> steps;
            for (int s = 0; s < DR_STEPS; ++s)
                if (k.patterns[(size_t)(padI * DR_STEPS + s)] != 0) steps.push_back(s);
            return steps;
        };
        bool tomPokes = true, percClear = true;
        for (size_t i = 0; i < 14; ++i) {
            if (stepsFor(kits[i], 8) != std::vector<int>({ 3, 11 })) tomPokes = false;
            if (!stepsFor(kits[i], 12).empty()) percClear = false;
        }
        check(tomPokes, "shared-grid kits voice the 3/11 pokes on TOM LO");
        check(percClear, "shared-grid kits leave PERC 1 empty");

        // Every override pid resolves and its value is within [min,max].
        bool allResolve = true, allInRange = true;
        std::string badPid;
        for (const auto& kit : kits)
            for (const auto& [pid, v] : kit.params) {
                int id = drumIdFromString(pid);
                if (id < 0) {
                    const int field = legacyDrumFxField(pid);
                    if (field >= 0) id = dpid(0, field);
                }
                if (id < 0) { allResolve = false; badPid = kit.name + ":" + pid; continue; }
                const auto& pi = drumParamInfo()[(size_t)id];
                if (v < pi.min || v > pi.max) {
                    allInRange = false;
                    badPid = kit.name + ":" + pid + "=" + std::to_string(v);
                }
            }
        check(allResolve, "all override pids resolve", badPid);
        check(allInRange, "all override values within [min,max]", badPid);

        // Structural invariants: classic kits (0-13) share the TR-VOID pad map
        // and a single pattern; authored kits (14..17) ship their own pads and
        // an A A A B chain. CC0 IMPACT is a sample-bank layout with the shared
        // grid (kits.test.ts asserts the same on the web side).
        for (size_t k = 0; k < kits.size(); ++k) {
            const auto& kit = kits[k];
            check((int)kit.patterns.size() == DR_NPATTERNS * DR_NPADS * DR_STEPS,
                  kit.name + " patterns 4*16*16");
            const bool authored = (k >= 14 && k < 18) || k >= 20;
            check(kit.chain == (authored ? std::vector<int>{0, 1, 2, 3} : std::vector<int>{0}),
                  kit.name + (authored ? " chain {0,1,2,3}" : " chain {0}"));
            const bool sharedGrid = k < 14;
            check(kit.padNames[0] == "KICK"
                      && (sharedGrid ? kit.padNames[15] == "GLITCH" : !kit.padNames[15].empty()),
                  kit.name + " pad names");
        }

        // Kit values land on the right flat ids through applyKit.
        auto findOverride = [](const DrumKit& k, const std::string& pid, float fallback) {
            float out = fallback;
            for (const auto& [p, v] : k.params) if (p == pid) out = v;
            return out;
        };
        auto tv = applyKit(kits[0]);
        check(tv[DG_SEQ_BPM] == 126.0f, "TR-VOID bpm 126");
        check(tv[dpid(0, DP_OSCA_TUNE)] == -26.0f &&
              tv[dpid(1, DP_OSCA_TUNE)] == -19.0f &&
              tv[dpid(2, DP_OSCA_TUNE)] == -12.0f,
              "TR-VOID kick/snare oscillators pitched down one octave");
        check(tv[dpid(5, DP_CHOKE)] == 1.0f && tv[dpid(6, DP_CHOKE)] == 1.0f &&
              tv[dpid(5, DP_FLT_ON)] == 1.0f && tv[dpid(6, DP_FLT_ON)] == 1.0f,
              "TR-VOID hats choke 1 + flt.on");
        check(tv[dpid(5, DP_RING_MIX)] == 0.18f && tv[dpid(6, DP_RING_MIX)] == 0.28f &&
              tv[dpid(7, DP_RING_MIX)] == 0.46f && tv[dpid(11, DP_RING_MIX)] == 0.62f,
              "TR-VOID hats/ride/crash use metallic ring carriers");
        check(tv[dpid(12, DP_RING_FREQ)] == 731.0f && tv[dpid(12, DP_RING_MIX)] == 0.78f &&
              tv[dpid(13, DP_RING_FREQ)] == 3271.0f && tv[dpid(13, DP_RING_MIX)] == 0.88f,
              "TR-VOID PERC 1/2 use bell/cymbal ring carriers");
        check(tv[dpid(12, DP_AENV_DEC)] == 0.16f && tv[dpid(13, DP_AENV_DEC)] == 0.20f,
              "TR-VOID PERC 1/2 use short decay times");
        check(tv[dpid(8, DP_OSCA_TUNE)] == -19.0f && tv[dpid(9, DP_OSCA_TUNE)] == -12.0f &&
              tv[dpid(10, DP_OSCA_TUNE)] == -5.0f &&
              tv[dpid(8, DP_AENV_DEC)] == 0.28f && tv[dpid(9, DP_AENV_DEC)] == 0.24f &&
              tv[dpid(10, DP_AENV_DEC)] == 0.20f,
              "TR-VOID toms are seven semitones deeper with shorter tails");
        // Non-overridden params keep defaults.
        check(tv[dpid(1, DP_PAN)] == defaultDrumParams()[dpid(1, DP_PAN)],
              "applyKit keeps defaults elsewhere");

        // Patterns: pad 0 hits on steps 0/4/8/12, accent (2) on step 0 only.
        auto pidx = [](int pat, int padI, int step) {
            return pat * DR_NPADS * DR_STEPS + padI * DR_STEPS + step;
        };
        const auto& pats = kits[0].patterns;
        bool kickOk = pats[pidx(0, 0, 0)] == 2 && pats[pidx(0, 0, 4)] == 1 &&
                      pats[pidx(0, 0, 8)] == 1 && pats[pidx(0, 0, 12)] == 1;
        for (int s = 0; s < DR_STEPS; s++)
            if (s % 4 != 0 && pats[pidx(0, 0, s)] != 0) kickOk = false;
        check(kickOk, "TR-VOID kick on 0/4/8/12, accent on 0");

        auto ro = applyKit(kits[1]);
        check(ro[DG_SEQ_BPM] == 116.0f, "ROOM ONE bpm 116");
        check(findOverride(kits[1], "pad0.penv.amt", -999.0f) == 12.0f,
              "ROOM ONE penv.amt = round(22 * 0.55)");

        auto bc = applyKit(kits[2]);
        bool allGrit = true;
        for (int i = 0; i < DR_NPADS; i++)
            if (bc[dpid(i, DP_OSCA_TABLE)] != 3.0f) allGrit = false;
        check(allGrit && bc[DG_SEQ_BPM] == 140.0f, "BITCRUSH oscA.table 3 on all pads, bpm 140");

        // Every authored kit must produce a finite, audible kick when loaded.
        // This catches valid-but-useless combinations such as a silent table,
        // closed filter, or zero level that range validation cannot detect.
        for (const auto& kit : kits) {
            auto _de38 = std::make_unique<DrumEngine>(); DrumEngine& smoke = *_de38; smoke.prepare(48000); smoke.setTables(allTables());
            smoke.setParams(applyKit(kit));
            smoke.trigger(0, 1.0f);
            const auto hit = renderMain(smoke, 12000);
            check(finite(hit) && rms(hit) > 1e-5 && peak(hit) < 4.0f,
                  kit.name + " kick is finite, audible, and bounded");
        }

        // End to end: TR-VOID into a DrumEngine, one bar of audio on MAIN.
        auto _de39 = std::make_unique<DrumEngine>(); DrumEngine& ke = *_de39; ke.prepare(48000); ke.setTables(allTables());
        ke.setParams(tv);
        ke.setPatterns(kits[0].patterns.data(), (int)kits[0].patterns.size());
        ke.setChain(kits[0].chain.data(), (int)kits[0].chain.size());
        ke.play();
        auto bar = renderMain(ke, 96000);   // 1 bar @ 126 bpm ~ 91429 samples
        check(finite(bar) && rms(bar) > 1e-4, "TR-VOID plays a bar on MAIN",
              "rms=" + std::to_string(rms(bar)));
        ke.stop();
    }

    printf("\n== 7. DrumPatches ==\n");
    {
        const auto& bank = factoryPatches();
        // Bank parity with src/drum/patches.ts FACTORY_PATCHES.
        check(bank.size() == 36, "36 factory patches");
        check(bank[0].name == "BD DEEP" && bank[3].name == "BD 808" &&
              bank[8].name == "HH 808" && bank[11].name == "CY 808" &&
              bank[16].name == "PC BELL" && bank[17].name == "PC CYMBAL" &&
              bank[19].name == "PC GLITCH" && bank[20].name == "HX BD UZU" &&
              bank[35].name == "HX MOD", "patch names/order match web");

        // Every override id resolves as a pad-relative field (never out/choke)
        // and its value is within [min,max].
        bool allResolve = true, allInRange = true, noRouting = true;
        std::string bad;
        for (const auto& p : bank)
            for (const auto& [rel, v] : p.params) {
                int f = drumIdFromString("pad0." + rel);
                if (f < 0 || f >= DPAD_NFIELDS) { allResolve = false; bad = p.name + ":" + rel; continue; }
                if (f == DP_CHOKE || f == DP_OUT) { noRouting = false; bad = p.name + ":" + rel; }
                const auto& pi = drumParamInfo()[(size_t)f];
                if (v < pi.min || v > pi.max) {
                    allInRange = false;
                    bad = p.name + ":" + rel + "=" + std::to_string(v);
                }
            }
        check(allResolve, "all patch ids resolve as pad fields", bad);
        check(allInRange, "all patch values within [min,max]", bad);
        check(noRouting, "no patch touches out/choke", bad);
        // Factory patches reference valid oscillator tables and sample slots.
        bool tablesOk = true;
        for (const auto& p : bank)
            for (const auto& [rel, v] : p.params)
                if ((rel == "oscA.table" && (v < 0 || v > 14))
                    || (rel == "oscB.table" && (v < 0 || v >= (float)DRUM_SAMPLE_NAMES.size())))
                    tablesOk = false;
        check(tablesOk, "factory patches use valid built-in oscillator/sample tables");
        // Spot-check 3 patches against the hardcoded web values (patches.ts).
        auto val = [](const PadPatch& p, const char* rel, float fallback) {
            for (const auto& [r, v] : p.params) if (r == rel) return v;
            return fallback;
        };
        bool hybridLayers = true;
        for (size_t i = 20; i < bank.size(); ++i)
            if (val(bank[i], "oscA.level", 0) <= 0 || val(bank[i], "oscB.level", 0) <= 0)
                hybridLayers = false;
        check(hybridLayers, "16 HX patches keep oscillator and sample layers active");
        const auto& bd = bank[0];   // BD DEEP
        check(val(bd, "oscA.table", -1) == 0.0f && val(bd, "oscA.tune", 0) == -26.0f &&
              val(bd, "penv.amt", 0) == 24.0f && val(bd, "penv.dec", 0) == 0.05f &&
              val(bd, "aenv.dec", 0) == 0.42f && val(bd, "aenv.curve", 0) == 0.45f &&
              val(bd, "fx.reverb.on", -1) == 0.0f,
              "BD DEEP values match web");
        const auto& hh = bank[8];   // HH 808
        check(val(hh, "oscA.level", -1) == 0.0f && val(hh, "oscB.table", -1) == 2.0f &&
              val(hh, "oscB.level", 0) == 0.9f && val(hh, "aenv.dec", 0) == 0.12f &&
              val(hh, "flt.on", 0) == 1.0f && val(hh, "flt.type", -1) == 3.0f &&
              val(hh, "flt.cut", 0) == 7200.0f && val(hh, "ring.freq", 0) == 6389.0f &&
              val(hh, "ring.mix", 0) == 0.18f && val(hh, "lvl", 0) == 0.7f &&
              hh.params.size() == 10,
              "HH 808 values match web");
        const auto& cy = bank[11];  // CY 808
        check(val(cy, "oscA.level", -1) == 0.0f && val(cy, "oscB.table", -1) == 4.0f &&
              val(cy, "oscB.level", 0) == 0.9f && val(cy, "aenv.dec", 0) == 1.7f &&
              val(cy, "aenv.curve", 0) == 0.25f && val(cy, "flt.on", 0) == 1.0f &&
              val(cy, "flt.type", -1) == 3.0f && val(cy, "flt.cut", 0) == 3800.0f &&
              val(cy, "ring.freq", 0) == 2741.0f && val(cy, "ring.mix", 0) == 0.62f &&
              val(cy, "lvl", 0) == 0.72f && cy.params.size() == 11,
              "CY 808 values match web");

        // applyPatchToPad(3, BD DEEP): every included pad3 field gets defaults
        // ∪ overrides; pad3.out/choke and the other pads stay untouched.
        auto pv = defaultDrumParams();
        const auto d0 = pv;
        // Dirty pad 2/3/4 state that must survive or be reset correctly.
        pv[dpid(3, DP_OUT)] = 2.0f;                   // routing must survive
        pv[dpid(3, DP_CHOKE)] = 4.0f;
        pv[dpid(3, DP_NOISE_LEVEL)] = 0.77f;          // included, not overridden -> reset
        pv[dpid(2, DP_OSCA_TUNE)] = 11.0f;            // neighbors must survive
        pv[dpid(4, DP_AENV_DEC)] = 3.5f;
        auto entries = applyPatchToPad(3, bd);
        check((int)entries.size() == DPAD_NFIELDS - 2, "entries cover all included fields",
              std::to_string(entries.size()));
        bool inPad3 = true, hasRouting = false;
        for (const auto& [id, v] : entries) {
            (void)v;
            if (id < dpid(3, 0) || id >= dpid(4, 0)) inPad3 = false;
            if (id == dpid(3, DP_OUT) || id == dpid(3, DP_CHOKE)) hasRouting = true;
        }
        check(inPad3, "all entries target pad 3");
        check(!hasRouting, "no entry for pad3.out/choke");
        for (const auto& [id, v] : entries) pv[(size_t)id] = v;
        check(pv[dpid(3, DP_OSCA_TUNE)] == -26.0f && pv[dpid(3, DP_PENV_AMT)] == 24.0f &&
              pv[dpid(3, DP_AENV_DEC)] == 0.42f && pv[dpid(3, DP_LVL)] == val(bd, "lvl", 0),
              "overrides land on pad 3");
        check(pv[dpid(3, DP_NOISE_LEVEL)] == d0[dpid(3, DP_NOISE_LEVEL)] &&
              pv[dpid(3, DP_PAN)] == d0[dpid(3, DP_PAN)],
              "non-overridden included fields reset to defaults");
        check(pv[dpid(3, DP_OUT)] == 2.0f && pv[dpid(3, DP_CHOKE)] == 4.0f,
              "pad3 out/choke untouched");
        check(pv[dpid(2, DP_OSCA_TUNE)] == 11.0f && pv[dpid(4, DP_AENV_DEC)] == 3.5f,
              "pad 2 / pad 4 untouched");
    }

    printf("\n== COMP side-chain and KIT MIX capture ==\n");
    {
        // Pad 2 holds a tone on MAIN; pad 1 (the kick) plays on AUX 1, so MAIN
        // only changes when pad 2's compressor is keyed by it.
        struct Run { float before = 0, during = 0; };
        auto run = [](int sc, bool kick, const float* extKey = nullptr, bool capture = false,
                      std::vector<float>* kickOut = nullptr, DrumEngine* keep = nullptr) {
            auto p = defaultDrumParams();
            p[(size_t)dpid(1, DP_AENV_HOLD)] = 0.25f;
            p[(size_t)dpid(1, DP_AENV_DEC)] = 4.0f;
            p[(size_t)dpid(1, DP_FXCOMP_ON)] = 1.0f;
            p[(size_t)dpid(1, DP_FXCOMP_THR)] = -40.0f;
            p[(size_t)dpid(1, DP_FXCOMP_RATIO)] = 20.0f;
            p[(size_t)dpid(1, DP_FXCOMP_ATT)] = 0.001f;
            p[(size_t)dpid(1, DP_FXCOMP_REL)] = 0.05f;
            p[(size_t)dpid(1, DP_FXCOMP_SC)] = (float)sc;
            p[(size_t)dpid(1, DP_FXREVERB_ON)] = 0.0f;
            p[(size_t)dpid(0, DP_OUT)] = 1.0f;
            p[(size_t)dpid(0, DP_LVL)] = 1.0f;
            p[(size_t)dpid(0, DP_OSCA_LEVEL)] = 1.0f;
            p[(size_t)dpid(0, DP_AENV_DEC)] = 1.0f;
            auto _de40 = std::make_unique<DrumEngine>(); DrumEngine& local = *_de40;
            DrumEngine& e = keep ? *keep : local;
            e.prepare(48000); e.enablePadFx(true); e.setTables(allTables()); e.setParams(p);
            e.setPadCapture(capture);
            auto render = [&](int n) {
                const float* keys[KEY_CHANNELS] = {nullptr, extKey, nullptr, nullptr, nullptr};
                std::vector<float> kickBuf((size_t)n, 0.0f);
                e.setSidechainInput(extKey ? keys : nullptr);
                e.setKickKeyOutput(kickOut ? kickBuf.data() : nullptr);
                auto out = renderBuses(e, n)[0];
                if (kickOut) kickOut->insert(kickOut->end(), kickBuf.begin(), kickBuf.end());
                return out;
            };
            e.trigger(1, 1.0f);
            Run r;
            r.before = rms(render(4800));
            if (kick) e.trigger(0, 1.0f);
            r.during = rms(render(2400));
            return r;
        };
        const auto plain = run(0, true), keyed = run(1, true), idle = run(1, false);
        check(plain.during > plain.before * 0.7f, "unkeyed pad ignores the kick on another bus",
              std::to_string(plain.during / plain.before));
        check(keyed.during < idle.during * 0.5f, "pad keyed by PAD 01 ducks under the kick",
              std::to_string(keyed.during / idle.during));
        check(idle.during > idle.before * 0.7f, "a silent pad key leaves the keyed pad alone",
              std::to_string(idle.during / idle.before));

        // TRACK 2 (index 17) reads SQ-4 key channel 1; without a key bus it is silent.
        std::vector<float> loud(4800);
        for (size_t i = 0; i < loud.size(); ++i) loud[i] = 0.8f * (float)std::sin(2 * M_PI * 200 * (double)i / 48000);
        const auto external = run(17, false, loud.data()), standalone = run(17, false);
        check(external.during < standalone.during * 0.5f, "TRACK key ducks the pad through the key bus",
              std::to_string(external.during / standalone.during));
        check(standalone.during > standalone.before * 0.7f, "TRACK key without an SQ-4 bus is silent",
              std::to_string(standalone.during / standalone.before));

        // Kick key output and pad capture taps.
        std::vector<float> kickOut;
        auto e = std::make_unique<DrumEngine>();
        run(1, true, nullptr, true, &kickOut, e.get());
        check(kickOut.size() == 7200 && rms(kickOut) > 1e-3f, "pad 01 dry signal reaches the kick key output",
              std::to_string(rms(kickOut)));
        const auto& tone = e->padCapture(1);
        std::vector<float> latest(2048);
        check(tone.frames() == 7200 && e->padCapture(9).frames() == 7200, "every pad capture tap shares one frame count",
              std::to_string(tone.frames()));
        check(tone.readLatest(latest.data(), nullptr, 2048) && rms(latest) > 1e-4f,
              "pad capture delivers the post-FX pad signal");
        uint64_t cursor = 0, dropped = 0;
        std::vector<float> pulled(8192);
        const int got = tone.pull(cursor, pulled.data(), nullptr, 8192, &dropped);
        check(got == 7200 && dropped == 0 && cursor == 7200, "pad capture pulls continuously from a cursor",
              std::to_string(got));
        const auto& trace = e->compTrace(1, 0);
        check(trace.frames() > 0 && trace.readLatest(latest.data(), nullptr, 2048) && peak(latest) > 0.01f,
              "keyed pad compressor records its detector trace");
    }

    printf("\n%s\n", g_fail ? "FAILED" : "ALL PASS");
    return g_fail ? 1 : 0;
}
