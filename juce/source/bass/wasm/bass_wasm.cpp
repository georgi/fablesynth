// BL-1 WebAssembly bridge.
// A plain C API around one BassEngine + its BassFx, driven by
// src/bass/engine/worklet-bass-wasm.js. JUCE-free. It adds no DSP: every
// call forwards to the same entry points BassAudioProcessor / SeqAudioProcessor use.
//
// Memory contract: the module is linked with a fixed heap (no growth), so the
// worklet's typed-array views never detach. Every buffer the worklet writes
// into is a static array exported by pointer. Only the message-time calls
// (create, tables, setHostMode(true)) allocate; bl_render and keyOn/keyOff never do.
#include "../dsp/BassEngine.h"
#include "../dsp/BassFx.h"
#include "../dsp/BassParams.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

#define BL_EXPORT extern "C" __attribute__((used, visibility("default")))

using namespace fable;

namespace {

constexpr int kBlock = 128;          // AudioWorklet render quantum
constexpr int kMaxTables = 16;
constexpr int kMaxChain = 64;
constexpr int kTelemetryValues = FxTelemetry::count;
constexpr int kMaxClipBytes = SQ_MAX_BARS * 256;
constexpr int kMaxHostEvents = 64;
constexpr int kMaxStepEvents = 16;
constexpr int kMaxCompTrace = 4800;  // 100 ms @ 48 kHz

BassEngine* engine = nullptr;
BassFx* fx = nullptr;
bool fxDirty = true, fxSnap = true;
bool hostMode = false;

float outL[kBlock], outR[kBlock];
float keyIn[kBlock];
uint8_t patterns[BL_PATTERN_BYTES];
int chain[kMaxChain];
int arpNotes[kMaxArpCycle];
uint8_t arpFlags[48];                 // hits[16], accents[16], slides[16]
int8_t scaleTable[64 * 12];
uint8_t clipData[kMaxClipBytes];
float autoTableBuf[AUTO_TABLE_SIZE];
AutoBank autoBank{};
HostEvent hostEvents[kMaxHostEvents];
int hostEventCount = 0;
BassStepEvent stepEvents[kMaxStepEvents];
int stepEventCount = 0;
float telemetry[kTelemetryValues];
uint32_t telemetrySerial = 0;
float compTraceBuf[kMaxCompTrace];
uint64_t compTraceCursor = 0;

std::vector<std::shared_ptr<GeneratedTable>> staging;

ArpPattern buildArp(int enabled, double rate, double gate, int length) noexcept {
    ArpPattern a;
    a.enabled = enabled != 0;
    if (a.enabled) {
        a.rate = rate; a.gate = gate;
        a.length = std::clamp(length, 16, kMaxArpCycle);
        std::copy(arpNotes, arpNotes + a.length, a.notes.begin());
        for (int i = 0; i < 16; ++i) {
            a.hits[(size_t)i] = arpFlags[i] != 0;
            a.accents[(size_t)i] = arpFlags[16 + i] != 0;
            a.slides[(size_t)i] = arpFlags[32 + i] != 0;
        }
    }
    return a;
}

ScaleMap buildScale(int length) noexcept {
    ScaleMap m;
    m.length = std::clamp(length, 0, 64);
    for (int t = 0; t < m.length; ++t)
        for (int k = 0; k < 12; ++k) m.table[(size_t)t][(size_t)k] = scaleTable[t * 12 + k];
    return m;
}

SequenceRhythm buildRhythm(int enabled, int fit, int steps, int rotation, int cycleBeats) noexcept {
    SequenceRhythm r;
    r.enabled = enabled != 0; r.fit = fit != 0;
    r.steps = steps; r.rotation = rotation; r.cycleBeats = cycleBeats;
    return r;
}

void syncFx() noexcept {
    if (!engine || !fx || !fxDirty) return;
    fx->setParams(engine->params());
    if (fxSnap) { fx->snapRamps(); fxSnap = false; }
    fxDirty = false;
}

} // namespace

// ---- lifecycle ----
BL_EXPORT void bl_create() {
    if (!engine) { engine = new BassEngine(); fx = new BassFx(); }
}
BL_EXPORT void bl_prepare(double sampleRate) {
    engine->prepare(sampleRate);
    fx->prepare(sampleRate);
    engine->params() = defaultBassParams();
    engine->snapParams();
    fx->setParams(engine->params());
    fx->snapRamps();
    fxDirty = false; fxSnap = false;
    hostMode = false;
    telemetrySerial = 0;
    compTraceCursor = fx->compTrace().frames();
}
BL_EXPORT int bl_latency() noexcept { return fx ? fx->latencySamples() : 0; }

// ---- parameters (ids from BassParams, the single source) ----
BL_EXPORT int bl_param_count() noexcept { return BL_NUM_PARAMS; }
BL_EXPORT const char* bl_param_name(int id) {
    const auto& info = bassParamInfo();
    return id >= 0 && id < (int)info.size() ? info[(size_t)id].pid.c_str() : "";
}
BL_EXPORT void bl_set_param(int id, float v) noexcept {
    if (!engine || id < 0 || id >= BL_NUM_PARAMS) return;
    engine->setParam(id, v);
    fxDirty = true;
}
BL_EXPORT float bl_get_param(int id) noexcept {
    if (!engine || id < 0 || id >= BL_NUM_PARAMS) return 0.0f;
    return engine->params()[(size_t)id];
}
BL_EXPORT int bl_is_auto_held(int id) noexcept {
    if (!engine || id < 0 || id >= BL_NUM_PARAMS) return 0;
    return std::isnan(engine->automationValue(id)) ? 0 : 1;
}
// Patch load / 'init': jump the smoothed copies and the FX ramps to the targets.
BL_EXPORT void bl_snap_params() noexcept {
    if (!engine) return;
    engine->snapParams();
    fxDirty = true;
    fxSnap = true;
}

// ---- wavetables: alloc writes into wasm memory, commit publishes the set ----
BL_EXPORT float* bl_table_alloc(int index, int frames, int mips, int size) {
    if (index < 0 || index >= kMaxTables || frames <= 0 || mips <= 0 || size <= 0) return nullptr;
    if ((int)staging.size() <= index) staging.resize((size_t)index + 1);
    auto t = std::make_shared<GeneratedTable>();
    t->frames = frames; t->mips = mips; t->size = size;
    t->data.assign((size_t)frames * mips * size, 0.0f);
    staging[(size_t)index] = t;
    return t->data.data();
}
BL_EXPORT void bl_tables_commit(int count) {
    std::vector<TablePtr> set;
    for (int i = 0; i < count && i < (int)staging.size(); ++i)
        if (staging[(size_t)i]) set.push_back(staging[(size_t)i]);
    staging.clear();
    engine->setTables(std::move(set));
    // Worklet messages and process() share one thread, so nothing is rendering.
    engine->collectRetiredTables();
}

// ---- sequencer ----
BL_EXPORT uint8_t* bl_patterns_ptr() noexcept { return patterns; }
BL_EXPORT void bl_set_patterns() noexcept { if (engine) engine->setPatterns(patterns, BL_PATTERN_BYTES); }
BL_EXPORT int* bl_chain_ptr() noexcept { return chain; }
BL_EXPORT void bl_set_chain(int n) noexcept { if (engine) engine->setChain(chain, std::clamp(n, 0, kMaxChain)); }
BL_EXPORT void bl_play() noexcept { if (engine) engine->play(); }
BL_EXPORT void bl_stop() noexcept { if (engine) engine->stop(); }
BL_EXPORT int bl_current_step() noexcept { return engine ? engine->currentStep() : -1; }
BL_EXPORT int bl_current_pattern() noexcept { return engine ? engine->currentPattern() : 0; }
BL_EXPORT int bl_is_playing() noexcept { return (engine && engine->isPlaying()) ? 1 : 0; }
BL_EXPORT int bl_step_events_take() noexcept {
    if (!engine) return 0;
    stepEventCount = engine->takeStepEvents(stepEvents, kMaxStepEvents);
    return stepEventCount;
}
BL_EXPORT int bl_step_event_step(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].step : 0; }
BL_EXPORT int bl_step_event_pat(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].pat : 0; }
BL_EXPORT int bl_step_event_semi(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].semi : -100; }
BL_EXPORT int bl_step_event_flags(int i) noexcept {
    if (i < 0 || i >= stepEventCount) return 0;
    return (stepEvents[i].acc ? 1 : 0) | (stepEvents[i].slide ? 2 : 0);
}

// ---- voice ----
BL_EXPORT void bl_key_on(int semi, float vel) noexcept { if (engine) engine->keyOn(semi, vel, false); }
BL_EXPORT void bl_key_off(int semi) noexcept { if (engine) engine->keyOff(semi); }
BL_EXPORT void bl_panic(int preserveTransport) noexcept {
    if (engine) {
        engine->panic();
        if (!preserveTransport) engine->clearHostedTransport();
    }
    if (fx) {
        fx->reset();
        compTraceCursor = fx->compTrace().frames();
    }
}

// ---- arp / scale / rhythm ----
BL_EXPORT int* bl_arp_notes_ptr() noexcept { return arpNotes; }
BL_EXPORT uint8_t* bl_arp_flags_ptr() noexcept { return arpFlags; }
BL_EXPORT int bl_arp_max() noexcept { return kMaxArpCycle; }
BL_EXPORT void bl_set_arp(int enabled, double rate, double gate, int length) noexcept {
    if (!engine) return;
    engine->setArp(buildArp(enabled, rate, gate, length));
}
BL_EXPORT int8_t* bl_scale_ptr() noexcept { return scaleTable; }
BL_EXPORT void bl_set_scale(int length) noexcept {
    if (!engine) return;
    engine->setSeqScale(buildScale(length));
}
BL_EXPORT void bl_set_rhythm(int enabled, int fit, int steps, int rotation, int cycleBeats) noexcept {
    if (!engine) return;
    engine->setSequenceRhythm(buildRhythm(enabled, fit, steps, rotation, cycleBeats));
}

// ---- hosted SQ-4 clip transport + automation ----
BL_EXPORT void bl_set_host_mode(int on) {
    if (!engine) return;
    hostMode = on != 0;
    engine->setHostClipMode(hostMode, kBlock);
}
BL_EXPORT void bl_host_tempo(double bpm, double swing, double anchor) noexcept {
    if (!engine) return;
    engine->hostTempo(bpm, swing, anchor);
}
BL_EXPORT uint8_t* bl_clip_data_ptr() noexcept { return clipData; }
BL_EXPORT int bl_clip_data_cap() noexcept { return kMaxClipBytes; }
BL_EXPORT void bl_host_clip(int bytes, int bars, double atFrame,
                            int arpEnabled, double arpRate, double arpGate, int arpLen,
                            int rEnabled, int rFit, int rSteps, int rRot, int rCycle,
                            int scaleLen) {
    if (!engine) return;
    const int n = std::clamp(bytes, 0, kMaxClipBytes);
    engine->hostClip(clipData, n, std::max(1, bars), atFrame, 0,
        buildArp(arpEnabled, arpRate, arpGate, arpLen), nullptr,
        buildRhythm(rEnabled, rFit, rSteps, rRot, rCycle),
        buildScale(scaleLen));
}
BL_EXPORT void bl_host_clip_stop(double atFrame) {
    if (!engine) return;
    engine->hostClipStop(atFrame);
}
BL_EXPORT void bl_host_clip_update(int bytes, int bars,
                                   int arpEnabled, double arpRate, double arpGate, int arpLen,
                                   int rEnabled, int rFit, int rSteps, int rRot, int rCycle,
                                   int scaleLen) {
    if (!engine) return;
    const int n = std::clamp(bytes, 0, kMaxClipBytes);
    engine->hostClipUpdate(clipData, n, std::max(1, bars),
        buildArp(arpEnabled, arpRate, arpGate, arpLen), nullptr,
        buildRhythm(rEnabled, rFit, rSteps, rRot, rCycle),
        buildScale(scaleLen), /*keepAutomation=*/true);
}

BL_EXPORT void bl_auto_clear() noexcept { autoBank.count = 0; }
BL_EXPORT float* bl_auto_table_ptr() noexcept { return autoTableBuf; }
BL_EXPORT int bl_auto_table_cap() noexcept { return AUTO_TABLE_SIZE; }
BL_EXPORT void bl_auto_add_lane(int paramId, int len, int fit, int rot, int isFx) noexcept {
    if (autoBank.count >= AUTO_MAX_LANES) return;
    if (paramId < 0 || paramId >= BL_NUM_PARAMS) return;
    const int count = len * AUTO_RES;
    if (len < 1 || count > AUTO_TABLE_SIZE) return;
    auto& lane = autoBank.lanes[(size_t)autoBank.count++];
    lane.paramIndex = paramId;
    lane.len = len;
    lane.fit = std::max(0, fit);
    lane.rot = rot;
    lane.isFx = isFx != 0;
    std::copy(autoTableBuf, autoTableBuf + count, lane.table.begin());
}
BL_EXPORT void bl_auto_commit() noexcept {
    if (!engine) return;
    engine->hostAutomation(autoBank.count > 0 ? &autoBank : nullptr);
}

BL_EXPORT int bl_host_events_take() noexcept {
    if (!engine) return 0;
    hostEventCount = engine->takeHostEvents(hostEvents, kMaxHostEvents);
    return hostEventCount;
}
BL_EXPORT int bl_host_event_type(int i) noexcept {
    if (i < 0 || i >= hostEventCount) return -1;
    switch (hostEvents[i].t) {
        case HostEvent::T::Start: return 0;
        case HostEvent::T::Stop:  return 1;
        case HostEvent::T::Pos:   return 2;
    }
    return -1;
}
BL_EXPORT double bl_host_event_frame(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].frame : 0.0; }
BL_EXPORT int bl_host_event_step(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].step : 0; }
BL_EXPORT int bl_host_event_bar(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].bar : 0; }

// ---- render: one quantum into the static L/R buffers ----
BL_EXPORT float* bl_out_l() noexcept { return outL; }
BL_EXPORT float* bl_out_r() noexcept { return outR; }
BL_EXPORT float* bl_key_in() noexcept { return keyIn; }
BL_EXPORT int bl_key_channel() noexcept {
    syncFx();
    return fx ? fx->keyChannel() : -1;
}
BL_EXPORT void bl_render(int n, double frame, int hasKey) noexcept {
    if (!engine || !fx) return;
    n = std::clamp(n, 0, kBlock);
    if (n <= 0) return;
    if (hostMode) engine->hostSetFrame(frame);
    engine->render(outL, outR, n);
    if (engine->takeAutomationFxDirty()) fxDirty = true;
    syncFx();
    fx->process(outL, outR, n, hasKey ? keyIn : nullptr);
}
BL_EXPORT void bl_fx_process(int n) noexcept {
    if (!engine || !fx) return;
    n = std::clamp(n, 0, kBlock);
    if (n <= 0) return;
    syncFx();
    fx->process(outL, outR, n, nullptr);
}

// ---- viz + telemetry (read after bl_render) ----
// [pos, env, fenv, cut, gate, semi]
BL_EXPORT float bl_viz(int field) noexcept {
    if (!engine) return 0.0f;
    switch (field) {
        case 0: return engine->vizPos;
        case 1: return engine->vizEnv;
        case 2: return engine->vizFenv;
        case 3: return engine->vizCut;
        case 4: return engine->vizGate ? 1.0f : 0.0f;
        default: return (float)engine->vizSemi;
    }
}
BL_EXPORT float* bl_telemetry_ptr() noexcept { return telemetry; }
BL_EXPORT int bl_telemetry_count() noexcept { return kTelemetryValues; }
// Copies a fresh snapshot and returns 1 when the meter published since the last call.
BL_EXPORT int bl_telemetry_take() noexcept {
    if (!fx) return 0;
    const FxTelemetry t = fx->telemetry();
    if ((uint32_t)t.serial == telemetrySerial) return 0;
    telemetrySerial = (uint32_t)t.serial;
    std::copy(t.values.begin(), t.values.end(), telemetry);
    return 1;
}
BL_EXPORT float* bl_comp_trace_ptr() noexcept { return compTraceBuf; }
BL_EXPORT int bl_comp_trace_take() noexcept {
    if (!fx) return 0;
    return fx->compTrace().pull(compTraceCursor, compTraceBuf, nullptr, kMaxCompTrace);
}
BL_EXPORT void bl_comp_trace_reset() noexcept {
    if (fx) compTraceCursor = fx->compTrace().frames();
}
BL_EXPORT int bl_gate() noexcept { return (engine && engine->gateForTesting()) ? 1 : 0; }
BL_EXPORT double bl_semi_target() noexcept { return engine ? engine->semiTargetForTesting() : 0.0; }
BL_EXPORT double bl_fenv_t() noexcept { return engine ? engine->fenvTForTesting() : 0.0; }
BL_EXPORT double bl_poly_k() noexcept { return engine ? (double)engine->polyKForTesting() : 0.0; }
BL_EXPORT double bl_samples_to_gate_off() noexcept { return engine ? engine->samplesToGateOffForTesting() : 0.0; }
BL_EXPORT int bl_clip_active() noexcept { return (engine && engine->clipHostForTesting().isPlaying()) ? 1 : 0; }
BL_EXPORT int bl_clip_arp_enabled() noexcept {
    return (engine && engine->clipHostForTesting().isPlaying() && engine->clipHostForTesting().arp().enabled) ? 1 : 0;
}
BL_EXPORT int bl_clip_arp_note0() noexcept {
    return (engine && engine->clipHostForTesting().isPlaying() && engine->clipHostForTesting().arp().enabled)
        ? engine->clipHostForTesting().arp().notes[0] : -1;
}
