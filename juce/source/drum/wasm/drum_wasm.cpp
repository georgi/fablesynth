// DR-1 WebAssembly bridge.
// Plain C API around one DrumEngine (with pad/group FX + bus outputs enabled),
// driven by src/drum/engine/worklet-drum-wasm.js. JUCE-free.
//
// Defines fable::drumOneShots() backed by samples uploaded from the web app,
// avoiding embedding the 9.4 MB OneShotSamples.gen.cpp in the .wasm bundle.
#include "../dsp/DrumEngine.h"
#include "../dsp/DrumParams.h"
#include "../dsp/OneShotSamples.gen.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#define DR_EXPORT extern "C" __attribute__((used, visibility("default")))

namespace fable {
namespace {
std::vector<std::vector<int16_t>> gSampleData;
std::vector<DrumOneShot> gOneShots;
} // namespace

const std::vector<DrumOneShot>& drumOneShots() {
    return gOneShots;
}
} // namespace fable

using namespace fable;

namespace {

constexpr int kBlock = 128;
constexpr int kMaxTables = 64;
constexpr int kMaxChain = 64;
constexpr int kTelemetryValues = FxTelemetry::count;
constexpr int kMaxClipBytes = SQ_MAX_BARS * 256;
constexpr int kMaxHostEvents = 64;
constexpr int kMaxStepEvents = 16;
constexpr int kMaxCompTrace = 4800;
constexpr int kCaptureBlock = 4096;

DrumEngine* engine = nullptr;
bool hostMode = false;

float busOut[DR_NBUSES * 2][kBlock];
float kickKeyOut[kBlock];
float extKey[KEY_CHANNELS][kBlock];
uint8_t patterns[DR_NPATTERNS * DR_NPADS * DR_STEPS];
int chain[kMaxChain];
uint8_t clipData[kMaxClipBytes];
DrumRhythm rhythmStaging{};
int32_t stepDelaysBuf[256];
float autoTableBuf[AUTO_TABLE_SIZE];
AutoBank autoBank{};
HostEvent hostEvents[kMaxHostEvents];
int hostEventCount = 0;
DrumStepEvent stepEvents[kMaxStepEvents];
int stepEventCount = 0;
DrumPolyEvent polyEvents[64];
int polyEventCount = 0;
DrumTriggerEvent triggerEvents[64];
int triggerEventCount = 0;
float telemetry[kTelemetryValues];
uint32_t telemetrySerial = 0;
uint32_t reverbSerial = 0;
float compTraceBuf[kMaxCompTrace];
uint64_t compTraceCursor = 0;
float capBuf[kCaptureBlock];
uint64_t capCursors[DR_NPADS] = {};

std::vector<std::shared_ptr<GeneratedTable>> tableStaging;
std::vector<std::vector<int16_t>> sampleDataStaging;
std::vector<int> sampleRateStaging;

} // namespace

// ---- lifecycle ----
DR_EXPORT void dr_create() {
    if (!engine) engine = new DrumEngine();
}
DR_EXPORT void dr_prepare(double sampleRate) {
    engine->enablePadFx(true);
    engine->prepare(sampleRate);
    engine->setParams(defaultDrumParams());
    hostMode = false;
    telemetrySerial = 0;
    reverbSerial = 0;
    compTraceCursor = engine->compTrace(0, 0).frames();
    for (int i = 0; i < DR_NPADS; ++i) capCursors[i] = engine->padCapture(i).frames();
}
DR_EXPORT int dr_latency() noexcept { return engine ? engine->latencySamples() : 0; }
DR_EXPORT void dr_set_seed(uint32_t seed) noexcept { if (engine) engine->setSeed(seed); }

// ---- parameters ----
DR_EXPORT int dr_param_count() noexcept { return DR_NUM_PARAMS; }
DR_EXPORT const char* dr_param_name(int id) {
    const auto& info = drumParamInfo();
    return id >= 0 && id < (int)info.size() ? info[(size_t)id].pid.c_str() : "";
}
DR_EXPORT void dr_set_param(int id, float v) noexcept {
    if (!engine || id < 0 || id >= DR_NUM_PARAMS) return;
    engine->setParam(id, v);
}
DR_EXPORT void dr_snap_params() noexcept {
    if (engine) engine->snapFxRamps();
}
DR_EXPORT float dr_get_param(int id) noexcept {
    if (!engine || id < 0 || id >= DR_NUM_PARAMS) return 0.0f;
    return engine->params()[(size_t)id];
}
DR_EXPORT int dr_is_auto_held(int id) noexcept {
    if (!engine || id < 0 || id >= DR_NUM_PARAMS) return 0;
    return std::isnan(engine->automationValue(id)) ? 0 : 1;
}

// ---- wavetables ----
DR_EXPORT float* dr_table_alloc(int index, int frames, int mips, int size) {
    if (index < 0 || index >= kMaxTables || frames <= 0 || mips <= 0 || size <= 0) return nullptr;
    if ((int)tableStaging.size() <= index) tableStaging.resize((size_t)index + 1);
    auto t = std::make_shared<GeneratedTable>();
    t->frames = frames; t->mips = mips; t->size = size;
    t->data.assign((size_t)frames * mips * size, 0.0f);
    tableStaging[(size_t)index] = t;
    return t->data.data();
}
DR_EXPORT void dr_tables_commit(int count) {
    std::vector<TablePtr> set;
    for (int i = 0; i < count && i < (int)tableStaging.size(); ++i)
        if (tableStaging[(size_t)i]) set.push_back(tableStaging[(size_t)i]);
    tableStaging.clear();
    engine->setTables(std::move(set));
    engine->drainRetiredTables();
}

// ---- one-shot samples ----
DR_EXPORT void dr_samples_begin(int count) {
    const int n = std::clamp(count, 0, 128);
    sampleDataStaging.clear();
    sampleDataStaging.resize((size_t)n);
    sampleRateStaging.assign((size_t)n, 44100);
}
DR_EXPORT int16_t* dr_sample_alloc(int index, int sampleRate, int length) {
    if (index < 0 || index >= (int)sampleDataStaging.size() || length <= 0) return nullptr;
    sampleRateStaging[(size_t)index] = sampleRate > 0 ? sampleRate : 44100;
    sampleDataStaging[(size_t)index].assign((size_t)length, 0);
    return sampleDataStaging[(size_t)index].data();
}
DR_EXPORT void dr_samples_commit() {
    gSampleData = std::move(sampleDataStaging);
    gOneShots.clear();
    gOneShots.reserve(gSampleData.size());
    for (size_t i = 0; i < gSampleData.size(); ++i) {
        gOneShots.push_back({ "", sampleRateStaging[i], gSampleData[i].data(), (int)gSampleData[i].size() });
    }
    sampleDataStaging.clear();
    sampleRateStaging.clear();
}

// ---- rhythm staging (standalone & hosted) ----
DR_EXPORT void dr_rhythm_clear() noexcept { rhythmStaging = DrumRhythm{}; }
DR_EXPORT int32_t* dr_rhythm_step_delays_ptr() noexcept { return stepDelaysBuf; }
DR_EXPORT void dr_rhythm_set_lane(int lane, int enabled, int micro, int delayMs,
                                  int sourceBar, int steps, int rotation, int fit, int cycleBeats,
                                  int stepDelayCount) noexcept {
    if (lane < 0 || lane >= DR_RHYTHM_LANES) return;
    auto& l = rhythmStaging.lanes[(size_t)lane];
    l.enabled = enabled != 0;
    l.micro = micro != 0;
    l.delayMs = delayMs;
    l.sourceBar = sourceBar;
    l.steps = steps;
    l.rotation = rotation;
    l.mode = fit ? DrumRhythmMode::fit : DrumRhythmMode::grid;
    l.cycleBeats = cycleBeats;
    l.stepDelayMs.fill(0);
    const int n = std::clamp(stepDelayCount, 0, 256);
    for (int i = 0; i < n; ++i) l.stepDelayMs[(size_t)i] = stepDelaysBuf[i];
}
DR_EXPORT void dr_set_rhythm(int hasRhythm) noexcept {
    if (engine) engine->setDrumRhythm(hasRhythm ? &rhythmStaging : nullptr);
}

// ---- sequencer & pads ----
DR_EXPORT uint8_t* dr_patterns_ptr() noexcept { return patterns; }
DR_EXPORT void dr_set_patterns() noexcept { if (engine) engine->setPatterns(patterns, (int)sizeof(patterns)); }
DR_EXPORT int* dr_chain_ptr() noexcept { return chain; }
DR_EXPORT void dr_set_chain(int n) noexcept { if (engine) engine->setChain(chain, std::clamp(n, 0, kMaxChain)); }
DR_EXPORT void dr_play() noexcept { if (engine) engine->play(); }
DR_EXPORT void dr_stop() noexcept { if (engine) engine->stop(); }
DR_EXPORT void dr_trigger(int pad, float vel) noexcept { if (engine) engine->trigger(pad, vel); }
DR_EXPORT void dr_select_pad(int pad) noexcept { if (engine) engine->selectPad(pad); }
DR_EXPORT void dr_panic(int preserveTransport) noexcept {
    if (!engine) return;
    engine->panic();
    if (!preserveTransport) engine->clearHostedTransport();
}
DR_EXPORT int dr_step_events_take() noexcept {
    if (!engine) return 0;
    stepEventCount = engine->takeStepEvents(stepEvents, kMaxStepEvents);
    return stepEventCount;
}
DR_EXPORT int dr_step_event_step(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].step : 0; }
DR_EXPORT int dr_step_event_pat(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].pat : 0; }
DR_EXPORT uint32_t dr_step_event_hits(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].hits : 0; }
DR_EXPORT double dr_step_event_frame(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].frame : 0.0; }
DR_EXPORT int dr_poly_events_take() noexcept {
    if (!engine) return 0;
    polyEventCount = engine->takePolyEvents(polyEvents, 64);
    return polyEventCount;
}
DR_EXPORT int dr_poly_event_pad(int i) noexcept { return (i >= 0 && i < polyEventCount) ? polyEvents[i].pad : 0; }
DR_EXPORT double dr_poly_event_ordinal(int i) noexcept { return (i >= 0 && i < polyEventCount) ? (double)polyEvents[i].ordinal : 0.0; }
DR_EXPORT int dr_poly_event_hit(int i) noexcept { return (i >= 0 && i < polyEventCount) ? (polyEvents[i].hit ? 1 : 0) : 0; }
DR_EXPORT double dr_poly_event_frame(int i) noexcept { return (i >= 0 && i < polyEventCount) ? polyEvents[i].frame : 0.0; }
DR_EXPORT int dr_triggers_take() noexcept {
    if (!engine) return 0;
    triggerEventCount = engine->takeTriggerEvents(triggerEvents, 64);
    return triggerEventCount;
}
DR_EXPORT int dr_trigger_pad(int i) noexcept { return (i >= 0 && i < triggerEventCount) ? triggerEvents[i].pad : 0; }
DR_EXPORT float dr_trigger_vel(int i) noexcept { return (i >= 0 && i < triggerEventCount) ? triggerEvents[i].vel : 0.0f; }
DR_EXPORT int dr_active_fx_chains() noexcept { return engine ? engine->activeFxChains() : 0; }
DR_EXPORT int dr_pad_fx_is_idle(int pad) noexcept { return (!engine || engine->padFxIsIdle(pad)) ? 1 : 0; }
DR_EXPORT uint32_t dr_consume_hits() noexcept { return engine ? engine->consumeHits() : 0; }

// ---- automation (hosted clip & standalone seqauto) ----
DR_EXPORT void dr_auto_clear() noexcept { autoBank.count = 0; }
DR_EXPORT float* dr_auto_table_ptr() noexcept { return autoTableBuf; }
DR_EXPORT int dr_auto_table_cap() noexcept { return AUTO_TABLE_SIZE; }
DR_EXPORT void dr_auto_add_lane(int paramId, int len, int fit, int rot, int isFx) noexcept {
    if (autoBank.count >= AUTO_MAX_LANES) return;
    if (paramId < 0 || paramId >= DR_NUM_PARAMS) return;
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
DR_EXPORT void dr_auto_commit() noexcept {
    if (engine) engine->hostAutomation(autoBank.count > 0 ? &autoBank : nullptr);
}
DR_EXPORT void dr_seq_auto_commit() noexcept {
    if (engine) engine->setSequenceAutomation(autoBank.count > 0 ? &autoBank : nullptr);
}

// ---- hosted SQ-4 clip transport ----
DR_EXPORT void dr_set_host_mode(int on) {
    if (!engine) return;
    hostMode = on != 0;
    engine->setHostClipMode(hostMode, kBlock);
}
DR_EXPORT void dr_host_tempo(double bpm, double swing, double anchor) noexcept {
    if (engine) engine->hostTempo(bpm, swing, anchor);
}
DR_EXPORT uint8_t* dr_clip_data_ptr() noexcept { return clipData; }
DR_EXPORT int dr_clip_data_cap() noexcept { return kMaxClipBytes; }
DR_EXPORT void dr_host_clip(int bytes, int bars, double atFrame, int hasRhythm) noexcept {
    if (!engine) return;
    const int n = std::clamp(bytes, 0, kMaxClipBytes);
    engine->hostClip(clipData, n, std::max(1, bars), atFrame, 0, hasRhythm ? &rhythmStaging : nullptr, nullptr);
}
DR_EXPORT void dr_host_clip_stop(double atFrame) noexcept {
    if (engine) engine->hostClipStop(atFrame);
}
DR_EXPORT void dr_host_clip_update(int bytes, int bars, int hasRhythm, int keepRhythm) noexcept {
    if (!engine) return;
    const int n = std::clamp(bytes, 0, kMaxClipBytes);
    engine->hostClipUpdate(clipData, n, std::max(1, bars),
        hasRhythm ? &rhythmStaging : nullptr, nullptr, /*keepAutomation=*/true, keepRhythm != 0);
}
DR_EXPORT int dr_host_events_take() noexcept {
    if (!engine) return 0;
    hostEventCount = engine->takeHostEvents(hostEvents, kMaxHostEvents);
    return hostEventCount;
}
DR_EXPORT int dr_host_event_type(int i) noexcept {
    if (i < 0 || i >= hostEventCount) return -1;
    switch (hostEvents[i].t) {
        case HostEvent::T::Start: return 0;
        case HostEvent::T::Stop:  return 1;
        case HostEvent::T::Pos:   return 2;
    }
    return -1;
}
DR_EXPORT double dr_host_event_frame(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].frame : 0.0; }
DR_EXPORT int dr_host_event_step(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].step : 0; }
DR_EXPORT int dr_host_event_bar(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].bar : 0; }

// ---- render ----
DR_EXPORT float* dr_bus_out_ptr(int ch) noexcept {
    return (ch >= 0 && ch < DR_NBUSES * 2) ? busOut[ch] : nullptr;
}
DR_EXPORT float* dr_kick_key_out_ptr() noexcept { return kickKeyOut; }
DR_EXPORT float* dr_ext_key_ptr(int ch) noexcept {
    return (ch >= 0 && ch < KEY_CHANNELS) ? extKey[ch] : nullptr;
}
DR_EXPORT int dr_wants_sidechain() noexcept { return (engine && engine->wantsSidechainInput()) ? 1 : 0; }
DR_EXPORT void dr_render(int n, double frame, int extKeyMask) noexcept {
    if (!engine) return;
    n = std::clamp(n, 0, kBlock);
    if (n <= 0) return;
    if (hostMode) engine->hostSetFrame(frame);
    if (extKeyMask) {
        const float* ptrs[KEY_CHANNELS];
        for (int c = 0; c < KEY_CHANNELS; ++c) ptrs[c] = (extKeyMask & (1 << c)) ? extKey[c] : nullptr;
        engine->setSidechainInput(ptrs);
    } else {
        engine->setSidechainInput(nullptr);
    }
    engine->setKickKeyOutput(kickKeyOut);
    float* outs[DR_NBUSES][2];
    for (int b = 0; b < DR_NBUSES; ++b) {
        outs[b][0] = busOut[b * 2];
        outs[b][1] = busOut[b * 2 + 1];
    }
    engine->render(outs, n);
}
DR_EXPORT void dr_pad_fx_process(int pad, int n) noexcept {
    if (!engine) return;
    n = std::clamp(n, 0, kBlock);
    if (n <= 0) return;
    engine->processPadFxForTest(pad, busOut[0], busOut[1], n);
}
DR_EXPORT void dr_pad_filter_process(int pad, int n) noexcept {
    if (!engine) return;
    n = std::clamp(n, 0, kBlock);
    if (n <= 0) return;
    engine->processPadFilterForTest(pad, busOut[0], busOut[1], n);
}
DR_EXPORT void dr_pad_sample_process(int pad, double semis, int resetState, int n) noexcept {
    if (!engine) return;
    n = std::clamp(n, 0, kBlock);
    if (n <= 0) return;
    engine->processPadSampleForTest(pad, semis, resetState != 0, busOut[0], busOut[1], n);
}

// ---- viz + telemetry + pad capture ----
DR_EXPORT float dr_viz(int field) noexcept {
    if (!engine) return 0.0f;
    switch (field) {
        case 0: return engine->vizA;
        case 1: return engine->vizB;
        default: return engine->vizEnv;
    }
}
DR_EXPORT int dr_lane_pos(int i) noexcept { return engine ? engine->lanePosition(i) : -1; }
DR_EXPORT float* dr_telemetry_ptr() noexcept { return telemetry; }
DR_EXPORT int dr_telemetry_count() noexcept { return kTelemetryValues; }
// Returns bit0 = dynamics/echo fresh, bit1 = reverb fresh.
DR_EXPORT int dr_telemetry_take(int pad, int bus) noexcept {
    if (!engine) return 0;
    const FxTelemetry t = engine->fxTelemetry(pad, bus);
    int mask = 0;
    if ((uint32_t)t.serial != telemetrySerial) { telemetrySerial = (uint32_t)t.serial; mask |= 1; }
    if ((uint32_t)t.reverbSerial != reverbSerial) { reverbSerial = (uint32_t)t.reverbSerial; mask |= 2; }
    if (mask) std::copy(t.values.begin(), t.values.end(), telemetry);
    return mask;
}
DR_EXPORT float* dr_comp_trace_ptr() noexcept { return compTraceBuf; }
DR_EXPORT int dr_comp_trace_take(int pad, int bus) noexcept {
    if (!engine) return 0;
    return engine->compTrace(pad, bus).pull(compTraceCursor, compTraceBuf, nullptr, kMaxCompTrace);
}
DR_EXPORT void dr_comp_trace_reset(int pad, int bus) noexcept {
    if (engine) compTraceCursor = engine->compTrace(pad, bus).frames();
}
DR_EXPORT void dr_set_pad_capture(int on) noexcept {
    if (!engine) return;
    engine->setPadCapture(on != 0);
    for (int i = 0; i < DR_NPADS; ++i) capCursors[i] = engine->padCapture(i).frames();
}
DR_EXPORT float* dr_pad_capture_ptr() noexcept { return capBuf; }
DR_EXPORT int dr_pad_capture_pull(int pad, int want) noexcept {
    if (!engine || pad < 0 || pad >= DR_NPADS) return 0;
    const int n = std::clamp(want, 0, kCaptureBlock);
    const auto& tap = engine->padCapture(pad);
    if ((int64_t)(tap.frames() - capCursors[pad]) < n) return 0;
    return tap.pull(capCursors[pad], capBuf, nullptr, n);
}
