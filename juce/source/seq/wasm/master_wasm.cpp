// SQ-4 Master Bus WebAssembly bridge.
// A plain C API around fable::seq::MasterBus (juce/source/seq/dsp/MasterBus.h),
// driven by src/seq/master-worklet-wasm.js. JUCE-free.
#include "../dsp/MasterBus.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#define SQM_EXPORT extern "C" __attribute__((used, visibility("default")))

using namespace fable;
using namespace fable::seq;

namespace {

constexpr int kBlock = 128;

constexpr const char* kParamNames[MASTER_FX_PARAMS] = {
    "master.fx.eq.on",
    "master.fx.eq.low", "master.fx.eq.mid", "master.fx.eq.mfreq", "master.fx.eq.high",
    "master.fx.eq.lfreq", "master.fx.eq.m2freq", "master.fx.eq.hfreq", "master.fx.eq.mid2",
    "master.fx.eq.lq", "master.fx.eq.ltype", "master.fx.eq.lon",
    "master.fx.eq.mq", "master.fx.eq.mtype", "master.fx.eq.mon",
    "master.fx.eq.m2q", "master.fx.eq.m2type", "master.fx.eq.m2on",
    "master.fx.eq.hq", "master.fx.eq.htype", "master.fx.eq.hon",
    "master.fx.ott.on", "master.fx.ott.depth", "master.fx.ott.time", "master.fx.ott.up", "master.fx.ott.down",
    "master.fx.comp.on", "master.fx.comp.thr", "master.fx.comp.att", "master.fx.comp.rel", "master.fx.comp.ratio",
    "master.fx.limiter.on", "master.fx.limiter.ceiling",
    "master.fx.comp.sc", "master.fx.comp.schp",
};

constexpr std::array<float, MASTER_FX_PARAMS> kDefaults = {
    0.0f,
    0.0f, 0.0f, 900.0f, 0.0f,
    120.0f, 2500.0f, 6000.0f, 0.0f,
    0.70710678f, 0.0f, 1.0f,
    0.9f, 1.0f, 1.0f,
    0.9f, 1.0f, 1.0f,
    0.70710678f, 2.0f, 1.0f,
    1.0f, 0.35f, 1.0f, 1.0f, 1.0f,
    1.0f, -16.0f, 0.003f, 0.25f, 4.0f,
    1.0f, -1.0f,
    0.0f, 20.0f,
};

MasterBus* bus = nullptr;
std::array<float, MASTER_FX_PARAMS> params = kDefaults;
float bufL[kBlock], bufR[kBlock];
float keyIn[kBlock];

} // namespace

SQM_EXPORT void sqm_create() {
    if (!bus) bus = new MasterBus();
}

SQM_EXPORT void sqm_prepare(double sampleRate) {
    if (!bus) bus = new MasterBus();
    params = kDefaults;
    bus->prepare(sampleRate, 1.0f);
    bus->fx.setParams(params);
    bus->fx.ceilingSmooth.snap((float)bus->fx.targetCeiling());
}

SQM_EXPORT int sqm_latency() noexcept {
    return bus ? bus->latencySamples() : 0;
}

SQM_EXPORT int sqm_param_count() noexcept { return MASTER_FX_PARAMS; }
SQM_EXPORT const char* sqm_param_name(int id) noexcept {
    return (id >= 0 && id < MASTER_FX_PARAMS) ? kParamNames[id] : "";
}

SQM_EXPORT void sqm_set_param(int id, float v) noexcept {
    if (id < 0 || id >= MASTER_FX_PARAMS || !std::isfinite(v)) return;
    params[(size_t)id] = v;
}

SQM_EXPORT void sqm_commit_params() noexcept {
    if (bus) bus->fx.setParams(params);
}

SQM_EXPORT void sqm_set_gain(float v) noexcept {
    if (bus && std::isfinite(v)) bus->masterGain.setTargetValue(std::max(0.0f, v));
}

SQM_EXPORT int sqm_key_channel() noexcept {
    return bus ? bus->fx.keyChannel : -1;
}

SQM_EXPORT float* sqm_buf_l() noexcept { return bufL; }
SQM_EXPORT float* sqm_buf_r() noexcept { return bufR; }
SQM_EXPORT float* sqm_key_in() noexcept { return keyIn; }

SQM_EXPORT void sqm_process(int n, int hasKey) noexcept {
    if (!bus) return;
    n = std::clamp(n, 1, kBlock);
    bus->process(bufL, bufR, n, hasKey ? keyIn : nullptr);
}
