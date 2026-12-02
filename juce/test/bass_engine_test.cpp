#include "InstrumentEqChecks.h"
// Headless verification harness for the BL-1 bass DSP core (no JUCE).
// Mirrors test/drum_engine_test.cpp's style; the lockstep reference is the
// web app under src/bass/ (params.ts, worklet-bass.js, seq.ts, patches.ts).
//
// Exits non-zero if any check fails.
#include "../source/bass/dsp/BassParams.h"
#include "../source/bass/dsp/BassEngine.h"
#include "../source/bass/dsp/BassFx.h"
#include "../source/bass/dsp/BassPatches.h"
#include "../source/dsp/Wavetables.h"
#include "drive_os_check.h"

#include <algorithm>
#include <cmath>
#include <climits>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace fable;

static int g_fail = 0;
static void check(bool cond, const std::string& name, const std::string& detail = "") {
    printf("  [%s] %s%s\n", cond ? "PASS" : "FAIL", name.c_str(),
           detail.empty() ? "" : ("  -> " + detail).c_str());
    if (!cond) g_fail++;
}
static std::string num(double v) { char b[64]; snprintf(b, sizeof b, "%.5f", v); return b; }

static bool finite(const std::vector<float>& v) {
    for (float x : v) if (!std::isfinite(x)) return false;
    return true;
}
static double rms(const std::vector<float>& v, int a, int b) {
    double s = 0; int n = 0;
    for (int i = a; i < b && i < (int)v.size(); i++) { s += (double)v[i] * v[i]; n++; }
    return n ? std::sqrt(s / n) : 0;
}
static float peak(const std::vector<float>& v) {
    float p = 0; for (float x : v) p = std::max(p, std::abs(x)); return p;
}
// Sign changes in v[a..b) — a cheap pitch proxy for the slide check.
static int crossings(const std::vector<float>& v, int a, int b) {
    int c = 0;
    for (int i = a + 1; i < b && i < (int)v.size(); i++)
        if ((v[i - 1] < 0.0f) != (v[i] < 0.0f)) c++;
    return c;
}


// Largest sample-to-sample step in [from, to) — the click detector.
static double maxDelta(const std::vector<float>& x, int from, int to) {
    double m = 0;
    from = std::max(1, from);
    to = std::min(to, (int)x.size());
    for (int i = from; i < to; i++) m = std::max(m, (double)std::abs(x[i] - x[i - 1]));
    return m;
}

// Octave-band energy in dB relative to the total, over bands that are the same
// absolute frequencies at any sample rate or block size.
static std::vector<double> bandProfileDb(const std::vector<float>& x, int N, double sr) {
    std::vector<double> re((size_t)N), im((size_t)N, 0.0);
    for (int i = 0; i < N; i++) {
        const double w = 0.5 - 0.5 * std::cos(2 * M_PI * i / (N - 1)); // Hann
        re[(size_t)i] = (i < (int)x.size() ? x[(size_t)i] : 0.0f) * w;
    }
    fft(re.data(), im.data(), N, false);
    static const double EDGES[] = {30, 60, 120, 240, 480, 960, 1920, 3840, 7680, 16000};
    const int nb = (int)(sizeof(EDGES) / sizeof(EDGES[0])) - 1;
    std::vector<double> band((size_t)nb, 0.0);
    double total = 1e-30;
    const double binHz = sr / N;
    for (int k = 1; k < N / 2; k++) {
        const double f = k * binHz;
        const double e = re[(size_t)k] * re[(size_t)k] + im[(size_t)k] * im[(size_t)k];
        for (int b = 0; b < nb; b++)
            if (f >= EDGES[b] && f < EDGES[b + 1]) { band[(size_t)b] += e; break; }
        if (f >= EDGES[0] && f < EDGES[nb]) total += e;
    }
    for (auto& v : band) v = 10 * std::log10(std::max(v, 1e-30) / total);
    return band;
}

// Inharmonic energy 20 Hz - 16 kHz relative to the fundamental's lobe, in dB.
// Blackman-Harris window (sidelobes < -92 dB); bins within 8 of a harmonic are
// masked, so only content the oscillator should not contain is counted.
static double inharmonicDb(const float* x, int N, double sr, double f0) {
    std::vector<double> re((size_t)N), im((size_t)N, 0.0);
    for (int i = 0; i < N; i++) {
        const double t = 2 * M_PI * i / (N - 1);
        const double w = 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2 * t) - 0.01168 * std::cos(3 * t);
        re[(size_t)i] = x[i] * w;
    }
    fft(re.data(), im.data(), N, false);
    const double bin = sr / N;
    std::vector<char> harm((size_t)N / 2, 0);
    for (int h = 1; h * f0 < sr * 0.5; h++) {
        const int c = (int)std::lround(h * f0 / bin);
        for (int k = std::max(0, c - 8); k <= c + 8 && k < N / 2; k++) harm[(size_t)k] = 1;
    }
    auto p2 = [&](int k) { return re[(size_t)k] * re[(size_t)k] + im[(size_t)k] * im[(size_t)k]; };
    double lobe = 0, inh = 0;
    const int c1 = (int)std::lround(f0 / bin);
    for (int k = std::max(0, c1 - 8); k <= c1 + 8; k++) lobe += p2(k);
    for (int k = (int)std::ceil(20 / bin); k < N / 2 && k * bin <= 16000; k++)
        if (!harm[(size_t)k]) inh += p2(k);
    return 10 * std::log10(std::max(inh, 1e-30) / lobe);
}

static const double SR = 48000.0;

static std::vector<TablePtr> makeTables() {
    std::vector<TablePtr> out;
    for (auto& g : generateTables())
        out.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
    return out;
}

// Render n samples in host-sized blocks, returning L. Records the sample
// index of every currentStep() change into stepAt if given.
static std::vector<float> render(BassEngine& e, int n, int block = 512,
                                 std::vector<std::pair<int, int>>* stepAt = nullptr) {
    std::vector<float> L((size_t)n), R((size_t)n);
    int last = e.currentStep();
    for (int at = 0; at < n; at += block) {
        int run = std::min(block, n - at);
        e.render(L.data() + at, R.data() + at, run);
        if (stepAt && e.currentStep() != last) {
            last = e.currentStep();
            stepAt->push_back({ last, at + run });
        }
    }
    return L;
}

int main() {
    check(instrumentEqChecks<fable::BassFx>([](auto& fx, double sr, bool on, float gain) {
        auto p = fable::defaultBassParams();
        for (const auto& d : fable::bassParamInfo())
            if (d.pid.find("fx.") != std::string::npos && d.pid.size() >= 3 && d.pid.substr(d.pid.size() - 3) == ".on")
                p[(size_t)d.id] = 0;
        const int base = 0;
        p[(size_t)(base + fable::BL_FXEQ_ON)] = on ? 1.f : 0.f;
        p[(size_t)(base + fable::BL_FXEQ_MID)] = gain;
        p[(size_t)(base + fable::BL_FXEQ_MFREQ)] = 1000;
        fx.prepare(sr);
        fx.setParams(p);
    }), "four-band EQ: neutral/bypass, +/-6 dB response and stereo isolation at three sample rates");
    printf("\n== BL-1 params (BassParams vs src/bass/params.ts) ==\n");
    {
        const auto& info = bassParamInfo();
        check((int)info.size() == BL_NUM_PARAMS, "descriptor count == BL_NUM_PARAMS",
              num((double)info.size()));
        bool ordered = true;
        for (int i = 0; i < (int)info.size(); i++) if (info[(size_t)i].id != i) ordered = false;
        check(ordered, "descriptors ordered by flat id");
        auto d = defaultBassParams();
        check(d[BL_OSC_TUNE] == 0.0f, "osc.tune default 0 ST", num(d[BL_OSC_TUNE]));
        check(d[BL_FLT_CUT] == 340.0f, "flt.cut default 340 Hz", num(d[BL_FLT_CUT]));
        check(d[BL_SEQ_BPM] == 138.0f, "seq.bpm default 138", num(d[BL_SEQ_BPM]));
        check(d[BL_SUB_OCT] == -1.0f, "sub.oct default -1", num(d[BL_SUB_OCT]));
        check(d[BL_FXDRIVE_ON] == 1.0f && d[BL_FXREVERB_ON] == 1.0f && d[BL_FXDELAY_ON] == 0.0f,
              "fx defaults: drive+reverb on, delay off");
        check(bassIdFromString("flt.cut") == BL_FLT_CUT, "id lookup flt.cut");
        check(bassIdFromString("nope") == -1, "unknown id -> -1");
    }

    printf("\n== packed patterns (seq.ts helpers) ==\n");
    {
        auto p = makeEmptyBassPatterns();
        check((int)p.size() == BL_PATTERN_BYTES, "pattern buffer is 4*16*3 bytes");
        check(getBassStep(p.data(), 2, 9).oct == 0, "empty pattern reads oct 0 (byte = 1)");
        BassSeqStep s; s.on = true; s.note = 7; s.oct = -1; s.acc = true; s.slide = true;
        setBassStep(p.data(), 1, 5, s);
        auto r = getBassStep(p.data(), 1, 5);
        check(r.on && r.acc && r.slide && r.note == 7 && r.oct == -1, "step round-trips");
        // Engine unpack combines note + oct into a semi offset.
        auto es = BassEngine::readStep(p.data(), 1, 5);
        check(es.on && es.acc && es.slide && es.semi == 7 - 12,
              "engine readStep semi = note + 12*oct", num(es.semi));
        s.note = 99; s.oct = 9;
        setBassStep(p.data(), 1, 6, s);
        r = getBassStep(p.data(), 1, 6);
        check(r.note == 11 && r.oct == 1, "note/oct clamp on write");
    }

    printf("\n== factory patches (patches.ts) ==\n");
    {
        const auto& bank = bassFactoryPatches();
        check((int)bank.size() == 22, "22 factory patches");
        check(bank[0].name == "ACID LINE" && bank[1].name == "RUBBER SUB"
              && bank[2].name == "NEON SQUELCH", "original patch names/order stay stable");
        check(bank[3].name == "DEEP DUB" && bank[11].name == "CLEAN SUB",
              "expanded patch bank names/order");
        bool allResolve = true, allInRange = true;
        std::string badOverride;
        for (const auto& patch : bank)
            for (const auto& [pid, value] : patch.params) {
                const int id = bassIdFromString(pid);
                if (id < 0) { allResolve = false; badOverride = patch.name + ":" + pid; continue; }
                const auto& info = bassParamInfo()[(size_t)id];
                if (value < info.min || value > info.max) {
                    allInRange = false;
                    badOverride = patch.name + ":" + pid + "=" + std::to_string(value);
                }
            }
        check(allResolve, "all bass patch override pids resolve", badOverride);
        check(allInRange, "all bass patch overrides are in range", badOverride);
        bool allNeutralTune = true;
        for (const auto& patch : bank)
            allNeutralTune = allNeutralTune && applyBassPatch(patch)[BL_OSC_TUNE] == 0.0f;
        check(allNeutralTune, "all factory bass patches use neutral oscillator tuning");
        const auto& acid = bank[0];
        auto s0 = getBassStep(acid.patterns.data(), 0, 0);
        check(s0.on && s0.acc && s0.note == 0 && s0.oct == 0, "acid A step 1: accented root");
        auto s3 = getBassStep(acid.patterns.data(), 0, 3);
        check(s3.on && s3.slide && s3.note == 3, "acid A step 4: slide into +3");
        auto s13 = getBassStep(acid.patterns.data(), 0, 13);
        check(s13.on && s13.acc && s13.oct == 1, "acid A step 14: accented +1 oct throw");
        check(bank[2].chain == std::vector<int>({ 0, 1 }), "NEON SQUELCH chains A->B");
        auto pv = applyBassPatch(bank[1]);
        check(pv[BL_FLT_CUT] == 210.0f, "RUBBER SUB overrides flt.cut=210", num(pv[BL_FLT_CUT]));
        check(pv[BL_OSC_TUNE] == 0.0f, "unlisted params keep defaults", num(pv[BL_OSC_TUNE]));
    }

    auto tables = makeTables();

    // Program-bank smoke test: every patch must create a finite, audible held
    // note. Parameter range checks alone cannot catch a closed/silent voice.
    for (const auto& patch : bassFactoryPatches()) {
        BassEngine smoke;
        smoke.prepare(SR);
        smoke.setTables(tables);
        smoke.setParams(applyBassPatch(patch));
        smoke.keyOn(0, 0.8f);
        const auto note = render(smoke, 12000);
        check(finite(note) && rms(note, 0, (int)note.size()) > 1e-5 && peak(note) < 4.0f,
              patch.name + " note is finite, audible, and bounded");
    }

    printf("\n== audition voice (keyOn/keyOff, worklet noteOn/release) ==\n");
    {
        BassEngine e;
        e.prepare(SR);
        e.setTables(tables);
        e.keyOn(12, 0.9f);
        auto held = render(e, 9600);
        check(finite(held), "output finite");
        check(rms(held, 2400, 9600) > 1e-3, "keyOn produces audio",
              num(rms(held, 2400, 9600)));
        check(e.vizGate && e.vizSemi == 12, "viz reports gate + semi 12");
        e.keyOff(12);
        auto tail = render(e, 48000);
        check(rms(tail, 40000, 48000) < 1e-4, "keyOff releases (0.08 s tail dies)",
              num(rms(tail, 40000, 48000)));
        check(!e.vizGate, "viz gate clears");
    }

    printf("\n== accent -> plain retrigger is click-free ==\n");
    {
        // Retrigger at a waveform peak, where a gain step is loudest. A twin
        // engine finds the peak; rendering is deterministic.
        auto start = [&](BassEngine& e) {
            e.prepare(SR);
            e.setTables(tables);
            e.keyOn(0, BL_ACCENT_VEL, true);
        };
        BassEngine probe; start(probe);
        const auto look = render(probe, 9600);
        int cut = 4800;
        for (int i = 4800; i < 9600; i++) if (std::abs(look[i]) > std::abs(look[cut])) cut = i;
        BassEngine e; start(e);
        auto a = render(e, cut + 1);
        e.keyOff(0);
        e.keyOn(0, BL_PLAIN_VEL, false);     // fresh note over a sounding voice
        auto b = render(e, 2400);
        // Unramped, the plain gain (0.72 vs ~1.4 accented) halves the peak in
        // one sample. The ramp leaves only the re-attack slope.
        const double level = std::abs((double)a.back());
        const double jump = std::abs((double)b[0] - a.back());
        check(jump < 0.1 * level, "gain change ramps instead of stepping",
              num(jump) + " at level " + num(level));
    }

    printf("\n== velocity retrigger on a sounding voice has no HF burst ==\n");
    {
        // A sine sub at C2 with full sustain and no filter env: a retrigger
        // changes only the gain. Any energy above ~1.5 kHz is the click that
        // the gain ramp spreads. The audible 1 ms ramp reaches -58 dB here;
        // the 4 ms ramp reaches -70 dB.
        BassEngine e;
        e.prepare(SR);
        e.setTables(tables);
        auto& p = e.params();
        p[BL_OSC_LEVEL] = 0; p[BL_SUB_LEVEL] = 1; p[BL_SUB_SHAPE] = 0;
        p[BL_AENV_ATT] = 0; p[BL_AENV_SUS] = 1; p[BL_FLT_ENV] = 0;
        e.snapParams();
        e.keyOn(0, 1.0f);
        auto a = render(e, 9600);
        const double level = rms(a, 4800, 9600) * std::sqrt(2.0);
        e.keyOff(0);
        e.keyOn(0, 0.25f);                    // same pitch, 12 dB quieter
        auto b = render(e, 4800);
        // Four cascaded one-pole high-passes at 1.5 kHz over the joined render.
        std::vector<float> x(a);
        x.insert(x.end(), b.begin(), b.end());
        const double c = std::exp(-2 * M_PI * 1500.0 / SR);
        std::vector<double> y(x.begin(), x.end());
        for (int s = 0; s < 4; s++) {
            double px = 0, py = 0;
            for (auto& v : y) { const double o = c * (py + v - px); px = v; py = o; v = o; }
        }
        double burst = 0, steady = 0;
        for (int i = 4800; i < 9600; i++) steady = std::max(steady, std::abs(y[(size_t)i]));
        for (int i = 9600; i < 9600 + 960; i++) burst = std::max(burst, std::abs(y[(size_t)i]));
        const double db = 20 * std::log10(std::max(burst, 1e-12) / level);
        check(db < -63, "gain ramp keeps the retrigger burst below -63 dB",
              num(db) + " dB (steady " + num(20 * std::log10(std::max(steady, 1e-12) / level)) + " dB)");
    }

    printf("\n== legato slide (last-note priority) ==\n");
    {
        BassEngine e;
        e.prepare(SR);
        e.setTables(tables);
        auto& p = e.params();
        p[BL_SLIDE_TIME] = 0.06f;
        p[BL_SUB_LEVEL] = 0;                 // clean single-osc pitch proxy
        p[BL_OSC_UNISON] = 1;
        e.keyOn(0, 0.9f);
        auto a = render(e, 24000);
        const int c0 = crossings(a, 12000, 24000);
        e.keyOn(12, 0.9f);                   // overlapping press = legato glide
        auto b = render(e, 24000);
        const int c1 = crossings(b, 12000, 24000);
        check(c1 > c0 * 3 / 2, "legato press glides pitch up an octave",
              num(c0) + " -> " + num(c1));
        // amp env never restarted: no silent gap across the transition
        check(rms(b, 0, 2400) > 1e-3, "no re-attack dip on the slide", num(rms(b, 0, 2400)));
        e.keyOff(12);
        auto back = render(e, 24000);
        const int c2 = crossings(back, 12000, 24000);
        check(c2 < c1, "release of the top key slides back to the held note",
              num(c1) + " -> " + num(c2));
        e.keyOff(0);
    }

    printf("\n== melodic POLY (standalone, worklet-bass.js polyFire) ==\n");
    {
        // Records the step sequence at each step boundary over `samples`.
        auto stepsOver = [&](BassEngine& e, int samples) {
            std::vector<int> seen; int last = -2;
            std::vector<float> l(64), r(64);
            for (int done = 0; done < samples; done += 64) {
                e.render(l.data(), r.data(), 64);
                if (e.currentStep() != last) { last = e.currentStep(); seen.push_back(last); }
            }
            return seen;
        };
        BassEngine e;
        e.prepare(SR);
        e.setTables(tables);
        auto pats = makeEmptyBassPatterns();
        for (int st = 0; st < 3; ++st) { BassSeqStep s; s.on = true; s.note = st; setBassStep(pats.data(), 0, st, s); }
        e.setPatterns(pats.data(), (int)pats.size());
        int chain[] = { 0, 1 };
        e.setChain(chain, 2);
        e.params()[BL_MASTER_SWING] = 0;
        SequenceRhythm grid; grid.enabled = true; grid.steps = 3;
        e.setSequenceRhythm(grid);
        e.play();
        const double dur = (60.0 / 138.0 / 4.0) * SR;
        const auto loop = stepsOver(e, (int)(dur * 7));
        check(loop.size() >= 7 && loop[0] == 0 && loop[1] == 1 && loop[2] == 2 && loop[3] == 0 && loop[6] == 0,
              "GRID 3 loops the first three cells of bar one", num((double)loop.size()));
        check(e.currentPattern() == 0, "POLY plays bar one regardless of the chain");
        // FIT 3 in one bar: three straight slots of 4/3 beats each.
        BassEngine f;
        f.prepare(SR); f.setTables(tables);
        f.setPatterns(pats.data(), (int)pats.size()); f.setChain(chain, 1);
        f.params()[BL_MASTER_SWING] = 0;
        SequenceRhythm fit = grid; fit.fit = true; fit.cycleBeats = 4;
        f.setSequenceRhythm(fit);
        f.play();
        const double slot = 60.0 / 138.0 * SR * 4.0 / 3.0;
        const auto fitSteps = stepsOver(f, (int)(slot * 1.5));
        check(fitSteps.size() == 2 && fitSteps[0] == 0 && fitSteps[1] == 1,
              "FIT 3 / 1 bar fires its second slot after 4/3 beats", num((double)fitSteps.size()));
        // Rotation shifts the source cells, not the clock.
        BassEngine g;
        g.prepare(SR); g.setTables(tables);
        g.setPatterns(pats.data(), (int)pats.size()); g.setChain(chain, 1);
        g.params()[BL_MASTER_SWING] = 0;
        SequenceRhythm rot = grid; rot.rotation = 1;
        g.setSequenceRhythm(rot);
        g.play();
        const auto rotSteps = stepsOver(g, (int)(dur * 2.5));
        check(rotSteps.size() >= 3 && rotSteps[0] == 2 && rotSteps[1] == 0 && rotSteps[2] == 1,
              "ROTATE 1 starts the loop on its last cell");
        // Turning POLY off mid-play re-phases onto the ordinary grid.
        e.setSequenceRhythm({});
        const auto back = stepsOver(e, (int)(dur * 3));
        check(!back.empty() && back.back() >= 0, "POLY off returns to the bar grid");
    }

    printf("\n== sequencer: step timing, gate frac, swing ==\n");
    {
        BassEngine e;
        e.prepare(SR);
        e.setTables(tables);
        auto pats = makeEmptyBassPatterns();
        BassSeqStep s; s.on = true; s.note = 0;
        setBassStep(pats.data(), 0, 0, s);
        e.setPatterns(pats.data(), (int)pats.size());
        int chain[] = { 0 };
        e.setChain(chain, 1);
        e.params()[BL_MASTER_SWING] = 0;

        const double dur = (60.0 / 138.0 / 4.0) * SR;   // ~5217 samples per 16th
        e.play();
        auto bar = render(e, (int)(dur * 16) + 64, 64);
        check(finite(bar), "bar output finite");
        check(rms(bar, 0, (int)(dur * BL_GATE_FRAC)) > 1e-3, "step 1 sounds");
        // gate closes at 0.55 * dur (classic 303 staccato) + 0.08 s release
        const int relEnd = (int)(dur * BL_GATE_FRAC + 0.08 * 4.5 * SR);
        check(rms(bar, relEnd, relEnd + 2000) < rms(bar, 0, 2000) * 0.1,
              "gate frac releases the step",
              num(rms(bar, relEnd, relEnd + 2000)) + " vs " + num(rms(bar, 0, 2000)));
        e.stop();
        check(e.currentStep() == -1, "stop resets step");

        // swing pushes odd steps late by swing * 0.667 * dur
        auto measureStep1 = [&](float swing) {
            BassEngine e2;
            e2.prepare(SR);
            e2.setTables(tables);
            e2.setPatterns(pats.data(), (int)pats.size());
            e2.setChain(chain, 1);
            e2.params()[BL_MASTER_SWING] = swing;
            e2.play();
            std::vector<std::pair<int, int>> stepAt;
            render(e2, (int)(dur * 3), 16, &stepAt);
            for (auto& [st, at] : stepAt) if (st == 1) return at;
            return -1;
        };
        const int plain = measureStep1(0.0f);
        const int swung = measureStep1(1.0f);
        check(plain > 0 && swung > 0, "step 2 fires in both runs");
        const double delta = swung - plain;
        check(std::abs(delta - BL_SWING_MAX * dur) < 64,
              "full swing delays step 2 by 0.667 * dur", num(delta));
    }

    printf("\n== accent: louder + brighter (worklet accent path) ==\n");
    {
        auto renderStep = [&](bool acc) {
            BassEngine e;
            e.prepare(SR);
            e.setTables(tables);
            auto pats = makeEmptyBassPatterns();
            BassSeqStep s; s.on = true; s.note = 0; s.acc = acc;
            setBassStep(pats.data(), 0, 0, s);
            e.setPatterns(pats.data(), (int)pats.size());
            int chain[] = { 0 };
            e.setChain(chain, 1);
            e.play();
            return render(e, 4800);
        };
        auto plain = renderStep(false);
        auto accented = renderStep(true);
        // vel 1.0 vs 0.72 and the acc.amt * 0.7 gain boost
        check(peak(accented) > peak(plain) * 1.2f, "accented step peaks louder",
              num(peak(plain)) + " -> " + num(peak(accented)));
        // accent raises the filter env peak -> more HF energy (crossings proxy)
        const int cp = crossings(plain, 0, 4800), ca = crossings(accented, 0, 4800);
        check(ca >= cp, "accented step at least as bright", num(cp) + " -> " + num(ca));
    }

    printf("\n== slide tie holds the gate through the step ==\n");
    {
        auto renderTwo = [&](bool tie) {
            BassEngine e;
            e.prepare(SR);
            e.setTables(tables);
            auto pats = makeEmptyBassPatterns();
            BassSeqStep s0; s0.on = true; s0.note = 0;
            setBassStep(pats.data(), 0, 0, s0);
            BassSeqStep s1; s1.on = tie; s1.note = 7; s1.slide = tie;
            setBassStep(pats.data(), 0, 1, s1);
            e.setPatterns(pats.data(), (int)pats.size());
            int chain[] = { 0 };
            e.setChain(chain, 1);
            e.params()[BL_MASTER_SWING] = 0;
            e.play();
            return render(e, 6400);
        };
        const double dur = (60.0 / 138.0 / 4.0) * SR;
        auto cut = renderTwo(false);
        auto tied = renderTwo(true);
        // Adjustable one-step duration keeps both runs gated to the boundary;
        // the slide path must remain audible without reverting to a short gate.
        const int a = (int)(dur * 0.9), b = (int)(dur * 0.99);
        check(rms(tied, a, b) > 1e-3,
              "slide target keeps sounding through the source note duration",
              num(rms(cut, a, b)) + " -> " + num(rms(tied, a, b)));
    }

    {
        BassEngine e; e.prepare(SR); e.setTables(tables);
        e.params()[BL_MASTER_SWING] = 0;
        e.setHostTransport(0.24, 120, true);
        float l[128], r[128];
        e.render(l, r, 128);
        e.render(l, r, 128);
        check(e.currentStep() == 1, "host clock continues across render segments");
    }

    printf("\n== host transport lock ==\n");
    {
        BassEngine e;
        e.prepare(SR);
        e.setTables(tables);
        const auto& acid = bassFactoryPatches()[0];
        e.setPatterns(acid.patterns.data(), (int)acid.patterns.size());
        int chain[] = { 0 };
        e.setChain(chain, 1);
        // roll 2 s at 120 bpm from ppq 0 — 8 steps/s
        const int block = 512;
        const double ppqInc = block / SR * 2.0;
        double ppq = 0;
        int stepChanges = 0, last = -1;
        std::vector<float> L(block), R(block);
        for (int i = 0; i < (int)(2.0 * SR / block); i++) {
            e.setBpmOverride(120.0);
            e.setHostTransport(ppq, 120.0, true);
            e.render(L.data(), R.data(), block);
            ppq += ppqInc;
            if (e.currentStep() != last) { last = e.currentStep(); stepChanges++; }
        }
        check(e.isPlaying(), "host transport counts as playing");
        check(stepChanges >= 13 && stepChanges <= 19,
              "steps follow host position (~16 in 2 s @ 120)", num(stepChanges));
        e.setHostTransport(ppq, 120.0, false);      // host stop
        e.render(L.data(), R.data(), block);
        check(!e.isPlaying() && e.currentStep() == -1, "host stop stops the sequencer");
    }

    printf("\n== BassFx (bass-synth.ts graph) ==\n");
    {
        BassFx fx;
        fx.prepare(SR);
        auto p = defaultBassParams();
        fx.setParams(p);
        // impulse burst through the default chain (drive + reverb on)
        const int n = 48000;
        std::vector<float> L((size_t)n, 0.0f), R((size_t)n, 0.0f);
        for (int i = 0; i < 400; i++) { L[(size_t)i] = 0.5f; R[(size_t)i] = 0.5f; }
        fx.process(L.data(), R.data(), n);
        check(finite(L) && finite(R), "fx output finite");
        check(rms(L, 0, 1200) > 1e-3, "burst passes through", num(rms(L, 0, 1200)));
        check(rms(L, 12000, 24000) > 1e-6, "reverb leaves a tail",
              num(rms(L, 12000, 24000)));
        check(peak(L) < 1.5f, "limiter bounds the output", num(peak(L)));

        // master volume 0 mutes (after the smoother settles)
        p[BL_MASTER_VOLUME] = 0;
        fx.setParams(p);
        std::vector<float> L2((size_t)n, 0.25f), R2((size_t)n, 0.25f);
        fx.process(L2.data(), R2.data(), n);
        check(rms(L2, 24000, 48000) < 1e-4, "volume 0 mutes", num(rms(L2, 24000, 48000)));
    }

    printf("\n== BL-1 COMP and side-chain ==\n");
    {
        check(bassParamInfo()[BL_FXCOMP_SC].pid == "fx.comp.sc" && bassParamInfo()[BL_FXCOMP_SCHP].pid == "fx.comp.schp"
              && BL_FXCOMP_SCHP == BL_NUM_PARAMS - 1, "side-chain params are appended to BL-1");
        // Steady tone through OTT -> COMP; everything after it is neutral.
        auto run = [](bool on, int sc, const float* key) {
            BassFx fx; fx.prepare(SR);
            auto p = defaultBassParams();
            p[BL_FXDRIVE_ON] = 0; p[BL_FXREVERB_ON] = 0;
            p[BL_FXCOMP_ON] = on ? 1.0f : 0.0f; p[BL_FXCOMP_THR] = -40; p[BL_FXCOMP_RATIO] = 20;
            p[BL_FXCOMP_SC] = (float)sc;
            fx.setParams(p); fx.snapRamps();
            const int n = 24000;
            std::vector<float> L((size_t)n), R((size_t)n);
            // Measured over the settled second half.
            for (int i = 0; i < n; ++i) L[(size_t)i] = R[(size_t)i] = 0.4f * (float)std::sin(2 * M_PI * 110 * i / SR);
            fx.process(L.data(), R.data(), n, key);
            return std::make_pair(rms(L, 12000, 24000), fx.compTrace().frames());
        };
        std::vector<float> key(24000);
        for (size_t i = 0; i < key.size(); ++i) key[i] = 0.9f * (float)std::sin(2 * M_PI * 70 * (double)i / SR);
        const auto off = run(false, 0, nullptr), keyed = run(true, 2, key.data()), silent = run(true, 2, nullptr);
        check(keyed.first < off.first * 0.3, "BL-1 COMP keyed by TRACK 1 ducks under the key",
              num(keyed.first / off.first));
        check(std::abs(silent.first / off.first - 1) < 0.05, "a silent key leaves BL-1 untouched",
              num(silent.first / off.first));
        check(keyed.second == 24000, "BL-1 COMP trace records every sample");
        // Unkeyed COMP still compresses: its makeup matches level, so the
        // per-sample gain trace (not the output level) shows the reduction.
        BassFx fx; fx.prepare(SR);
        auto p = defaultBassParams();
        p[BL_FXCOMP_ON] = 1; p[BL_FXCOMP_THR] = -40; p[BL_FXCOMP_RATIO] = 20;
        fx.setParams(p); fx.snapRamps();
        std::vector<float> L(24000), R(24000);
        for (size_t i = 0; i < L.size(); ++i) L[i] = R[i] = 0.4f * (float)std::sin(2 * M_PI * 110 * (double)i / SR);
        fx.process(L.data(), R.data(), (int)L.size());
        check(fx.telemetry()[FxTelemetry::reduction] > 10, "BL-1 COMP reduces a loud signal natively",
              num(fx.telemetry()[FxTelemetry::reduction]));
    }


    // A patch that exercises the whole voice, used by the checks below.
    auto voicePatch = [] {
        auto p = defaultBassParams();
        p[BL_OSC_UNISON] = 1;
        p[BL_OSC_SPREAD] = 0;
        p[BL_OSC_LEVEL]  = 0.9f;
        p[BL_SUB_LEVEL]  = 0.5f;
        p[BL_SUB_SHAPE]  = 1;                 // square sub (finding B4)
        p[BL_FLT_TYPE]   = 1;                 // LP24
        p[BL_FLT_CUT]    = 1400;
        p[BL_FLT_RES]    = 0.5f;
        p[BL_FLT_DRIVE]  = 0.3f;
        p[BL_AENV_ATT]   = 0.002f;
        p[BL_AENV_SUS]   = 1.0f;
        p[BL_AENV_DEC]   = 4.0f;
        p[BL_AENV_REL]   = 0.05f;
        p[BL_FENV_ATT]   = 0.002f;
        p[BL_FENV_DEC]   = 4.0f;
        return p;
    };

    printf("\n== mono fast path (finding B8) ==\n");
    {
        // uni = 1 / spread = 0 makes the two channels identical, so the filter
        // runs once and mirrors. The mirror must be bit-exact, and the switch
        // into the fast path (it starts on the SECOND chunk, because the pan
        // ramps carry over from the first) must not step the output.
        auto tables = makeTables();
        BassEngine e; e.prepare(SR); e.setTables(tables);
        auto p = voicePatch();
        e.setParams(p);
        const int n = 8192;
        std::vector<float> L((size_t)n, 0.0f), R((size_t)n, 0.0f);
        e.keyOn(12, 0.9f);
        e.render(L.data(), R.data(), n);
        bool same = true;
        for (int i = 0; i < n; i++) if (L[(size_t)i] != R[(size_t)i]) { same = false; break; }
        check(same, "mono fast path keeps L == R bit-exact");
        check(finite(L) && peak(L) > 0.01f, "mono fast path still makes sound", num(peak(L)));
        // Chunk 2 begins at 128; the transition must be no sharper than the
        // waveform's own slew a few chunks later.
        const double natural = maxDelta(L, 2048, 4096);
        check(maxDelta(L, 120, 140) < natural * 2.0, "no step entering the mono fast path",
              num(maxDelta(L, 120, 140)) + " vs " + num(natural));

        // With spread the two channels must diverge again (fast path off).
        BassEngine st; st.prepare(SR); st.setTables(tables);
        auto ps = voicePatch();
        ps[BL_OSC_UNISON] = 4; ps[BL_OSC_SPREAD] = 1.0f; ps[BL_OSC_DETUNE] = 0.4f;
        st.setParams(ps);
        std::vector<float> SL((size_t)n, 0.0f), SR2((size_t)n, 0.0f);
        st.keyOn(12, 0.9f);
        st.render(SL.data(), SR2.data(), n);
        bool differs = false;
        for (int i = 0; i < n; i++) if (SL[(size_t)i] != SR2[(size_t)i]) { differs = true; break; }
        check(differs, "spread > 0 still renders two independent channels");
    }

    printf("\n== accent gain ramp (finding B2) ==\n");
    {
        // An accented slide flips acc_ on the RUNNING voice. The amp gain used
        // to jump up to +3.5 dB at the next chunk boundary; it now ramps.
        auto tables = makeTables();
        BassEngine e; e.prepare(SR); e.setTables(tables);
        auto p = voicePatch();
        p[BL_ACC_AMT] = 1.0f;
        p[BL_SLIDE_TIME] = 0.06f;
        e.setParams(p);
        const int n = 8192;
        std::vector<float> L((size_t)n, 0.0f), R((size_t)n, 0.0f);
        e.keyOn(0, 0.72f);                       // plain note, key held
        e.render(L.data(), R.data(), 4096);
        const double natural = maxDelta(L, 2048, 4096);
        // A second key while the first is held is legato: it glides the RUNNING
        // voice and flips acc_ on it, without retriggering the amp envelope.
        e.keyOn(3, 1.0f, true);
        e.render(L.data() + 4096, R.data() + 4096, 4096);
        const double step = maxDelta(L, 4090, 4300);
        check(finite(L), "accented slide output finite");
        check(step < natural * 2.0, "accent gain ramps instead of stepping",
              num(step) + " vs " + num(natural));
        check(rms(L, 6000, 8000) > rms(L, 2000, 4000), "accent still gets louder",
              num(rms(L, 2000, 4000)) + " -> " + num(rms(L, 6000, 8000)));
    }

    printf("\n== ADAA drive enable is continuous ==\n");
    {
        auto tables = makeTables();
        auto p = voicePatch();
        p[BL_FLT_DRIVE] = 0.004f;
        BassEngine control; control.prepare(SR); control.setTables(tables);
        BassEngine transition; transition.prepare(SR); transition.setTables(tables);
        control.setParams(p); control.snapParams(); control.keyOn(12, 0.9f);
        transition.setParams(p); transition.snapParams(); transition.keyOn(12, 0.9f);
        const int n = 512;
        std::vector<float> controlL((size_t)n, 0.0f), controlR(n, 0.0f);
        std::vector<float> transitionL((size_t)n, 0.0f), transitionR(n, 0.0f);
        control.render(controlL.data(), controlR.data(), 256);
        transition.render(transitionL.data(), transitionR.data(), 256);
        transition.params()[BL_FLT_DRIVE] = 0.006f;
        // Isolate the ADAA transfer transition from the independent host
        // smoothing-clock regression covered above: compare the same audio
        // state before and after the former enable threshold.
        transition.setParamSmoothing(false);
        control.render(controlL.data() + 256, controlR.data() + 256, 256);
        transition.render(transitionL.data() + 256, transitionR.data() + 256, 256);
        double crossing = 0;
        for (int i = 256; i < 384; ++i)
            crossing = std::max(crossing, (double)std::abs(transitionL[i] - controlL[i]));
        check(finite(controlL) && finite(transitionL) && crossing < 0.02,
              "ADAA enable ramps across the former threshold",
              num(crossing));
    }

    printf("\n== parameter ramp clock stays bounded (finding J1) ==\n");
    {
        BassEngine e;
        e.prepare(SR);
        e.setParam(BL_FLT_CUT, 6000.0f);
        e.advanceParamSmoothingForTesting(INT_MAX);
        const int rampLen = (int)(BL_PARAM_RAMP_MAX_SEC * SR);
        check(e.paramRampPositionForTesting() == rampLen,
              "bass ramp cursor clamps at its duration",
              std::to_string(e.paramRampPositionForTesting()));
        check(e.smoothedParams()[(size_t)BL_FLT_CUT] == 6000.0f,
              "bass ramp reaches its target after a large advance");

        e.setParam(BL_FLT_CUT, 1200.0f);
        e.advanceParamSmoothingForTesting(1);
        check(e.paramRampPositionForTesting() == 1,
              "bass retarget starts a fresh ramp",
              std::to_string(e.paramRampPositionForTesting()));
        const float cut = e.smoothedParams()[(size_t)BL_FLT_CUT];
        check(cut > 1200.0f && cut < 6000.0f,
              "bass retarget advances from the prior value");
    }

    printf("\n== filter-type switch stays bounded (finding B8) ==\n");
    {
        auto tables = makeTables();
        for (int ft : {0, 2, 3}) {
            BassEngine e; e.prepare(SR); e.setTables(tables);
            e.setParams(voicePatch());
            const int n = 12288;
            std::vector<float> L((size_t)n, 0.0f), R((size_t)n, 0.0f);
            e.keyOn(12, 0.9f);
            e.render(L.data(), R.data(), 4096);
            const double natural = maxDelta(L, 2048, 4096);
            e.params()[BL_FLT_TYPE] = (float)ft;      // leave LP24
            e.render(L.data() + 4096, R.data() + 4096, 4096);
            e.params()[BL_FLT_TYPE] = 1;              // and come back to it
            e.render(L.data() + 8192, R.data() + 8192, 4096);
            const double out = maxDelta(L, 4090, 4400);
            const double back = maxDelta(L, 8186, 8500);
            check(finite(L), "type " + std::to_string(ft) + " switch output finite");
            check(out < std::max(0.25, natural * 8.0),
                  "switch away from LP24 (type " + std::to_string(ft) + ") bounded",
                  num(out) + " vs " + num(natural));
            // The second LP24 stage is cleared as it re-engages, so it cannot
            // inject whatever it froze on while a one-pole type was selected.
            check(back < std::max(0.25, natural * 8.0),
                  "switch back to LP24 from type " + std::to_string(ft) + " bounded",
                  num(back) + " vs " + num(natural));
        }
    }

    printf("\n== release click (finding: click detector) ==\n");
    {
        auto tables = makeTables();
        BassEngine e; e.prepare(SR); e.setTables(tables);
        e.setParams(voicePatch());
        const int n = 12288;
        std::vector<float> L((size_t)n, 0.0f), R((size_t)n, 0.0f);
        e.keyOn(12, 0.9f);
        e.render(L.data(), R.data(), 4096);
        const double natural = maxDelta(L, 2048, 4096);
        e.keyOff(12);
        e.render(L.data() + 4096, R.data() + 4096, 8192);
        check(maxDelta(L, 4090, 4400) < natural * 1.5, "no click on release",
              num(maxDelta(L, 4090, 4400)) + " vs " + num(natural));
        // Only the DC blocker's subsonic tail remains: no audio-rate content,
        // and it rings out instead of being cut (cutting it clicked).
        check(maxDelta(L, 10000, 12288) < 1e-5, "release reaches silence",
              num(maxDelta(L, 10000, 12288)));
        std::vector<float> T((size_t)SR), TR((size_t)SR);
        e.render(T.data(), TR.data(), (int)SR);
        check(maxDelta(T, 1, (int)SR) < 1e-5 && std::abs(T.back()) < 1e-5,
              "DC tail decays without a step", num(std::abs(T.back())));
    }

    printf("\n== sample-rate and block-size invariance ==\n");
    {
        auto tables = makeTables();
        auto profileAt = [&](double sr, int block) {
            BassEngine e; e.prepare(sr); e.setTables(tables);
            auto p = voicePatch();
            // Three things are switched off because they would move the
            // MEASUREMENT, not the engine: a saturator folds in the extra
            // bandwidth a higher rate carries; detuned unison voices beat at a
            // fixed rate in Hz; and the filter envelope is still sweeping. The
            // window is a fixed number of SAMPLES, so it covers a different
            // span of seconds at each rate and would catch all three mid-flight.
            p[BL_FLT_DRIVE] = 0;
            p[BL_OSC_DETUNE] = 0;
            p[BL_FLT_ENV] = 0;
            e.setParams(p);
            const int n = (int)(1.2 * sr);
            std::vector<float> L((size_t)n, 0.0f), R((size_t)n, 0.0f);
            e.keyOn(12, 0.9f);
            for (int at = 0; at < n; at += block)
                e.render(L.data() + at, R.data() + at, std::min(block, n - at));
            std::vector<float> tail(L.end() - 32768, L.end());
            return bandProfileDb(tail, 32768, sr);
        };
        const auto ref = profileAt(SR, 128);
        for (double sr : {44100.0, 96000.0}) {
            const auto got = profileAt(sr, 128);
            double worst = 0;
            for (size_t b = 0; b < ref.size(); b++) {
                if (ref[b] < -35.0 || got[b] < -35.0) continue;   // no real signal
                worst = std::max(worst, std::abs(got[b] - ref[b]));
            }
            check(worst < 0.5, "band profile matches 48 kHz @ " + std::to_string((int)sr),
                  num(worst) + " dB");
        }
        for (int block : {480, 512, 4096}) {
            const auto got = profileAt(SR, block);
            double worst = 0;
            for (size_t b = 0; b < ref.size(); b++) {
                if (ref[b] < -35.0 || got[b] < -35.0) continue;
                worst = std::max(worst, std::abs(got[b] - ref[b]));
            }
            check(worst < 0.5, "band profile matches 128-sample blocks @ "
                                 + std::to_string(block), num(worst) + " dB");
        }
    }


    printf("\n== sub square polyBLEP is two-sided (finding B4) ==\n");
    {
        // Osc off, square sub only, filter wide open. Only the polyBLEP shapes
        // the edges, so the non-harmonic floor measures it directly. With the
        // pre-edge (t+1)^2 term missing, only half the correction was applied.
        auto tables = makeTables();
        BassEngine e; e.prepare(SR); e.setTables(tables);
        auto p = defaultBassParams();
        p[BL_OSC_LEVEL] = 0;
        p[BL_SUB_LEVEL] = 1.0f;
        p[BL_SUB_SHAPE] = 1;                 // square
        p[BL_SUB_OCT]   = -1;
        p[BL_FLT_TYPE]  = 0;
        p[BL_FLT_CUT]   = 20000;
        p[BL_FLT_RES]   = 0;
        p[BL_FLT_DRIVE] = 0;
        p[BL_FLT_ENV]   = 0;
        p[BL_AENV_ATT]  = 0.002f;
        p[BL_AENV_SUS]  = 1.0f;
        p[BL_AENV_DEC]  = 8.0f;
        e.setParams(p);
        const int N = 32768, n = N + 8192;
        std::vector<float> L((size_t)n, 0.0f), R((size_t)n, 0.0f);
        e.keyOn(36, 1.0f);                   // root 36 + 36 = C6, sub one octave down
        for (int at = 0; at < n; at += 128) e.render(L.data() + at, R.data() + at, std::min(128, n - at));

        const double f0 = 440.0 * std::pow(2.0, (36 + 36 - 12 - 69) / 12.0);
        std::vector<double> re((size_t)N), im((size_t)N, 0.0);
        static const double a0 = 0.35875, a1 = 0.48829, a2 = 0.14128, a3 = 0.01168;
        for (int i = 0; i < N; i++) {
            const double t = 2 * M_PI * i / (N - 1);
            const double w = a0 - a1 * std::cos(t) + a2 * std::cos(2 * t) - a3 * std::cos(3 * t);
            re[(size_t)i] = L[(size_t)(n - N + i)] * w;
        }
        fft(re.data(), im.data(), N, false);
        const double binHz = SR / N;
        std::vector<char> harm((size_t)(N / 2), 0);
        for (int k = 1; k * f0 < SR * 0.5; k++) {
            const int b = (int)std::round(k * f0 / binHz);
            for (int j = b - 12; j <= b + 12; j++)
                if (j >= 0 && j < N / 2) harm[(size_t)j] = 1;
        }
        double h = 0, al = 0;
        for (int k = (int)(40 / binHz); k < N / 2; k++)
            (harm[(size_t)k] ? h : al) += re[(size_t)k] * re[(size_t)k] + im[(size_t)k] * im[(size_t)k];
        const double db = 10 * std::log10(std::max(al, 1e-30) / std::max(h, 1e-30));
        // Isolated, the same square measures -28.8 dB with the one-sided
        // residual and -39.7 dB with both sides; through the engine's DC
        // blocker and envelope that lands near -44 dB.
        check(db < -40.0, "square sub alias floor low", num(db) + " dB");
    }

    printf("\n== standalone clock keeps the fractional step residue (finding B7) ==\n");
    {
        // 137 BPM: a 16th is 5255.47 samples. Reassigning samplesToNext each
        // fire (instead of accumulating) rounded every step up to 5256, so the
        // sequencer ran ~0.5 samples slow per step - about 33 samples over four
        // bars, and ~35 ms over five minutes against an external clock.
        auto tables = makeTables();
        BassEngine e; e.prepare(SR); e.setTables(tables);
        auto p = defaultBassParams();
        p[BL_SEQ_BPM] = 137.0f;
        p[BL_MASTER_SWING] = 0;
        e.setParams(p);
        // Every step on, so a step change is observable at each boundary.
        std::vector<uint8_t> pats((size_t)BL_PATTERN_BYTES, 0);
        for (int st = 0; st < BL_STEPS; ++st) {
            const size_t o = (size_t)(st * BL_STEP_STRIDE);
            pats[o] = (uint8_t)(1 | (1 << 2));   // on, duration 1
            pats[o + 1] = 0; pats[o + 2] = 1;    // note 0, oct 1
        }
        e.setPatterns(pats.data(), (int)pats.size());
        const int chain[1] = { 0 };
        e.setChain(chain, 1);
        e.play();

        const double dur = (60.0 / 137.0 / 4.0) * SR;
        const int steps = 64;                       // four bars
        const int n = (int)(dur * (steps + 0.5));
        std::vector<std::pair<int, int>> stepAt;
        auto buf = render(e, n, 8, &stepAt);
        check(finite(buf), "sequencer output finite");
        check((int)stepAt.size() >= steps, "all four bars of steps fired",
              num((double)stepAt.size()));
        // stepAt records the END of the block the change was seen in, so the
        // reading is within one block (8 samples) of the true boundary.
        const int lastIdx = std::min((int)stepAt.size(), steps) - 1;
        const double seen = stepAt[(size_t)lastIdx].second;
        const double ideal = dur * lastIdx;   // stepAt[k] is the k-th boundary
        check(std::abs(seen - ideal) < 12.0, "no cumulative step drift over four bars",
              num(seen) + " vs " + num(ideal));
    }

    printf("\n== host automation is not block-rate (finding J1) ==\n");
    {
        // Sweep the cutoff over one second at a 1024-sample host block. Without
        // the smoother the engine sees one cutoff step per block, which
        // amplitude-modulates every harmonic at the block rate; the sidebands
        // show up as a line at 46.875 Hz (48000/1024) and its harmonics in the
        // spectrum of the signal's instantaneous power.
        auto tables = makeTables();
        const int BLK = 1024, N = 32768;
        const double blockRate = SR / BLK;             // 46.875 Hz, exactly bin 32
        auto sweepMetric = [&](bool smoothing) {
            BassEngine e; e.prepare(SR); e.setTables(tables);
            auto p = defaultBassParams();
            p[BL_OSC_UNISON] = 1; p[BL_OSC_SPREAD] = 0; p[BL_OSC_DETUNE] = 0;
            p[BL_SUB_LEVEL] = 0; p[BL_FLT_TYPE] = 1;   // LP24
            p[BL_FLT_RES] = 0.7f; p[BL_FLT_DRIVE] = 0; p[BL_FLT_ENV] = 0;
            p[BL_FLT_TRACK] = 0; p[BL_LFO_DEPTH] = 0;
            p[BL_AENV_ATT] = 0.002f; p[BL_AENV_SUS] = 1.0f; p[BL_AENV_DEC] = 20.0f;
            p[BL_FLT_CUT] = 300.0f;
            e.setParams(p); e.snapParams();
            e.setParamSmoothing(smoothing);
            e.keyOn(0, 1.0f);                          // C2, f0 = 65.4 Hz
            std::vector<float> L((size_t)(N + 4 * BLK)), R(L.size());
            const int blocks = (int)L.size() / BLK;
            for (int b = 0; b < blocks; b++) {
                // log sweep 300 -> 3000 Hz across the whole capture, set once
                // per host block exactly as a DAW writes an automation lane
                const double u = (double)b / (blocks - 1);
                e.params()[BL_FLT_CUT] = (float)(300.0 * std::pow(10.0, u));
                e.render(L.data() + b * BLK, R.data() + b * BLK, BLK);
            }
            // AM detector: instantaneous power, mean removed, Blackman-Harris.
            const int off = (int)L.size() - N;
            std::vector<double> re((size_t)N), im((size_t)N, 0.0);
            double mean = 0;
            for (int i = 0; i < N; i++) mean += (double)L[(size_t)(off + i)] * L[(size_t)(off + i)];
            mean /= N;
            static const double a0 = 0.35875, a1 = 0.48829, a2 = 0.14128, a3 = 0.01168;
            double sumW = 0;
            for (int i = 0; i < N; i++) {
                const double t = 2 * M_PI * i / (N - 1);
                const double w = a0 - a1 * std::cos(t) + a2 * std::cos(2 * t) - a3 * std::cos(3 * t);
                const double x = L[(size_t)(off + i)];
                re[(size_t)i] = (x * x - mean) * w;
                sumW += w;
            }
            fft(re.data(), im.data(), N, false);
            const double binHz = SR / N;
            auto mag = [&](int k) {
                return std::sqrt(re[(size_t)k] * re[(size_t)k] + im[(size_t)k] * im[(size_t)k]);
            };
            // Line level: the strongest bin within +/-1 of each block-rate
            // harmonic. Floor: the median magnitude over 20..400 Hz, so the
            // note's own harmonics cannot set it.
            double line = 0;
            for (int h = 1; h <= 4; h++) {
                const int b = (int)std::lround(h * blockRate / binHz);
                for (int j = b - 1; j <= b + 1; j++) line = std::max(line, mag(j));
            }
            // Report it as a modulation depth: the line's amplitude in the
            // power signal, relative to the mean power. sumW is the window's
            // coherent gain, and a real cosine splits across +/-f.
            return 20 * std::log10(std::max(2 * line / (sumW * mean), 1e-30));
        };
        const double off = sweepMetric(false), on = sweepMetric(true);
        check(on < -85.0, "block-rate modulation is inaudible with the J1 ramp",
              num(on) + " dB");
        check(off - on > 8.0, "fix disabled: the same sweep modulates far harder",
              num(off) + " dB off vs " + num(on) + " dB on");
    }

    printf("\n== discrete switches are crossfaded (finding J2) ==\n");
    {
        // A switch clicks by however much the two configurations differ AT THE
        // SWITCH SAMPLE, so the size of the click depends on the oscillator
        // phase. Sweep the switch instant across an oscillator period and take
        // the worst sample-to-sample step in the eight samples straddling it;
        // a reference run that never switches gives the floor.
        auto tables = makeTables();
        // mode 0 = no switch, 1 = switch with the crossfade off, 2 = with it on
        auto worstStep = [&](int pid, float from, float to, int mode) {
            double worst = 0;
            for (int ph = 0; ph < 24; ph++) {
                const int pre = 12032 + ph * 32;     // ~ one C2 period, in 24 steps
                BassEngine e; e.prepare(SR); e.setTables(tables);
                auto p = defaultBassParams();
                p[BL_OSC_UNISON] = 1; p[BL_OSC_SPREAD] = 0;
                p[BL_SUB_LEVEL] = 0.6f; p[BL_FLT_DRIVE] = 0; p[BL_FLT_ENV] = 0;
                p[BL_FLT_CUT] = 3000.0f; p[BL_FLT_RES] = 0.3f;
                p[BL_AENV_ATT] = 0.002f; p[BL_AENV_SUS] = 1.0f; p[BL_AENV_DEC] = 20.0f;
                p[(size_t)pid] = from;
                e.setParams(p); e.snapParams();
                e.setSwitchCrossfade(mode == 2);
                e.keyOn(0, 1.0f);
                std::vector<float> L((size_t)(pre + 3000)), R(L.size());
                for (int at = 0; at < pre; at += 32) e.render(L.data() + at, R.data() + at, 32);
                if (mode > 0) e.params()[(size_t)pid] = to;
                for (int at = pre; at < (int)L.size(); at += 32)
                    e.render(L.data() + at, R.data() + at, std::min(32, (int)L.size() - at));
                worst = std::max(worst, maxDelta(L, pre - 1, pre + 8));
            }
            return worst;
        };
        struct Case { const char* name; int pid; float from, to; };
        const Case cases[] = {
            { "filter type LP24 -> BP12", BL_FLT_TYPE,  1, 2 },
            { "table 0 -> 3",             BL_OSC_TABLE, 0, 3 },
            { "sub shape sine -> square", BL_SUB_SHAPE, 0, 1 },
        };
        for (const auto& c : cases) {
            const double floorStep = worstStep(c.pid, c.from, c.to, 0);
            const double off = worstStep(c.pid, c.from, c.to, 1);
            const double on  = worstStep(c.pid, c.from, c.to, 2);
            check(on < floorStep * 1.5, std::string("no click: ") + c.name,
                  num(on) + " vs " + num(floorStep) + " unswitched");
            check(off > on * 3.0, std::string("fix disabled: ") + c.name + " clicks",
                  num(off) + " off vs " + num(on) + " on");
        }
    }

    printf("\n== table publication is lock-free and frees off the audio thread (finding J3) ==\n");
    {
        // setTables retires the outgoing set to a message-thread list; render()
        // only ever loads a raw pointer, so no TableSet destructor and no
        // shared_ptr lock can land on the audio thread.
        auto tables = makeTables();
        BassEngine e; e.prepare(SR); e.setTables(tables);
        auto p = defaultBassParams();
        p[BL_AENV_SUS] = 1.0f; p[BL_AENV_DEC] = 20.0f;
        e.setParams(p); e.snapParams();
        e.keyOn(0, 1.0f);
        std::vector<float> L(256), R(256);
        bool ok = true, noAudioFree = true;
        for (int i = 0; i < 40; i++) {
            e.setTables(tables);                   // "message thread" publish
            const size_t before = e.retiredTableSetCount();
            e.render(L.data(), R.data(), 256);     // "audio thread"
            if (e.retiredTableSetCount() != before) noAudioFree = false;
            if (!finite(L) || !finite(R)) ok = false;
        }
        check(ok, "output stays finite across 40 table swaps under render");
        check(noAudioFree, "render() never drops a table-set reference");
        check(e.retiredTableSetCount() > 0, "retired sets accumulate off the audio thread",
              num((double)e.retiredTableSetCount()));
        e.render(L.data(), R.data(), 256);
        e.render(L.data(), R.data(), 256);
        e.collectRetiredTables();
        check(e.retiredTableSetCount() == 0, "the message-thread drain reclaims them all",
              num((double)e.retiredTableSetCount()));
    }

    printf("\n== resonance taper (finding B3) ==\n");
    {
        // LP24's resonance now lives in stage 1 alone with a critically damped
        // stage 2, so the pole Q is the knob's real meaning instead of a
        // product of two coincident peaks. Peak at fc = 1/(k1*k2).
        auto peakDb = [](double res, bool lp24) {
            double k1 = 0, k2 = 0;
            BassEngine::resToK(res, lp24, k1, k2);
            // LP24 runs both stages; every other type runs stage 1 only.
            return 20 * std::log10(lp24 ? 1.0 / (k1 * k2) : 1.0 / k1);
        };
        auto legacyDb = [](double res, bool lp24) {
            const double k = 2 - 1.93 * std::min(res, 0.999);
            return (lp24 ? 40.0 : 20.0) * std::log10(1.0 / k);
        };
        // Magnitude preservation: every patch keeps its voicing.
        double worst = 0;
        for (int i = 0; i <= 90; i++)
            worst = std::max(worst, std::abs(peakDb(i / 100.0, true) - legacyDb(i / 100.0, true)));
        check(worst < 0.35, "LP24 magnitude matches the legacy curve to res 0.9",
              num(worst) + " dB worst case");
        double k1 = 0, k2 = 0;
        BassEngine::resToK(0.62, false, k1, k2);
        check(std::abs(k1 - (2 - 1.93 * 0.62)) < 1e-12,
              "one-pole-pair types (LP12/BP/HP/notch) are untouched");
        // The change is the pole Q, which is what rings.
        BassEngine::resToK(1.0, true, k1, k2);
        check(1.0 / k1 > 400.0,
              "the top of the knob approaches self-oscillation (pole Q)", num(1.0 / k1));
        BassEngine::resToK(0.999, true, k1, k2);
        const double legacyPoleQ = 1.0 / (2 - 1.93 * 0.999);
        check(1.0 / k1 > legacyPoleQ * 20.0, "pole Q at the top is far past the legacy 14",
              num(1.0 / k1) + " vs " + num(legacyPoleQ));
        BassEngine::resToK(0.0, true, k1, k2);
        check(std::abs(k1 - 2.0) < 1e-12 && std::abs(k2 - 2.0) < 1e-12,
              "res 0 is still two critically damped stages, no peak");
        bool mono = true; double prev = -1e9;
        for (int i = 0; i <= 100; i++) {
            const double d = peakDb(i / 100.0, true);
            if (d <= prev) mono = false;
            prev = d;
        }
        check(mono, "the taper is strictly monotonic over the whole knob");
        // Every lowpass factory patch must keep its legacy voicing at cutoff.
        double patchWorst = 0; int checked = 0;
        for (const auto& patch : bassFactoryPatches()) {
            const BassParamArray pv = applyBassPatch(patch);
            const int ft = (int)pv[BL_FLT_TYPE];
            if (ft != 0 && ft != 1) continue;
            const double r = pv[BL_FLT_RES];
            patchWorst = std::max(patchWorst, std::abs(peakDb(r, ft == 1) - legacyDb(r, ft == 1)));
            checked++;
        }
        check(checked > 10, "the lowpass patches were actually measured", num((double)checked));
        check(patchWorst < 0.1, "no lowpass factory patch moves audibly at cutoff",
              num(patchWorst) + " dB worst case");
        check(std::abs(peakDb(0.62, true) - legacyDb(0.62, true)) < 0.03,
              "the default res keeps the legacy +3.80 dB LP24 peak",
              num(peakDb(0.62, true)) + " dB");
    }

    printf("%s\n", g_fail == 0 ? "BASS ENGINE CHECKS PASSED" : "BASS ENGINE CHECKS FAILED");
    printf("\n== BL-1 square sub is band-limited (table read, no polyBLEP alias) ==\n");
    {
        // Square sub alone: osc off, filter open, drive/unison/LFO/glide off.
        // The old naive square + 2-point polyBLEP measured -51 dB (262 Hz) and
        // -44 dB (2 kHz) at 48 kHz; the mip-mapped table sits at the metric
        // floor (about -88 dB).
        const auto tables = makeTables();
        struct Case { int semi; double sr; };
        for (Case c : {Case{36, 48000.0}, Case{72, 48000.0}, Case{72, 44100.0}, Case{72, 96000.0}}) {
            BassEngine e; e.prepare(c.sr); e.setTables(tables);
            auto p = defaultBassParams();
            p[BL_OSC_LEVEL] = 0; p[BL_SUB_LEVEL] = 1; p[BL_SUB_SHAPE] = 1; p[BL_SUB_OCT] = -1;
            p[BL_FLT_TYPE] = 0; p[BL_FLT_CUT] = 20000; p[BL_FLT_RES] = 0; p[BL_FLT_DRIVE] = 0;
            p[BL_FLT_ENV] = 0; p[BL_OSC_UNISON] = 1; p[BL_LFO_DEPTH] = 0;
            p[BL_AENV_ATT] = 0.001f; p[BL_AENV_SUS] = 1;
            e.setParams(p); e.snapParams();
            const int N = 32768, skip = 4096;
            std::vector<float> L((size_t)(N + skip)), R((size_t)(N + skip));
            e.keyOn(c.semi, 1.0f, false);
            for (int at = 0; at < N + skip; at += 64) e.render(L.data() + at, R.data() + at, 64);
            const double f0 = 440.0 * std::pow(2.0, (36 + c.semi - 12 - 69) / 12.0);
            const double db = inharmonicDb(L.data() + skip, N, c.sr, f0);
            check(db < -75.0, "square sub inharmonic < -75 dB @ " + std::to_string((int)std::lround(f0))
                  + " Hz, " + std::to_string((int)c.sr) + " Hz", num(db) + " dB");
        }
    }

    printf("\n== BL-1 drive: 2x oversampled saturator, aliasing and dry/wet alignment ==\n");
    {
        const auto tables = makeTables();
        auto renderDrive = [&](double sr, int semi, int ftype, float cut, float drive, float level, int uni) {
            BassEngine e; e.prepare(sr); e.setTables(tables);
            auto p = defaultBassParams();
            p[BL_OSC_TABLE] = 0; p[BL_OSC_POS] = 0.8f; p[BL_OSC_LEVEL] = level; p[BL_SUB_LEVEL] = 0;
            p[BL_OSC_UNISON] = (float)uni; p[BL_OSC_SPREAD] = 0; p[BL_OSC_DETUNE] = 0;
            p[BL_FLT_TYPE] = (float)ftype; p[BL_FLT_CUT] = cut; p[BL_FLT_RES] = 0.3f;
            p[BL_FLT_DRIVE] = drive; p[BL_FLT_ENV] = 0; p[BL_FLT_TRACK] = 0; p[BL_LFO_DEPTH] = 0;
            p[BL_AENV_ATT] = 0.001f; p[BL_AENV_SUS] = 1;
            e.setParams(p); e.snapParams();
            const int N = 32768, skip = 4096;
            std::vector<float> L((size_t)(N + skip)), R((size_t)(N + skip));
            e.keyOn(semi, 1.0f, false);
            for (int at = 0; at < N + skip; at += 64) e.render(L.data() + at, R.data() + at, 64);
            return std::vector<float>(L.begin() + skip, L.end());
        };
        // Full drive at 523 Hz: the folded products stay far below the old
        // first-order ADAA at the base rate (about -58 dB).
        struct Case { double sr; int ftype; float cut; int uni; double limit; const char* name; };
        for (Case c : {Case{48000.0, 0, 20000.0f, 1, -80.0, "LP12 open"}, Case{48000.0, 3, 300.0f, 1, -80.0, "HP12"},
                       Case{44100.0, 0, 20000.0f, 1, -76.0, "LP12 open"}, Case{44100.0, 3, 300.0f, 1, -76.0, "HP12"},
                       Case{48000.0, 0, 20000.0f, 5, -68.0, "LP12 open, 5 coherent unison voices"}}) {
            auto y = renderDrive(c.sr, 36, c.ftype, c.cut, 1.0f, 1.0f, c.uni);
            const double f0 = 440.0 * std::pow(2.0, (36 + 36 - 69) / 12.0);
            const double db = driveos_check::inharmonicDb(y.data(), (int)y.size(), c.sr, f0);
            check(db < c.limit, std::string("drive 1 alias < ") + std::to_string((int)c.limit) + " dB, " + c.name
                  + " @ " + std::to_string((int)c.sr) + " Hz", num(db) + " dB");
        }
        // Dry/wet alignment: at a level where tanh is linear, a half-mixed
        // drive (0.05 = mix 0.5) is a pure gain on the drive-0 signal. A dry
        // path that missed the oversampler delay would notch every 4 kHz.
        for (double sr : {48000.0, 44100.0}) {
            auto off = renderDrive(sr, 12, 0, 20000.0f, 0.0f, 0.02f, 1);
            auto on = renderDrive(sr, 12, 0, 20000.0f, 0.05f, 0.02f, 1);
            const double f0 = 440.0 * std::pow(2.0, (36 + 12 - 69) / 12.0);
            const double rip = driveos_check::gainRippleDb(off.data(), on.data(), (int)off.size(), sr, f0);
            check(rip < 0.1, "drive mix 0.5 adds no comb filtering @ " + std::to_string((int)sr) + " Hz",
                  num(rip) + " dB residual");
        }
    }

    return g_fail == 0 ? 0 : 1;
}
