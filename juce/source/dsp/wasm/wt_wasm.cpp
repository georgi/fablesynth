// WT-1 WebAssembly bridge.
// A plain C API around one Engine + its Fx, driven by
// src/engine/worklet-wt-wasm.js. JUCE-free. It adds no DSP: every call
// forwards to the same entry points FableAudioProcessor / SeqAudioProcessor use.
//
// Memory contract: compiled with ALLOW_MEMORY_GROWTH=1 (INITIAL_MEMORY=64MB,
// MAXIMUM_MEMORY=512MB) to cover high sample rates and user wavetables.
// The JS worklet re-binds its typed-array views whenever memory.buffer grows
// (only message-time calls like prepare / table_alloc can grow; wt_render never allocates).
#include "../Engine.h"
#include "../Fx.h"
#include "../Params.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#define WT_EXPORT extern "C" __attribute__((used, visibility("default")))

using namespace fable;

namespace {

constexpr int kBlock = 128;
constexpr int kMaxTables = 256;
constexpr int kMaxChain = SEQ_NPATTERNS;
constexpr int kTelemetryValues = FxTelemetry::count;
constexpr int kMaxClipBytes = SQ_MAX_BARS * 512;
constexpr int kMaxHostEvents = 64;
constexpr int kMaxStepEvents = 64;
constexpr int kMaxCompTrace = 4800;

Engine* engine = nullptr;
Fx* fx = nullptr;
double sr = 48000.0;
double bpm = 120.0;
double hostBpm = 120.0;
double hostAnchor = 0.0;
double transportBeats = 0.0;
bool hostMode = false;

float outL[kBlock], outR[kBlock];
float keyIn[kBlock];
uint8_t patterns[SEQ_PATTERN_BYTES];
int chain[kMaxChain];
int arpNotes[kMaxArpCycle];
uint8_t arpFlags[48]; // hits[16], accents[16], slides[16]
uint8_t arpStack[kMaxArpCycle * kMaxCompNotes];
uint8_t arpStackCount[kMaxArpCycle];
uint8_t arpLens[kMaxArpCycle];
int8_t scaleTable[64 * 12];
uint8_t clipData[kMaxClipBytes];
float autoTableBuf[AUTO_TABLE_SIZE];
AutoBank autoBank{};
HostEvent hostEvents[kMaxHostEvents];
int hostEventCount = 0;
Engine::WtStepEvent stepEvents[kMaxStepEvents];
int stepEventCount = 0;
float modViz[NUM_MOD_DESTS];
float telemetry[kTelemetryValues];
uint64_t lastMeterSerial = 0;
uint32_t telemetrySerial = 0;
int silentMeterSamples = 0;
float compTraceBuf[kMaxCompTrace];
uint64_t compTraceCursor = 0;

std::vector<TablePtr> tableSlots;

ArpPattern buildArp(int enabled, double rate, double gate, int length, int comp, int strum) noexcept {
    ArpPattern a;
    a.enabled = enabled != 0;
    if (a.enabled) {
        a.rate = std::clamp(rate, 0.125, 1.0);
        a.gate = std::clamp(gate, 0.05, 0.95);
        a.length = std::clamp(length, 16, kMaxArpCycle);
        std::copy(arpNotes, arpNotes + a.length, a.notes.begin());
        for (int i = 0; i < 16; ++i) {
            a.hits[(size_t)i] = arpFlags[i] != 0;
            a.accents[(size_t)i] = arpFlags[16 + i] != 0;
            a.slides[(size_t)i] = arpFlags[32 + i] != 0;
        }
        a.comp = comp != 0;
        a.strum = std::clamp(strum, 0, kStrumMaxMs);
        if (a.comp) {
            for (int s = 0; s < a.length; ++s) {
                const int cnt = std::min((int)arpStackCount[s], kMaxCompNotes);
                a.stackCount[(size_t)s] = (uint8_t)cnt;
                a.lens[(size_t)s] = arpLens[s];
                for (int k = 0; k < cnt; ++k)
                    a.stack[(size_t)s][(size_t)k] = arpStack[s * kMaxCompNotes + k];
            }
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
    r.enabled = enabled != 0;
    r.fit = fit != 0;
    r.steps = steps;
    r.rotation = rotation;
    r.cycleBeats = cycleBeats;
    return r;
}

void writeSilentTelemetry() noexcept {
    FxTelemetry idle;
    for (int i = 0; i < kTelemetryValues; ++i) telemetry[i] = idle.values[(size_t)i];
    if (fx) telemetry[FxTelemetry::time] = fx->delayTimeCur();
    ++telemetrySerial;
}

} // namespace

// ---- lifecycle ----
WT_EXPORT void wt_create() {
    if (!engine) { engine = new Engine(); fx = new Fx(); }
}

WT_EXPORT void wt_prepare(double sampleRate) {
    sr = std::max(1.0, sampleRate);
    engine->prepare(sr);
    fx->prepare(sr);
    engine->setParams(defaultParams());
    bpm = std::clamp((double)engine->params()[SEQ_BPM] > 0.0 ? (double)engine->params()[SEQ_BPM] : 120.0, 1.0, 1000.0);
    hostBpm = 120.0;
    hostAnchor = 0.0;
    transportBeats = 0.0;
    hostMode = false;
    engine->setBpm(bpm);
    fx->setParams(engine->params(), bpm);
    tableSlots.clear();
    hostEventCount = 0;
    stepEventCount = 0;
    std::fill(modViz, modViz + NUM_MOD_DESTS, 0.0f);
    lastMeterSerial = fx->telemetry().serial;
    telemetrySerial = 0;
    silentMeterSamples = 0;
    compTraceCursor = fx->compTrace().frames();
}

WT_EXPORT int wt_latency() noexcept { return fx ? fx->latencySamples() : 0; }

// ---- parameters (single source: Params.h / Params.cpp) ----
WT_EXPORT int wt_param_count() noexcept { return NUM_PARAMS; }
WT_EXPORT const char* wt_param_name(int id) {
    return (id >= 0 && id < NUM_PARAMS) ? paramInfo()[(size_t)id].pid.c_str() : "";
}
WT_EXPORT int wt_param_curve(int id) noexcept {
    if (id < 0 || id >= NUM_PARAMS) return 0;
    const auto c = paramInfo()[(size_t)id].curve;
    return c == Curve::Log ? 1 : c == Curve::Int ? 2 : 0;
}
WT_EXPORT float wt_param_min(int id) noexcept {
    return (id >= 0 && id < NUM_PARAMS) ? paramInfo()[(size_t)id].min : 0.0f;
}
WT_EXPORT float wt_param_max(int id) noexcept {
    return (id >= 0 && id < NUM_PARAMS) ? paramInfo()[(size_t)id].max : 0.0f;
}
WT_EXPORT int wt_dst_count() noexcept { return NUM_MOD_DESTS; }
WT_EXPORT int wt_dst_target(int dst) noexcept {
    return (dst >= 0 && dst < NUM_MOD_DESTS) ? dstTarget(dst) : (int)DST_NONE;
}

WT_EXPORT void wt_set_param(int id, float v) noexcept {
    if (!engine || id < 0 || id >= NUM_PARAMS || !std::isfinite(v)) return;
    engine->setParam(id, v);
    if (id == SEQ_BPM && !hostMode) {
        bpm = std::clamp((double)v, 1.0, 1000.0);
        engine->setBpm(bpm);
    }
}

WT_EXPORT void wt_set_param_raw(int id, float v) noexcept {
    if (!engine || id < 0 || id >= NUM_PARAMS || !std::isfinite(v)) return;
    engine->params()[(size_t)id] = v;
}

WT_EXPORT void wt_init_commit() noexcept {
    if (!engine) return;
    engine->setParams(engine->params());
    const double raw = hostMode ? hostBpm : (double)engine->params()[SEQ_BPM];
    bpm = std::clamp(raw > 0.0 ? raw : 120.0, 1.0, 1000.0);
    engine->setBpm(bpm);
}

WT_EXPORT float wt_get_param(int id) noexcept {
    return (engine && id >= 0 && id < NUM_PARAMS) ? engine->params()[(size_t)id] : 0.0f;
}

WT_EXPORT int wt_is_auto_held(int id) noexcept {
    return (engine && id >= 0 && id < NUM_PARAMS && engine->isAutoHeld(id)) ? 1 : 0;
}

// ---- wavetables (bulk + incremental slot updates) ----
WT_EXPORT void wt_table_count(int n) {
    n = std::clamp(n, 0, kMaxTables);
    tableSlots.resize((size_t)n);
    if (engine) {
        engine->setTables(tableSlots);
        engine->collectRetiredTables();
    }
}

WT_EXPORT float* wt_table_alloc(int slot, int frames, int mips, int size) {
    if (slot < 0 || slot >= kMaxTables) return nullptr;
    if ((int)tableSlots.size() <= slot) tableSlots.resize((size_t)slot + 1);
    auto t = std::make_shared<GeneratedTable>();
    t->frames = frames;
    t->mips = mips;
    t->size = size;
    t->data.resize((size_t)frames * (size_t)mips * (size_t)size);
    tableSlots[(size_t)slot] = t;
    return t->data.data();
}

WT_EXPORT void wt_table_commit() {
    if (!engine) return;
    engine->setTables(tableSlots);
    engine->collectRetiredTables();
}

// ---- notes / MIDI ----
WT_EXPORT void wt_note_on(int note, double vel) noexcept {
    if (engine) engine->noteOn(note, vel);
}
WT_EXPORT void wt_note_off(int note) noexcept {
    if (engine) engine->noteOff(note);
}
WT_EXPORT void wt_pitch_bend(double semis) noexcept {
    if (engine) engine->pitchBend(semis);
}
WT_EXPORT void wt_sustain(int down) noexcept {
    if (engine) engine->sustainPedal(down != 0);
}
WT_EXPORT void wt_bpm(double v) noexcept {
    bpm = (std::isfinite(v) && v > 1.0) ? std::min(v, 1000.0) : 120.0;
    if (engine) engine->setBpm(bpm);
}
WT_EXPORT void wt_panic(int preserveTransport) noexcept {
    if (!engine || !fx) return;
    engine->panic();
    if (!preserveTransport) engine->clearHostedTransport();
    fx->reset();
    silentMeterSamples = 0;
    lastMeterSerial = fx->telemetry().serial;
    compTraceCursor = fx->compTrace().frames();
}

// ---- standalone sequencer ----
WT_EXPORT uint8_t* wt_patterns_ptr() noexcept { return patterns; }
WT_EXPORT int wt_patterns_len() noexcept { return SEQ_PATTERN_BYTES; }
WT_EXPORT void wt_patterns_commit() noexcept {
    if (engine) engine->setSeqPatterns(patterns, SEQ_PATTERN_BYTES);
}

WT_EXPORT int* wt_chain_ptr() noexcept { return chain; }
WT_EXPORT int wt_chain_cap() noexcept { return kMaxChain; }
WT_EXPORT void wt_chain_commit(int len) noexcept {
    if (engine) engine->setSeqChain(chain, std::clamp(len, 0, kMaxChain));
}

WT_EXPORT void wt_seq_play() noexcept {
    if (engine) engine->seqPlay();
}
WT_EXPORT void wt_seq_stop() noexcept {
    if (engine) engine->seqStop();
}

WT_EXPORT int* wt_arp_notes_ptr() noexcept { return arpNotes; }
WT_EXPORT int wt_arp_max_cycle() noexcept { return kMaxArpCycle; }
WT_EXPORT uint8_t* wt_arp_flags_ptr() noexcept { return arpFlags; }
WT_EXPORT uint8_t* wt_arp_stack_ptr() noexcept { return arpStack; }
WT_EXPORT int wt_arp_max_comp_notes() noexcept { return kMaxCompNotes; }
WT_EXPORT uint8_t* wt_arp_stack_count_ptr() noexcept { return arpStackCount; }
WT_EXPORT uint8_t* wt_arp_lens_ptr() noexcept { return arpLens; }
WT_EXPORT void wt_set_arp(int enabled, double rate, double gate, int length, int comp, int strum) noexcept {
    if (engine) engine->setArp(buildArp(enabled, rate, gate, length, comp, strum));
}

WT_EXPORT int8_t* wt_scale_ptr() noexcept { return scaleTable; }
WT_EXPORT void wt_set_scale(int length) noexcept {
    if (engine) engine->setSeqScale(buildScale(length));
}

WT_EXPORT void wt_set_rhythm(int enabled, int fit, int steps, int rotation, int cycleBeats) noexcept {
    if (engine) engine->setSequenceRhythm(buildRhythm(enabled, fit, steps, rotation, cycleBeats));
}

// ---- automation staging (both standalone seqauto and hosted clip auto) ----
WT_EXPORT void wt_auto_clear() noexcept { autoBank.count = 0; }
WT_EXPORT float* wt_auto_table_ptr() noexcept { return autoTableBuf; }
WT_EXPORT int wt_auto_table_cap() noexcept { return AUTO_TABLE_SIZE; }
WT_EXPORT void wt_auto_add_lane(int paramId, int len, int fit, int rot, int isFx) noexcept {
    if (autoBank.count >= AUTO_MAX_LANES || paramId < 0 || paramId >= NUM_PARAMS) return;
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
WT_EXPORT void wt_set_seq_auto() noexcept {
    if (engine) engine->setSequenceAutomation(autoBank.count > 0 ? &autoBank : nullptr);
}
WT_EXPORT void wt_host_auto_commit() noexcept {
    if (engine) engine->hostAutomation(autoBank.count > 0 ? &autoBank : nullptr);
}

// ---- hosted SQ-4 clip transport ----
WT_EXPORT void wt_set_host_mode(int on) {
    hostMode = on != 0;
    if (engine) engine->setHostClipMode(hostMode, kBlock);
}
WT_EXPORT void wt_host_tempo(double b, double swing, double anchor) noexcept {
    if (std::isfinite(b)) {
        hostBpm = b;
        bpm = std::clamp(b > 0.0 ? b : 120.0, 1.0, 1000.0);
    }
    if (std::isfinite(anchor)) hostAnchor = anchor;
    if (engine) engine->hostTempo(bpm, swing, hostAnchor);
    if (fx) fx->setLabTempo(bpm);
}
WT_EXPORT uint8_t* wt_clip_data_ptr() noexcept { return clipData; }
WT_EXPORT int wt_clip_data_cap() noexcept { return kMaxClipBytes; }
WT_EXPORT void wt_host_clip(int bytes, int bars, double atFrame,
                            int arpEn, double arpRate, double arpGate, int arpLen, int arpComp, int arpStrum,
                            int rhyEn, int rhyFit, int rhySteps, int rhyRot, int rhyCycle, int scaleLen) {
    if (!engine) return;
    const int n = std::clamp(bytes, 0, kMaxClipBytes);
    engine->hostClip(clipData, n, std::max(1, bars), atFrame, 0,
                     buildArp(arpEn, arpRate, arpGate, arpLen, arpComp, arpStrum),
                     nullptr,
                     buildRhythm(rhyEn, rhyFit, rhySteps, rhyRot, rhyCycle),
                     buildScale(scaleLen));
}
WT_EXPORT void wt_host_clip_stop(double atFrame) noexcept {
    if (engine) engine->hostClipStop(atFrame);
}
WT_EXPORT void wt_host_clip_update(int bytes, int bars,
                                   int arpEn, double arpRate, double arpGate, int arpLen, int arpComp, int arpStrum,
                                   int rhyEn, int rhyFit, int rhySteps, int rhyRot, int rhyCycle, int scaleLen) {
    if (!engine) return;
    const int n = std::clamp(bytes, 0, kMaxClipBytes);
    engine->hostClipUpdate(clipData, n, std::max(1, bars),
                           buildArp(arpEn, arpRate, arpGate, arpLen, arpComp, arpStrum),
                           nullptr,
                           buildRhythm(rhyEn, rhyFit, rhySteps, rhyRot, rhyCycle),
                           buildScale(scaleLen),
                           /*keepAutomation=*/true);
}

WT_EXPORT int wt_host_events_count() noexcept { return hostEventCount; }
WT_EXPORT int wt_host_event_type(int i) noexcept {
    if (i < 0 || i >= hostEventCount) return -1;
    switch (hostEvents[i].t) {
        case HostEvent::T::Start: return 0;
        case HostEvent::T::Stop:  return 1;
        case HostEvent::T::Pos:   return 2;
    }
    return -1;
}
WT_EXPORT int wt_host_event_step(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].step : 0; }
WT_EXPORT int wt_host_event_bar(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].bar : 0; }
WT_EXPORT double wt_host_event_frame(int i) noexcept { return (i >= 0 && i < hostEventCount) ? hostEvents[i].frame : 0.0; }

WT_EXPORT int wt_step_events_count() noexcept { return stepEventCount; }
WT_EXPORT int wt_step_event_step(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].step : 0; }
WT_EXPORT int wt_step_event_pat(int i) noexcept { return (i >= 0 && i < stepEventCount) ? stepEvents[i].pat : 0; }

// ---- render & sidechain ----
WT_EXPORT float* wt_out_l() noexcept { return outL; }
WT_EXPORT float* wt_out_r() noexcept { return outR; }
WT_EXPORT float* wt_key_in() noexcept { return keyIn; }
WT_EXPORT int wt_key_channel() noexcept {
    if (!fx) return -1;
    if (engine) fx->setParams(engine->params(), bpm);
    return fx->keyChannel();
}

WT_EXPORT void wt_render(int n, double frame, int hasKey) noexcept {
    if (!engine || !fx) return;
    n = std::clamp(n, 1, kBlock);
    if (hostMode) {
        engine->hostSetFrame(frame);
    } else {
        engine->setTransport(transportBeats, true);
    }
    engine->render(outL, outR, n);
    fx->setMod(engine->fxMod());
    const double fxBpm = hostMode ? bpm : ((double)engine->params()[SEQ_BPM] > 0.0 ? (double)engine->params()[SEQ_BPM] : bpm);
    fx->setParams(engine->params(), fxBpm);
    const double ppq = hostMode
        ? std::max(0.0, frame - hostAnchor) * (bpm / 60.0) / sr
        : transportBeats;
    fx->setTransport(ppq, true);
    fx->process(outL, outR, n, hasKey ? keyIn : nullptr);
    transportBeats += ((double)n / sr) * (bpm / 60.0);

    hostEventCount = engine->takeHostEvents(hostEvents, kMaxHostEvents);
    stepEventCount = engine->takeStepEvents(stepEvents, kMaxStepEvents);

    for (int d = 0; d < NUM_MOD_DESTS; ++d) modViz[d] = (float)engine->vizMod[d];

    const auto t = fx->telemetry();
    if (t.serial != lastMeterSerial) {
        lastMeterSerial = t.serial;
        silentMeterSamples = 0;
        for (int i = 0; i < kTelemetryValues; ++i) telemetry[i] = t.values[(size_t)i];
        ++telemetrySerial;
    } else if (fx->isIdle()) {
        silentMeterSamples += n;
        const int win = std::max(1, (int)(sr / 30.0));
        if (silentMeterSamples >= win) {
            silentMeterSamples -= win;
            writeSilentTelemetry();
        }
    }
}

// ---- viz / mod / telemetry ----
WT_EXPORT float wt_viz_a() noexcept { return engine ? (float)engine->vizA : -1.0f; }
WT_EXPORT float wt_viz_b() noexcept { return engine ? (float)engine->vizB : -1.0f; }
WT_EXPORT int wt_viz_active() noexcept { return engine ? engine->vizActive : 0; }
WT_EXPORT float* wt_mod_ptr() noexcept { return modViz; }
WT_EXPORT int wt_mod_any() noexcept { return (engine && engine->vizModAny) ? 1 : 0; }
WT_EXPORT float* wt_telemetry_ptr() noexcept { return telemetry; }
WT_EXPORT uint32_t wt_telemetry_serial() noexcept { return telemetrySerial; }
WT_EXPORT int wt_ott_active() noexcept { return (fx && fx->ottActive()) ? 1 : 0; }
WT_EXPORT int wt_comp_active() noexcept { return (fx && fx->compActive()) ? 1 : 0; }
WT_EXPORT float wt_delay_time_target() noexcept {
    if (!fx) return 0.0f;
    if (engine) {
        const double fxBpm = hostMode ? bpm : ((double)engine->params()[SEQ_BPM] > 0.0 ? (double)engine->params()[SEQ_BPM] : bpm);
        fx->setParams(engine->params(), fxBpm);
    }
    return fx->delayTimeTarget();
}

WT_EXPORT float* wt_comp_trace_ptr() noexcept { return compTraceBuf; }
WT_EXPORT int wt_comp_trace_take() noexcept {
    if (!fx) return 0;
    return fx->compTrace().pull(compTraceCursor, compTraceBuf, nullptr, kMaxCompTrace);
}
WT_EXPORT void wt_comp_trace_reset() noexcept {
    if (fx) compTraceCursor = fx->compTrace().frames();
}

// ---- test / offline inspection hooks ----
WT_EXPORT void wt_fx_process(int n) noexcept {
    if (!fx || !engine) return;
    n = std::clamp(n, 1, kBlock);
    const double fxBpm = hostMode ? bpm : ((double)engine->params()[SEQ_BPM] > 0.0 ? (double)engine->params()[SEQ_BPM] : bpm);
    fx->setParams(engine->params(), fxBpm);
    fx->process(outL, outR, n, nullptr);
}
WT_EXPORT int wt_any_gated() noexcept {
    return (engine && engine->gatedVoiceCountForTesting() > 0) ? 1 : 0;
}
WT_EXPORT int wt_first_gated_note() noexcept {
    if (!engine) return -1;
    const Voice* v = engine->newestGatedVoiceForTesting();
    return v ? v->note : -1;
}
WT_EXPORT int wt_clip_active() noexcept {
    return (engine && engine->clipHost().isPlaying()) ? 1 : 0;
}
WT_EXPORT int wt_clip_arp_enabled() noexcept {
    return (engine && engine->clipHost().isPlaying() && engine->clipHost().arp().enabled) ? 1 : 0;
}
WT_EXPORT int wt_clip_arp_note0() noexcept {
    return (engine && engine->clipHost().isPlaying() && engine->clipHost().arp().enabled)
        ? engine->clipHost().arp().notes[0] : -1;
}
WT_EXPORT int wt_voice_count() noexcept { return NVOICES; }
WT_EXPORT int wt_voice_gate(int i) noexcept {
    return (engine && i >= 0 && i < NVOICES && engine->voicesForTesting()[(size_t)i].gate) ? 1 : 0;
}
WT_EXPORT int wt_voice_pending(int i) noexcept {
    return (engine && i >= 0 && i < NVOICES && engine->voicesForTesting()[(size_t)i].hasPending) ? 1 : 0;
}
WT_EXPORT int wt_voice_note(int i) noexcept {
    return (engine && i >= 0 && i < NVOICES) ? engine->voicesForTesting()[(size_t)i].note : 0;
}
WT_EXPORT double wt_voice_pitch(int i) noexcept {
    return (engine && i >= 0 && i < NVOICES) ? engine->voicesForTesting()[(size_t)i].pitch : 0.0;
}
WT_EXPORT double wt_voice_age(int i) noexcept {
    return (engine && i >= 0 && i < NVOICES) ? (double)engine->voicesForTesting()[(size_t)i].age : 0.0;
}
WT_EXPORT int wt_voice_env_state(int i) noexcept {
    return (engine && i >= 0 && i < NVOICES) ? engine->voicesForTesting()[(size_t)i].ampEnv.state : 0;
}
WT_EXPORT double wt_voice_env_level(int i) noexcept {
    return (engine && i >= 0 && i < NVOICES) ? engine->voicesForTesting()[(size_t)i].ampEnv.level : 0.0;
}
WT_EXPORT double wt_voice_adaa_mix(int i) noexcept {
    return (engine && i >= 0 && i < NVOICES) ? engine->voicesForTesting()[(size_t)i].f1.c.driveMix : 0.0;
}
WT_EXPORT double wt_glfo_phase(int i) noexcept {
    return engine ? engine->globalLfoForTesting(i).phase : 0.0;
}
WT_EXPORT double wt_glfo_hold(int i) noexcept {
    return engine ? engine->globalLfoForTesting(i).hold : 0.0;
}
WT_EXPORT double wt_get_bpm() noexcept { return engine ? engine->bpmForTesting() : 120.0; }
WT_EXPORT double wt_poly_k() noexcept { return engine ? (double)engine->polyKForTesting() : 0.0; }
WT_EXPORT double wt_seq_earliest_off() noexcept { return engine ? engine->earliestSeqOffForTesting() : -1.0; }
WT_EXPORT float wt_delay_fb_target() noexcept { return fx ? fx->delayFbTarget() : 0.0f; }
