#include "SeqProcessor.h"
#include "SeqEditor.h"
#include "SessionCodec.h"
#include "dsp/ClipLibrary.gen.h"
#include "dsp/SeqFactory.h"

#include "../dsp/Params.h"
#include "../dsp/Presets.h"
#include "../dsp/Wavetables.h"
#include "../bass/dsp/BassParams.h"
#include "../bass/dsp/BassPatches.h"
#include "../drum/dsp/DrumParams.h"
#include "../drum/dsp/DrumKits.h"
#include "../drum/dsp/DrumTables.h"
#include "../drum/dsp/SampledTables.gen.h"

#include <cmath>

using namespace fable;

// ---- parameter table ------------------------------------------------------
// SQ-4's tiny host surface: a master fader, the global transport (swing / bpm /
// quant), and four track faders. Every musical decision still routes through
// the Conductor; these exist so a DAW can automate the mix + transport.
namespace {
enum { SQ_MASTER = 0, SQ_SWING, SQ_BPM, SQ_QUANT, SQ_VOL0, SQ_VOL1, SQ_VOL2, SQ_VOL3, SQ_NPARAMS };

const std::vector<std::string> SQ_QUANT_LABELS = { "1 BAR", "1/4", "OFF" };

// Overlay a pid->value patch map onto a flat engine param array, resolving pids
// through the engine's ParamInfo table (Enum/Bool carried verbatim, matching
// each standalone processor's inline-load path).
template <typename Arr, typename Table>
void overlayInline(Arr& arr, const std::map<std::string, float>& params, const Table& info) {
    for (const auto& kv : params)
        for (const auto& d : info)
            if (d.pid == kv.first) { arr[(size_t)d.id] = kv.second; break; }
}

// This processor is a fixed 4-track rig — every index-based engine routing
// below (prepareToPlay/applyTrackPatch/computeTrackParams/loadTrackParams/the
// render paths) hardcodes track 0 = DR1, track 1 = BL1, tracks 2-3 = WT1.
// fable::validateSession (SeqModel.h) only checks the doc is internally
// consistent (clip byte counts vs. each track's own machine) — it says
// nothing about track count or which machine sits at which index, because
// the web schema and codec are layout-agnostic by design (other layouts are
// valid SessionDoc v:1 documents). So the guard belongs here, at THIS
// processor's apply boundary, not in the shared model/codec: a schema-valid
// doc with a different track count or a swapped machine would otherwise
// reach applySessionJson (LOAD button, and setStateInformation's SESSION
// child) and drive an out-of-bounds/mismatched-size read in loadTrackParams
// (e.g. a 48-byte BL1 clip routed to DrumEngine, which reads ~256 bytes).
bool sqLayoutMatches(const SessionData& doc) {
    static const Machine kLayout[4] = { Machine::DR1, Machine::BL1, Machine::WT1, Machine::WT1 };
    if (doc.tracks.size() != 4) return false;
    for (int i = 0; i < 4; ++i)
        if (doc.tracks[(size_t)i].machine != kLayout[i]) return false;
    return true;
}

const char* sqMachineLabel(Machine machine) {
    switch (machine) {
        case Machine::DR1: return "DR-1";
        case Machine::BL1: return "BL-1";
        case Machine::WT1: return "WT-1";
    }
    return "UNKNOWN";
}

codeact::Json sqPresetReferences(const SessionData& current) {
    juce::Array<codeact::Json> entries;
    const auto& library = factorySessionLibrary();
    for (size_t index = 0; index < library.size(); ++index) {
        const auto& preset = library[index];
        const auto name = juce::String(preset.name);
        const auto family = juce::String(preset.family);
        const auto variation = juce::String(preset.variation);
        bool authored = false;
        juce::Array<codeact::Json> tags, tracks;
        for (const auto& tag : preset.tags) {
            tags.add(juce::String(tag));
            authored = authored || tag == "authored";
        }
        for (const auto& track : preset.session.tracks)
            tracks.add(juce::String(sqMachineLabel(track.machine)) + " · " + juce::String(track.name));
        auto entry = codeact::object({
            { "id", "session." + juce::String((int)index) },
            { "name", name }, { "source", juce::String(authored ? "authored" : "factory") },
            { "family", family }, { "variation", variation },
            { "bpm", preset.session.bpm }, { "swing", preset.session.swing },
            { "energy", preset.energy }, { "tags", codeact::Json(tags) },
            { "tracks", codeact::Json(tracks) },
        });
        if (preset.name == "TIDAL MEMORY")
            codeact::put(entry, "note", "D minor, 118 BPM dub techno: soft chord stabs, deep bass, spacious dotted-eighth echoes.");
        else if (preset.name == "PHASE RUNNER")
            codeact::put(entry, "note", "F minor, 126 BPM dub techno: driving bass hook, dark chord echoes, low wooden response.");
        entries.add(std::move(entry));
    }
    const auto catalog = codeact::object({
        { "readOnly", true },
        { "description", "Compact SQ-4 session references for musical orientation. Filter entries before returning them." },
        { "currentSession", juce::String(current.name) }, { "entries", codeact::Json(entries) },
    });
    return codeact::object({ { "available", true }, { "presetCatalog", catalog },
                             { "techniqueLibrary", fable::agentTechniqueReferences("SQ-4") } });
}
} // namespace

namespace fable {
const std::vector<ParamInfo>& seqParamInfo() {
    static const std::vector<ParamInfo> v = [] {
        std::vector<ParamInfo> t;
        t.push_back({ SQ_MASTER, "master", "MASTER", 0, 1, 0.75f, Curve::Lin, Kind::Float, nullptr });
        t.push_back({ SQ_SWING,  "swing",  "SWING",  0, 1, 0.0f,  Curve::Lin, Kind::Float, nullptr });
        t.push_back({ SQ_BPM,    "bpm",    "BPM",   60, 200, 122.0f, Curve::Lin, Kind::Float, nullptr });
        t.push_back({ SQ_QUANT,  "quant",  "QUANT",  0, (float)SQ_QUANT_LABELS.size() - 1, 0,
                      Curve::Int, Kind::Enum, &SQ_QUANT_LABELS });
        t.push_back({ SQ_VOL0, "vol0", "VOL 0", 0, 1, 0.75f, Curve::Lin, Kind::Float, nullptr });
        t.push_back({ SQ_VOL1, "vol1", "VOL 1", 0, 1, 0.75f, Curve::Lin, Kind::Float, nullptr });
        t.push_back({ SQ_VOL2, "vol2", "VOL 2", 0, 1, 0.75f, Curve::Lin, Kind::Float, nullptr });
        t.push_back({ SQ_VOL3, "vol3", "VOL 3", 0, 1, 0.75f, Curve::Lin, Kind::Float, nullptr });
        return t;
    }();
    return v;
}

const std::vector<ParamInfo>& masterFxParamInfo() {
    static const std::vector<ParamInfo> v = [] {
        std::vector<ParamInfo> p;
        auto add = [&](const char* id, float lo, float hi, float def, Curve curve = Curve::Lin) {
            p.push_back({ (int)p.size(), id, id, lo, hi, def, curve, Kind::Float, nullptr });
        };
        add("fx.eq.on", 0, 1, 0); add("fx.eq.low", -15, 15, 0); add("fx.eq.mid", -15, 15, 0);
        add("fx.eq.mfreq", 20, 20000, 900, Curve::Log); add("fx.eq.high", -15, 15, 0);
        add("fx.eq.lfreq", 20, 20000, 120, Curve::Log); add("fx.eq.m2freq", 20, 20000, 2500, Curve::Log);
        add("fx.eq.hfreq", 20, 20000, 6000, Curve::Log); add("fx.eq.mid2", -15, 15, 0);
        add("fx.eq.lq", .2f, 12, .70710678f, Curve::Log); add("fx.eq.ltype", 0, 2, 0, Curve::Int);
        add("fx.eq.lon", 0, 1, 1); add("fx.eq.mq", .2f, 12, .9f, Curve::Log); add("fx.eq.mtype", 0, 2, 1, Curve::Int);
        add("fx.eq.mon", 0, 1, 1); add("fx.eq.m2q", .2f, 12, .9f, Curve::Log); add("fx.eq.m2type", 0, 2, 1, Curve::Int);
        add("fx.eq.m2on", 0, 1, 1); add("fx.eq.hq", .2f, 12, .70710678f, Curve::Log); add("fx.eq.htype", 0, 2, 2, Curve::Int);
        add("fx.eq.hon", 0, 1, 1);
        add("fx.ott.on", 0, 1, 1); add("fx.ott.depth", 0, 1, .35f); add("fx.ott.time", .01f, 10, 1, Curve::Log);
        add("fx.ott.up", 0, 2, 1); add("fx.ott.down", 0, 2, 1);
        add("fx.comp.on", 0, 1, 1); add("fx.comp.thr", -40, 0, -16); add("fx.comp.att", .0001f, .1f, .003f, Curve::Log);
        add("fx.comp.rel", .01f, 2, .25f, Curve::Log); add("fx.comp.ratio", 1, 20, 4);
        add("fx.limiter.on", 0, 1, 1); add("fx.limiter.ceiling", -12, -.1f, -1);
        // COMP side-chain (masterFx.ts): SC_SOURCES index and KEY HP.
        add("fx.comp.sc", 0, (float)SC_SOURCES.size() - 1, 0, Curve::Int); add("fx.comp.schp", 20, 500, 20, Curve::Log);
        jassert((int)p.size() == MASTER_FX_PARAMS);
        return p;
    }();
    return v;
}
} // namespace fable

fable::FableAgent& SeqAudioProcessor::getAgent() {
    if (!agent_) agent_ = std::make_unique<fable::FableAgent>([this] {
        fable::FableAgent::CapturedState state;
        state.snapshot.pluginName = getName();
        state.generation = agentStateGeneration_.load();
        const auto& surface = seqParamInfo();
        appendAgentApvts(state.snapshot, apvts, surface.data(), surface.size());
        const auto& session = conductor_ ? conductor_->session() : initialSession_;
        for (int track = 0; track < kTracks; ++track) {
            const auto values = computeTrackParams(track, session.tracks[(size_t)track].patch);
            const auto prefix = "track" + juce::String(track) + ".";
            auto append = [&](const auto& info) {
                for (const auto& d : info)
                    if (!d.hidden) state.snapshot.parameters.push_back(agentParameter(d, values[(size_t)d.id], prefix));
            };
            if (track == 0) append(drumParamInfo());
            else if (track == 1) append(bassParamInfo());
            else append(paramInfo());
        }
        state.document = captureAgentDocument(*this);
        state.snapshot.audio = agentAudioMeasurements(agentOutputMeter_.snapshot(), "SQ-4 final main output after track faders, master gain, and master limiter");
        juce::Array<codeact::Json> effects, tracks;
        for (int pad = 0; pad < DR_NPADS; ++pad)
            effects.add(agentFxMeters(fxTelemetry(0, pad, 0), "track0.pad" + juce::String(pad), "track0 MAIN shared reverb bus"));
        for (int track = 1; track < kTracks; ++track)
            effects.add(agentFxMeters(fxTelemetry(track), "track" + juce::String(track)));
        for (int track = 0; track < kTracks; ++track) {
            const auto rms = trackRms[track].load(std::memory_order_relaxed);
            tracks.add(codeact::object({
                { "scope", "track" + juce::String(track) },
                { "available", static_cast<bool>(codeact::get(state.snapshot.audio, "available")) && std::isfinite(rms) },
                { "tap", "Post track fader, before master fader/limiter; most recently rendered host block" },
                { "rmsLinear", std::isfinite(rms) ? codeact::Json(rms) : codeact::Json() },
                { "rmsDbfs", std::isfinite(rms) ? codeact::Json(std::max(-120.0, 20.0 * std::log10(std::max(1.0e-6, (double)rms)))) : codeact::Json() },
                { "window", "Last host block; independent of the output measurement's fixed 100 ms window" }
            }));
        }
        state.snapshot.meters = agentMeterObservations(state.snapshot.audio, effects, tracks);
        state.snapshot.references = sqPresetReferences(session);
        return state;
    }, [this](const std::vector<codeact::Change>& changes, juce::String& error) {
        if (!conductor_) { error = "Prepare SQ-4 audio before applying changes"; return false; }
        std::array<std::unordered_map<std::string, float>, kTracks> patches;
        std::array<bool, kTracks> touched {};
        std::vector<codeact::Change> surface;
        // Resolve every route and build complete patches before modifying the
        // document. A hosted patch keeps every original, unmodified parameter.
        for (const auto& c : changes) {
            if (apvts.getParameter(c.id)) { surface.push_back(c); continue; }
            bool found = false;
            for (int track = 0; track < kTracks; ++track) {
                const auto prefix = "track" + juce::String(track) + ".";
                if (!c.id.startsWith(prefix)) continue;
                if (!touched[(size_t)track]) patches[(size_t)track] = trackParameterValues(track);
                const auto key = c.id.substring(prefix.length()).toStdString();
                auto it = patches[(size_t)track].find(key);
                if (it == patches[(size_t)track].end()) break;
                it->second = static_cast<float>(c.after);
                touched[(size_t)track] = true;
                found = true;
                break;
            }
            if (!found) { error = "Parameter is no longer available: " + c.id; return false; }
        }
        // Conductor intentionally refuses tempo changes while clips are live
        // or queued. Reject the entire transaction instead of merely moving
        // the host parameter while leaving musical tempo unchanged.
        for (const auto& c : surface) if (c.id == "bpm" && c.before != c.after)
            for (int track = 0; track < kTracks; ++track)
                if (conductor_->ownerOf(track) != -2 || conductor_->queueOf(track) != -2) {
                    error = "Stop SQ-4 clips before applying a tempo change, then submit again.";
                    return false;
                }
        // Existing setTrackInlineParams/pollSessionParams enqueue commands.
        // Guarantee capacity for all four patches and all mixer/tempo updates
        // before any write; the audio consumer can only increase free space.
        if (cmdFifo_.getFreeSpace() < 32) {
            error = "SQ-4 audio command queue is busy. Try a new request after playback resumes.";
            return false;
        }
        pushUndoSnapshot();
        if (!applyAgentApvts(apvts, surface, error)) return false;
        for (int track = 0; track < kTracks; ++track)
            if (touched[(size_t)track]) setTrackInlineParams(track, patches[(size_t)track]);
        for (const auto& c : surface) if (c.id == "quant") {
            const auto target = static_cast<Quant>(static_cast<int>(c.after));
            for (int i = 0; i < 3 && conductor_->quant() != target; ++i) conductor_->cycleQuant(1);
        }
        pollSessionParams();
        ++agentEditRevision_;
        return true;
    });
    return *agent_;
}

juce::AudioProcessorValueTreeState::ParameterLayout SeqAudioProcessor::createLayout() {
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    const auto& info = seqParamInfo();

    auto make = [](const ParamInfo& d) -> std::unique_ptr<juce::RangedAudioParameter> {
        juce::ParameterID pid(d.pid, 1);
        juce::String name = juce::String(d.pid).toUpperCase();
        if (d.kind == Kind::Bool)
            return std::make_unique<juce::AudioParameterBool>(pid, name, d.def != 0.0f);
        if (d.kind == Kind::Enum) {
            juce::StringArray choices;
            for (const auto& s : *d.options) choices.add(s);
            return std::make_unique<juce::AudioParameterChoice>(pid, name, choices, (int)d.def);
        }
        ParamInfo di = d;
        juce::NormalisableRange<float> range(
            d.min, d.max,
            [di](float, float, float n) { return normToValue(di, n); },
            [di](float, float, float v) { return valueToNorm(di, v); });
        if (d.curve == Curve::Int) range.interval = 1.0f;
        return std::make_unique<juce::AudioParameterFloat>(pid, name, range, d.def);
    };

    auto mix = std::make_unique<juce::AudioProcessorParameterGroup>("mix", "MIX", " | ");
    for (int i : { (int)SQ_MASTER, (int)SQ_VOL0, (int)SQ_VOL1, (int)SQ_VOL2, (int)SQ_VOL3 })
        mix->addChild(make(info[(size_t)i]));
    layout.add(std::move(mix));
    auto tr = std::make_unique<juce::AudioProcessorParameterGroup>("transport", "TRANSPORT", " | ");
    for (int i : { (int)SQ_SWING, (int)SQ_BPM, (int)SQ_QUANT })
        tr->addChild(make(info[(size_t)i]));
    layout.add(std::move(tr));
    auto masterFx = std::make_unique<juce::AudioProcessorParameterGroup>("masterFx", "MASTER FX", " | ");
    for (const auto& d : fable::masterFxParamInfo()) {
        const auto descriptor = d;
        juce::NormalisableRange<float> range(d.min, d.max,
            [descriptor](float, float, float n) { return normToValue(descriptor, n); },
            [descriptor](float, float, float v) { return valueToNorm(descriptor, v); });
        if (d.curve == Curve::Int) range.interval = 1.0f;
        const int versionHint = (d.id >= 33) ? 2 : 1; // fx.comp.sc & fx.comp.schp appended in v2
        masterFx->addChild(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID("master." + juce::String(d.pid), versionHint),
            "MASTER " + juce::String(d.pid).toUpperCase(), range, d.def));
    }
    layout.add(std::move(masterFx));
    return layout;
}

void SeqAudioProcessor::alignTrack(int track, float* l, float* r, int n) {
    const auto t = (size_t)track;
    const int delay = trackDelaySamples_[t];
    if (delay == 0) return;
    auto& left = trackDelay_[t][0];
    auto& right = trackDelay_[t][1];
    for (int i = 0; i < n; ++i) {
        const float dl = left.read(delay), dr = right.read(delay);
        left.write(l[i]); right.write(r[i]);
        l[i] = dl; r[i] = dr;
    }
}

double SeqAudioProcessor::getTailLengthSeconds() const {
    // Static bound: hosts may query before prepare or while patches change.
    // Allow two serial drum pad/group delay+reverb chains, the longest voice
    // release (12 s), and output/filter settling. -160 dB loop decay leaves
    // 60 dB of downstream headroom above a -100 dBFS silence threshold.
    // Delay: 1.5 s maximum plus modulation margin, feedback <= .92.
    // Reverb: .98 feedback and <50 ms longest comb/allpass loop at any rate.
    const double delayTail = 1.6 * std::ceil(std::log(1.0e-8) / std::log(0.92));
    const double reverbTail = 0.05 * std::ceil(std::log(1.0e-8) / std::log(0.98));
    return std::ceil(12.0 + 2.0 * (delayTail + reverbTail) + 1.0);
}

// ---- construction ----------------------------------------------------------

SeqAudioProcessor::SeqAudioProcessor()
    : juce::AudioProcessor(BusesProperties()
          .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      apvts(*this, nullptr, "PARAMS", createLayout()) {
    rawMaster_ = apvts.getRawParameterValue("master");
    for (size_t i = 0; i < rawMasterFx_.size(); ++i)
        rawMasterFx_[i] = apvts.getRawParameterValue("master." + juce::String(fable::masterFxParamInfo()[i].pid));
    rawSwing_  = apvts.getRawParameterValue("swing");
    rawBpm_    = apvts.getRawParameterValue("bpm");
    for (int t = 0; t < kTracks; ++t) {
        rawVol_[t] = apvts.getRawParameterValue("vol" + juce::String(t));
        trackStep[t].store(-1, std::memory_order_relaxed);
        trackBar[t].store(0, std::memory_order_relaxed);
        trackRms[t].store(0.0f, std::memory_order_relaxed);
    }

    // Build each engine's table set (same order the standalone processors use).
    // Every set is immutable and sample-rate independent, so the whole process
    // shares one build instead of one per instance (finding J5).
    wtTables_ = sharedFactoryTables();
    bassTables_ = wtTables_; // BL-1 hosts the same 6 WT-1 procedurals
    static const std::vector<TablePtr> sharedDrumTables = [] {
        std::vector<TablePtr> out;
        for (auto& g : generateDrumTables())
            out.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
        for (auto& t : sharedFactoryTables()) out.push_back(t);
        for (auto& g : generateSampledDrumTables())
            out.push_back(std::make_shared<const GeneratedTable>(std::move(g)));
        return out;
    }();
    drumTables_ = sharedDrumTables;

    initialSession_ = defaultSession();
    jassert(initialSession_.tracks.size() == (size_t)kTracks
            && initialSession_.tracks[0].machine == Machine::DR1
            && initialSession_.tracks[1].machine == Machine::BL1
            && initialSession_.tracks[2].machine == Machine::WT1
            && initialSession_.tracks[3].machine == Machine::WT1);
}

SeqAudioProcessor::~SeqAudioProcessor() {
    stopTimer();
    if (recorder_ && recorder_->isRecording()) {
        const bool isTemp = recordingIsTemp_;
        auto res = stopRecording();
        if (isTemp && res.file.existsAsFile())
            res.file.deleteFile();
    }
}

int SeqAudioProcessor::getNumPrograms() {
    return (int)factorySessionLibrary().size();
}

int SeqAudioProcessor::getCurrentProgram() {
    return juce::jmax(0, currentSessionPreset());
}

void SeqAudioProcessor::setCurrentProgram(int index) {
    applySessionPreset(index);
}

const juce::String SeqAudioProcessor::getProgramName(int index) {
    const auto& sessions = factorySessionLibrary();
    return index >= 0 && index < (int)sessions.size()
        ? juce::String(sessions[(size_t)index].name)
        : juce::String();
}

bool SeqAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const {
    auto s = layouts.getMainOutputChannelSet();
    return s == juce::AudioChannelSet::stereo() || s == juce::AudioChannelSet::mono();
}

// ---- patch application -----------------------------------------------------

std::vector<float> SeqAudioProcessor::computeTrackParams(int t, const PatchRef& patch) const {
    if (t == 0) {
        const auto& kits = factoryKits();
        int idx = patch.factory ? patch.index : 0;
        if (idx < 0 || idx >= (int)kits.size()) idx = 0;
        DrumParamArray a = applyKit(kits[(size_t)idx]);
        if (!patch.factory) {
            // SessionDoc v1 patches made before per-pad FX used top-level
            // fx.* keys. Broadcast those first; explicit pad<i>.fx.* values
            // in a newer mixed document then win in the normal overlay.
            for (const auto& [pid, value] : patch.params)
                if (const int field = legacyDrumFxField(pid); field >= 0)
                    for (int pad = 0; pad < DR_NPADS; ++pad)
                        a[(size_t)dpid(pad, field)] = value;
            overlayInline(a, patch.params, drumParamInfo());
        }
        return std::vector<float>(a.begin(), a.end());
    }
    if (t == 1) {
        const auto& bank = bassFactoryPatches();
        int idx = patch.factory ? patch.index : 0;
        if (idx < 0 || idx >= (int)bank.size()) idx = 0;
        BassParamArray a = applyBassPatch(bank[(size_t)idx]);
        if (!patch.factory) overlayInline(a, patch.params, bassParamInfo());
        return std::vector<float>(a.begin(), a.end());
    }
    const auto& bank = factoryPresets();
    int idx = patch.factory ? patch.index : 0;
    if (idx < 0 || idx >= (int)bank.size()) idx = 0;
    ParamArray a = applyPreset(bank[(size_t)idx]);
    if (!patch.factory) overlayInline(a, patch.params, paramInfo());
    return std::vector<float>(a.begin(), a.end());
}

void SeqAudioProcessor::loadTrackParams(int t, const std::vector<float>& v) {
    if (t == 0) {
        auto& p = drum_.params();
        for (int i = 0; i < DR_NUM_PARAMS && i < (int)v.size(); ++i)
            if (!drum_.holdAutomatedParam(i, v[(size_t)i])) p[(size_t)i] = v[(size_t)i];
    } else if (t == 1) {
        auto& p = bass_.params();
        for (int i = 0; i < BL_NUM_PARAMS && i < (int)v.size(); ++i)
            if (!bass_.holdAutomatedParam(i, v[(size_t)i])) p[(size_t)i] = v[(size_t)i];
        bassFx_.setParams(p);
    } else {
        auto& p = wt_[t - 2].params();
        for (int i = 0; i < NUM_PARAMS && i < (int)v.size(); ++i)
            if (!wt_[t - 2].holdAutomatedParam(i, v[(size_t)i])) p[(size_t)i] = v[(size_t)i];
        wtFx_[t - 2].setParams(p);
    }
}

void SeqAudioProcessor::applyTrackPatch(int t) {
    if (t < 0 || t >= kTracks || !conductor_) return;
    trackPatchRevision_[(size_t)t].fetch_add(1);
    // conductor_->session() is the runtime truth for patch swaps (setTrackPatch
    // writes there, not to initialSession_) — reading initialSession_ here
    // would re-apply whatever patch the track shipped with, not the one just
    // selected.
    Cmd c;
    c.k = Cmd::K::Patch;
    c.t = t;
    c.params = std::make_shared<std::vector<float>>(
        computeTrackParams(t, conductor_->session().tracks[(size_t)t].patch));
    pushCmd(std::move(c));
}

std::unordered_map<std::string, float> SeqAudioProcessor::trackParameterValues(int t) const {
    std::unordered_map<std::string, float> out;
    if (t < 0 || t >= kTracks || !conductor_) return out;
    const auto values = computeTrackParams(t, conductor_->session().tracks[(size_t)t].patch);
    auto addCatalog = [&](const auto& info) {
        out.reserve(info.size());
        for (const auto& d : info)
            if (d.id >= 0 && d.id < (int)values.size()) out.emplace(d.pid, values[(size_t)d.id]);
    };
    if (t == 0) addCatalog(drumParamInfo());
    else if (t == 1) addCatalog(bassParamInfo());
    else addCatalog(paramInfo());
    return out;
}

void SeqAudioProcessor::setTrackInlineParams(
    int t, const std::unordered_map<std::string, float>& values) {
    if (t < 0 || t >= kTracks || !conductor_) return;
    PatchRef patch;
    patch.factory = false;
    patch.index = conductor_->session().tracks[(size_t)t].patch.index;
    patch.params.insert(values.begin(), values.end());
    conductor_->setTrackPatch(t, std::move(patch));
    applyTrackPatch(t);
}

void SeqAudioProcessor::setTrackFactoryPatch(int t, int program) {
    if (t < 0 || t >= kTracks || !conductor_) return;
    conductor_->setTrackPatch(t, PatchRef { true, program, {} });
    applyTrackPatch(t);
}

fable::PatchRef SeqAudioProcessor::trackPatch(int t) const {
    if (t < 0 || t >= kTracks || !conductor_) return {};
    return conductor_->session().tracks[(size_t)t].patch;
}

void SeqAudioProcessor::setTrackPatchRef(int t, PatchRef patch) {
    if (t < 0 || t >= kTracks || !conductor_) return;
    conductor_->setTrackPatch(t, std::move(patch));
    applyTrackPatch(t);
}

std::vector<float> SeqAudioProcessor::patchParamValues(int t, const PatchRef& patch) const {
    if (t < 0 || t >= kTracks) return {};
    return computeTrackParams(t, patch);
}

const std::vector<fable::ParamInfo>& SeqAudioProcessor::trackParamCatalog(int t) const {
    static const std::vector<fable::ParamInfo> wt(fable::paramInfo().begin(), fable::paramInfo().end());
    if (t == 0) return fable::drumParamInfo();
    if (t == 1) return fable::bassParamInfo();
    return wt;
}

int SeqAudioProcessor::trackFactoryProgram(int t) const {
    if (t < 0 || t >= kTracks || !conductor_) return -1;
    const auto& patch = conductor_->session().tracks[(size_t)t].patch;
    return patch.factory ? patch.index : -1;
}

void SeqAudioProcessor::bumpSessionEpoch() {
    const juce::ScopedLock lock(sessionPresetCacheLock_);
    ++sessionEpoch_;
    presetMatchValid_ = false;
}

std::uint64_t SeqAudioProcessor::sessionContentRevision() const {
    const juce::ScopedLock lock(sessionPresetCacheLock_);
    const auto document = conductor_ ? conductor_->documentRevision() : 0;
    if (observedContentEpoch_ != sessionEpoch_ || observedContentRevision_ != document) {
        observedContentEpoch_ = sessionEpoch_;
        observedContentRevision_ = document;
        ++sessionContentRevision_;
    }
    return sessionContentRevision_;
}

std::uint64_t SeqAudioProcessor::sessionEditRevision() const {
    const juce::ScopedLock lock(sessionPresetCacheLock_);
    const auto document = conductor_ ? conductor_->editRevision() : 0;
    if (observedSessionEpoch_ != sessionEpoch_ || observedDocumentRevision_ != document) {
        observedSessionEpoch_ = sessionEpoch_;
        observedDocumentRevision_ = document;
        ++sessionEditRevision_;
    }
    return sessionEditRevision_;
}

int SeqAudioProcessor::currentSessionPreset() const {
    // CriticalSection is recursive: the revision getter shares this lock.
    const juce::ScopedLock lock(sessionPresetCacheLock_);
    const auto revision = sessionEditRevision();
    if (presetMatchValid_ && cachedPresetRevision_ == revision) return cachedSessionPreset_;
    ++presetMatchEvaluations_;
    const auto& session = conductor_ ? conductor_->session() : initialSession_;
    const auto current = fable::sessionToJson(session);
    // The factory library is immutable, so serialize it once. The header polls
    // this regularly; re-serializing every library session per tick cost a
    // whole CPU core once the authored bank carried full inline patches.
    static const std::vector<juce::String> libraryJson = [] {
        std::vector<juce::String> out;
        for (const auto& preset : factorySessionLibrary()) out.push_back(fable::sessionToJson(preset.session));
        return out;
    }();
    for (int i = 0; i < (int)libraryJson.size(); ++i) {
        if (current == libraryJson[(size_t)i]) {
            cachedSessionPreset_ = i;
            cachedPresetRevision_ = revision;
            presetMatchValid_ = true;
            return i;
        }
    }
    cachedSessionPreset_ = -1;
    cachedPresetRevision_ = revision;
    presetMatchValid_ = true;
    return -1;
}

void SeqAudioProcessor::applySessionPreset(int index) {
    const auto& library = factorySessionLibrary();
    if (index < 0 || index >= (int)library.size()) return;
    applySessionJson(fable::sessionToJson(library[(size_t)index].session));
}

bool SeqAudioProcessor::loadClipLibraryEntry(
    int scene, int track, const ClipLibraryEntry& entry, int transposeSemitones) {
    return conductor_ != nullptr
        && conductor_->loadLibraryClip(scene, track, entry, transposeSemitones);
}

bool SeqAudioProcessor::loadFactoryClip(
    int scene, int track, int libraryIndex, int transposeSemitones) {
    const auto& library = factoryClipLibrary();
    if (libraryIndex < 0 || libraryIndex >= (int)library.size()) return false;
    return loadClipLibraryEntry(scene, track, library[(size_t)libraryIndex],
                                transposeSemitones);
}

int SeqAudioProcessor::deviceNumTables(int t) const {
    if (t == 0) return (int)drumTables_.size();
    if (t == 1) return (int)bassTables_.size();
    return (t == 2 || t == 3) ? (int)wtTables_.size() : 0;
}

const GeneratedTable* SeqAudioProcessor::deviceTableAt(int t, int index) const {
    const std::vector<TablePtr>* tables = t == 0 ? &drumTables_ : t == 1 ? &bassTables_ : &wtTables_;
    return index >= 0 && index < (int)tables->size() ? (*tables)[(size_t)index].get() : nullptr;
}

juce::String SeqAudioProcessor::deviceTableName(int t, int index) const {
    if (auto* table = deviceTableAt(t, index)) return table->name;
    return {};
}

void SeqAudioProcessor::auditionDrum(int pad, float velocity) {
    Cmd c; c.k = Cmd::K::DrumTrigger; c.key = pad; c.gain = velocity; pushCmd(std::move(c));
}
void SeqAudioProcessor::selectDrumPad(int pad) {
    Cmd c; c.k = Cmd::K::DrumSelect; c.key = pad; pushCmd(std::move(c));
}
void SeqAudioProcessor::auditionBassOn(int semitone, float velocity) {
    Cmd c; c.k = Cmd::K::BassOn; c.key = semitone; c.gain = velocity; pushCmd(std::move(c));
}
void SeqAudioProcessor::auditionBassOff(int semitone) {
    Cmd c; c.k = Cmd::K::BassOff; c.key = semitone; pushCmd(std::move(c));
}
void SeqAudioProcessor::auditionWtOn(int track, int note, float velocity) {
    if (track < 2 || track > 3) return;
    Cmd c; c.k = Cmd::K::WtOn; c.t = track; c.key = note; c.gain = velocity; pushCmd(std::move(c));
}
void SeqAudioProcessor::auditionWtOff(int track, int note) {
    if (track < 2 || track > 3) return;
    Cmd c; c.k = Cmd::K::WtOff; c.t = track; c.key = note; pushCmd(std::move(c));
}

float SeqAudioProcessor::drumVizPosition(int oscillator) const {
    return oscillator == 0 ? drumVizA_.load(std::memory_order_relaxed) : drumVizB_.load(std::memory_order_relaxed);
}
float SeqAudioProcessor::wtVizPosition(int track, int oscillator) const {
    const int i = juce::jlimit(0, 1, track - 2);
    return oscillator == 0 ? wtVizA_[i].load(std::memory_order_relaxed) : wtVizB_[i].load(std::memory_order_relaxed);
}
int SeqAudioProcessor::wtVoiceCount(int track) const {
    return wtVoices_[juce::jlimit(0, 1, track - 2)].load(std::memory_order_relaxed);
}
float SeqAudioProcessor::liveAutomation(int track,const juce::String& id) const {
    const auto key=id.toStdString();
    if (track==0) return drumAutoTelemetry_.value(fable::drumIdFromString(key));
    if (track==1) return bassAutoTelemetry_.value(fable::bassIdFromString(key));
    return track==2 || track==3 ? wtAutoTelemetry_[(size_t)(track-2)].value(fable::idFromString(key))
        : std::numeric_limits<float>::quiet_NaN();
}

float SeqAudioProcessor::wtLiveFilterCut(int track, const juce::String& id) const {
    const int f = id == "filter.cutoff" ? 0 : id == "filter2.cutoff" ? 1 : -1;
    const float v = track < 2 || track > 3 || f < 0 ? -1.0f
        : wtLiveFilterCut_[(size_t)(track-2)][(size_t)f].load(std::memory_order_relaxed);
    return v > 0 ? v : std::numeric_limits<float>::quiet_NaN();
}

float SeqAudioProcessor::wtLiveMod(int track, int dest) const {
    const int i = juce::jlimit(0, 1, track - 2);
    if (dest <= 0 || dest >= fable::NUM_MOD_DESTS
        || !wtLiveModAny_[i].load(std::memory_order_relaxed))
        return std::numeric_limits<float>::quiet_NaN();
    return wtLiveMod_[(size_t)i][(size_t)dest].load(std::memory_order_relaxed);
}

std::vector<float> SeqAudioProcessor::debugTrackParams(int t) {
    if (t == 0) { auto& p = drum_.params(); return std::vector<float>(p.begin(), p.end()); }
    if (t == 1) { auto& p = bass_.params(); return std::vector<float>(p.begin(), p.end()); }
    auto& p = wt_[t - 2].params(); return std::vector<float>(p.begin(), p.end());
}

// ---- prepare ---------------------------------------------------------------

void SeqAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock) {
    const double sr = (std::isfinite(sampleRate) && sampleRate > 0.0) ? sampleRate : 48000.0;
    if (recorder_ && recorder_->isRecording() && preparedSampleRate_ > 0.0
        && std::abs(sr - preparedSampleRate_) > 1.0) {
        const bool isTemp = recordingIsTemp_;
        auto res = stopRecording();
        if (isTemp && res.file.existsAsFile())
            res.file.deleteFile();
    }
    agentOutputMeter_.prepare(sr, getMainBusNumOutputChannels());
    preparedSampleRate_ = sr;
    drum_.prepare(sr); drum_.enablePadFx(true);
    bass_.prepare(sr); bassFx_.prepare(sr);
    for (int i = 0; i < 2; ++i) { wt_[i].prepare(sr); wtFx_[i].prepare(sr); }

    drum_.setTables(drumTables_);
    bass_.setTables(bassTables_);
    for (int i = 0; i < 2; ++i) wt_[i].setTables(wtTables_);

    // Non-destructive re-prepare: preserve live Conductor playback, mute, solo,
    // trackVol, and scene state when prepareToPlay() is re-called (e.g. host
    // sample-rate or block-size change) instead of destroying conductor_.
    const SessionData& liveSession = conductor_ ? conductor_->session() : initialSession_;

    // Apply each track's patch directly (audio is not running yet).
    for (int t = 0; t < kTracks; ++t)
        loadTrackParams(t, computeTrackParams(t, liveSession.tracks[(size_t)t].patch));

    const int capacity = std::max(1, samplesPerBlock);
    trackBuf_.setSize(2, capacity);
    masterBuf_.setSize(2, capacity);
    drumAux_.setSize(2 * (DR_NBUSES - 1), capacity);
    masterBus_.prepare(sr, rawMaster_ ? rawMaster_->load(std::memory_order_relaxed) : 0.75f);
    for (auto& channel : keyRing_) channel.fill(0.0f);
    keyFrame_ = 0;
    keyBus_.setSize(fable::KEY_CHANNELS, capacity);
    keyBus_.clear();

    const std::array<int, kTracks> latencies {{ drum_.latencySamples(), bassFx_.latencySamples(),
                                              wtFx_[0].latencySamples(), wtFx_[1].latencySamples() }};
    const int longest = *std::max_element(latencies.begin(), latencies.end());
    for (int t = 0; t < kTracks; ++t) {
        trackDelaySamples_[(size_t)t] = longest - latencies[(size_t)t];
        for (auto& channel : trackDelay_[(size_t)t])
            channel.prepare(trackDelaySamples_[(size_t)t] + 1);
    }
    // Delay the dry pre-pad-FX kick key to match the aligned drum audio exactly.
    kickKeyDelaySamples_ = drum_.latencySamples() + trackDelaySamples_[0];
    kickKeyDelay_.prepare(kickKeyDelaySamples_ + 1);

    const int totalLatency = longest + masterBus_.latencySamples();
    setLatencySamples(totalLatency);
    for (auto& ch : bypassDelay_) ch.prepare(std::max(1, totalLatency + 1));
    bypassWet_.setTime(0.008, sr);
    bypassWet_.snap(1.0f);
    lastOutL_ = lastOutR_ = 0.0f;

    for (int t = 0; t < kTracks; ++t) {
        trackGain_[t].reset(sr, 0.015);
        trackGain_[t].setCurrentAndTargetValue(0.0f);
    }

    frame_ = 0;
    currentFrame.store(0.0, std::memory_order_relaxed);
    cmdFifo_.reset();
    ackFifo_.reset();
    audioGen_ = cmdGen_.load(std::memory_order_relaxed);
    drumAutoTelemetry_.clear(); bassAutoTelemetry_.clear();
    for (auto& telemetry : wtAutoTelemetry_) telemetry.clear();
    for (int t = 0; t < kTracks; ++t) {
        trackStep[t].store(-1, std::memory_order_relaxed);
        trackBar[t].store(0, std::memory_order_relaxed);
    }

    // Hosted mode on before any tempo/clip reaches the engines. Pass the
    // prepared block size so each ClipHost reserves event headroom for the
    // worst-case number of grid steps one chunk can span (Finding 3): the
    // processor renders each engine in chunks of at most samplesPerBlock, so
    // that is the largest quantum a ClipHost ever sees between drains.
    drum_.setHostClipMode(true, samplesPerBlock);
    bass_.setHostClipMode(true, samplesPerBlock);
    for (int i = 0; i < 2; ++i) wt_[i].setHostClipMode(true, samplesPerBlock);

    if (!conductor_) {
        conductor_ = std::make_unique<Conductor>(initialSession_, io_, sr);
        bumpSessionEpoch();
        conductor_->powerOn(); // anchor = 256; enqueues tempo + gain commands
    } else {
        conductor_->reprepare(sr); // preserves live playback/mute/solo/scene state
        bumpSessionEpoch();
    }

    // Also stamp the initial tempo directly (safe here — audio is not running).
    // startTransport() later re-anchors all devices together through the FIFO.
    const double a = conductor_->anchor(), sw = conductor_->swing(), bpm = conductor_->session().bpm;
    drum_.hostTempo(bpm, sw, a);
    bass_.hostTempo(bpm, sw, a);
    for (int i = 0; i < 2; ++i) wt_[i].hostTempo(bpm, sw, a);
    audioTempoReady_ = true;
    audioBpm_ = bpm; audioSwing_ = sw; audioTempoAnchor_ = a;
    trackOpen_.fill(false);

    lastSwing_ = rawSwing_->load(std::memory_order_relaxed);
    lastBpm_   = rawBpm_->load(std::memory_order_relaxed);
    for (int t = 0; t < kTracks; ++t) lastVol_[t] = rawVol_[t]->load(std::memory_order_relaxed);

    // Own the ack-drain/param-poll pump so it runs headless too (offline
    // bounce, no editor open) — see the class-doc threading note. Restarting
    // an already-running juce::Timer just reschedules it.
    startTimerHz(30);
}

void SeqAudioProcessor::reset() {
    drum_.panic();
    bass_.panic();
    for (auto& w : wt_) w.panic();
    bassFx_.reset();
    for (auto& fx : wtFx_) fx.reset();
    masterBus_.reset();
    for (auto& track : trackDelay_)
        for (auto& ch : track) ch.reset();
    kickKeyDelay_.reset();
    for (auto& ch : bypassDelay_) ch.reset();
    bypassWet_.snap(1.0f);
    lastOutL_ = lastOutR_ = 0.0f;
    for (auto& ch : keyRing_) ch.fill(0.0f);
    keyFrame_ = 0;
    if (keyBus_.getNumSamples() > 0) keyBus_.clear();
    for (auto& s : scopeRing_) s.store(0.0f, std::memory_order_relaxed);
    scopeWrite_.store(0, std::memory_order_release);
    for (int t = 0; t < kTracks; ++t) trackRms[t].store(0.0f, std::memory_order_relaxed);
    agentOutputMeter_.reset();
}

// ---- command FIFO ----------------------------------------------------------

void SeqAudioProcessor::pushCmd(Cmd&& c) {
    int s1, sz1, s2, sz2;
    cmdFifo_.prepareToWrite(1, s1, sz1, s2, sz2);
    // Overwriting the slot destroys the previous command's shared_ptr HERE, on
    // the message thread — the only place a clip byte vector is ever freed.
    if (sz1 > 0)      cmdSlots_[(size_t)s1] = std::move(c);
    else if (sz2 > 0) cmdSlots_[(size_t)s2] = std::move(c);
    cmdFifo_.finishedWrite(sz1 + sz2);
}

void SeqAudioProcessor::drainCmds() {
    int s1, sz1, s2, sz2;
    cmdFifo_.prepareToRead(cmdFifo_.getNumReady(), s1, sz1, s2, sz2);
    auto run = [&](int start, int count) {
        for (int i = 0; i < count; ++i) {
            const Cmd& c = cmdSlots_[(size_t)(start + i)]; // reference: no shared_ptr copy/free
            switch (c.k) {
                case Cmd::K::Clip: {
                    const uint8_t* d = c.bytes->data(); const int nb = (int)c.bytes->size();
                    switch (c.t) {
                        case 0: drum_.hostClip(d, nb, c.bars, c.at, c.tag, c.drumRhythm.get(), c.autoBank.get()); break;
                        case 1: bass_.hostClip(d, nb, c.bars, c.at, c.tag, c.arp, c.autoBank.get(), c.rhythm, c.scale); break;
                        default: wt_[c.t - 2].hostClip(d, nb, c.bars, c.at, c.tag, c.arp, c.autoBank.get(), c.rhythm, c.scale); break;
                    }
                } break;
                case Cmd::K::Stop:
                    switch (c.t) {
                        case 0: drum_.hostClipStop(c.at); break;
                        case 1: bass_.hostClipStop(c.at); break;
                        default: wt_[c.t - 2].hostClipStop(c.at); break;
                    }
                    break;
                case Cmd::K::Update: {
                    const uint8_t* d = c.bytes->data(); const int nb = (int)c.bytes->size();
                    switch (c.t) {
                        case 0: drum_.hostClipUpdate(d, nb, c.bars, c.drumRhythm.get(), c.autoBank.get()); break;
                        case 1: bass_.hostClipUpdate(d, nb, c.bars, c.arp, c.autoBank.get(), c.rhythm, c.scale); break;
                        default: wt_[c.t - 2].hostClipUpdate(d, nb, c.bars, c.arp, c.autoBank.get(), c.rhythm, c.scale); break;
                    }
                } break;
                case Cmd::K::Gain:
                    trackOpen_[(size_t)c.t] = c.open;
                    break;
                case Cmd::K::Tempo:
                    audioTempoReady_ = true;
                    audioBpm_ = c.bpm; audioSwing_ = c.swing; audioTempoAnchor_ = c.anchor;
                    drum_.hostTempo(audioBpm_, audioSwing_, audioTempoAnchor_);
                    bass_.hostTempo(audioBpm_, audioSwing_, audioTempoAnchor_);
                    for (int wtIndex = 0; wtIndex < 2; ++wtIndex)
                        wt_[wtIndex].hostTempo(audioBpm_, audioSwing_, audioTempoAnchor_);
                    break;
                case Cmd::K::Patch:
                    loadTrackParams(c.t, *c.params);
                    break;
                case Cmd::K::Reset:
                    // Ordered generation advance (see cmdGen_/audioGen_): every
                    // ack the audio thread stamps from here on carries the new
                    // generation. FIFO-ordered ahead of the swap's stops.
                    audioGen_ = c.gen;
                    break;
                case Cmd::K::DrumTrigger: drum_.trigger(c.key, c.gain); break;
                case Cmd::K::DrumSelect:  drum_.selectPad(c.key); break;
                case Cmd::K::BassOn:      bass_.keyOn(c.key, c.gain); break;
                case Cmd::K::BassOff:     bass_.keyOff(c.key); break;
                case Cmd::K::WtOn:        wt_[c.t - 2].noteOn(c.key, c.gain); break;
                case Cmd::K::WtOff:       wt_[c.t - 2].noteOff(c.key); break;
            }
        }
    };
    run(s1, sz1); run(s2, sz2);
    cmdFifo_.finishedRead(sz1 + sz2);
}

// ConductorIO -> command FIFO (all on the message thread).
void SeqAudioProcessor::IO::ioScheduleArpClip(int t, const fable::ClipData& clip, double at, int tag) {
    Cmd c; c.k = Cmd::K::Clip; c.t = t; c.bars = clip.bars; c.at = at; c.tag = tag;
    c.bytes = std::make_shared<std::vector<uint8_t>>(clip.bytes);
    if (clip.hasDrumRhythm) c.drumRhythm = std::make_shared<fable::DrumRhythm>(clip.drumRhythm);
    if (clip.hasArp) c.arp = fable::compileClipArp(clip.arp);
    c.scale = fable::compileClipScale(clip.hasArp, clip.arp);
    if (clip.hasSequenceRhythm) c.rhythm = clip.sequenceRhythm;
    if (clip.hasAutomation || !clip.automation.empty()) {
        auto bank = std::make_shared<fable::AutoBank>();
        fable::compileAutomation(*bank, clip.automation, clip.bars, clip.hasDrumRhythm ? &clip.drumRhythm : nullptr,
            p.conductor_->session().tracks[(size_t)t].machine);
        c.autoBank = std::move(bank);
    }
    p.pushCmd(std::move(c));
}
void SeqAudioProcessor::IO::ioUpdateArpClip(int t, const fable::ClipData& clip) {
    Cmd c; c.k = Cmd::K::Update; c.t = t; c.bars = clip.bars;
    c.bytes = std::make_shared<std::vector<uint8_t>>(clip.bytes);
    if (clip.hasDrumRhythm) c.drumRhythm = std::make_shared<fable::DrumRhythm>(clip.drumRhythm);
    if (clip.hasArp) c.arp = fable::compileClipArp(clip.arp);
    c.scale = fable::compileClipScale(clip.hasArp, clip.arp);
    if (clip.hasSequenceRhythm) c.rhythm = clip.sequenceRhythm;
    if (clip.hasAutomation || !clip.automation.empty()) {
        auto bank = std::make_shared<fable::AutoBank>();
        fable::compileAutomation(*bank, clip.automation, clip.bars, clip.hasDrumRhythm ? &clip.drumRhythm : nullptr,
            p.conductor_->session().tracks[(size_t)t].machine);
        c.autoBank = std::move(bank);
    }
    p.pushCmd(std::move(c));
}
void SeqAudioProcessor::IO::ioScheduleClip(int t, const std::vector<uint8_t>& bytes, int bars, double at, int tag) {
    Cmd c; c.k = Cmd::K::Clip; c.t = t; c.bars = bars; c.at = at; c.tag = tag;
    c.bytes = std::make_shared<std::vector<uint8_t>>(bytes);
    p.pushCmd(std::move(c));
}
void SeqAudioProcessor::IO::ioScheduleStop(int t, double at) {
    Cmd c; c.k = Cmd::K::Stop; c.t = t; c.at = at; p.pushCmd(std::move(c));
}
void SeqAudioProcessor::IO::ioUpdateClip(int t, const std::vector<uint8_t>& bytes, int bars) {
    Cmd c; c.k = Cmd::K::Update; c.t = t; c.bars = bars;
    c.bytes = std::make_shared<std::vector<uint8_t>>(bytes);
    p.pushCmd(std::move(c));
}
void SeqAudioProcessor::IO::ioSetTrackGain(int t, float gain, bool open) {
    Cmd c; c.k = Cmd::K::Gain; c.t = t; c.gain = gain; c.open = open; p.pushCmd(std::move(c));
}
void SeqAudioProcessor::IO::ioSendTempo(double bpm, double swing, double anchor) {
    Cmd c; c.k = Cmd::K::Tempo; c.bpm = bpm; c.swing = swing; c.anchor = anchor; p.pushCmd(std::move(c));
}

// ---- acks ------------------------------------------------------------------

void SeqAudioProcessor::pushAck(int t, const HostEvent& ev, uint32_t gen) {
    // During offline renders running on the message thread, the 30 Hz timer
    // cannot fire; drain synchronously if the FIFO fills so acks are never lost.
    if (ackFifo_.getFreeSpace() == 0 && isNonRealtime()) {
        if (auto* mm = juce::MessageManager::getInstanceWithoutCreating();
            mm != nullptr && mm->isThisTheMessageThread()) {
            drainAcks();
        }
    }
    int s1, sz1, s2, sz2;
    ackFifo_.prepareToWrite(1, s1, sz1, s2, sz2);
    if (sz1 > 0)      ackSlots_[(size_t)s1] = { t, ev, gen };
    else if (sz2 > 0) ackSlots_[(size_t)s2] = { t, ev, gen };
    ackFifo_.finishedWrite(sz1 + sz2);
}

void SeqAudioProcessor::drainAcks() {
    const uint32_t cur = cmdGen_.load(std::memory_order_relaxed);
    while (ackFifo_.getNumReady() > 0) {
        int s1, sz1, s2, sz2;
        ackFifo_.prepareToRead(ackFifo_.getNumReady(), s1, sz1, s2, sz2);
        auto run = [&](int start, int count) {
            for (int i = 0; i < count; ++i) {
                const Ack& a = ackSlots_[(size_t)(start + i)];
                if (!conductor_) continue;
                // Drop acks stamped before the conductor was last replaced — they
                // target a session that no longer exists (see cmdGen_).
                if (a.gen != cur) continue;
                if (a.ev.t == HostEvent::T::Start) {
                    conductor_->onClipStart(a.t, a.ev.tag);
                } else if (a.ev.t == HostEvent::T::Stop) {
                    conductor_->onClipStop(a.t);
                    trackStep[a.t].store(-1, std::memory_order_relaxed);
                    trackBar[a.t].store(0, std::memory_order_relaxed);
                }
            }
        };
        run(s1, sz1); run(s2, sz2);
        ackFifo_.finishedRead(sz1 + sz2);
    }

    pollSessionParams();
}

// The editor timer's musical params -> conductor (all decisions stay in one
// place). Change-detected so we never fight the conductor's own updates.
void SeqAudioProcessor::pollSessionParams() {
    if (!conductor_) return;
    if (hostSynced_.load(std::memory_order_relaxed)) {
        const bool hostPlay = hostPlaying_.load(std::memory_order_relaxed);
        const double hostBpm = hostBpm_.load(std::memory_order_relaxed);
        if (hostBpm >= 20.0 && hostBpm <= 300.0) {
            const double clamped = std::clamp(hostBpm, 60.0, 200.0);
            if (std::abs(clamped - conductor_->session().bpm) > 1.0e-4) {
                const double now = currentFrame.load(std::memory_order_relaxed);
                double anchor = now + 256.0;
                if (hostPlay && hostHasPpq_.load(std::memory_order_relaxed) && preparedSampleRate_ > 0.0) {
                    const double ppq = hostPpq_.load(std::memory_order_relaxed);
                    anchor = now - ppq * (60.0 / clamped) * preparedSampleRate_;
                }
                conductor_->syncHostTempo(clamped, anchor);
                lastBpm_ = (float)clamped;
            }
        }
        if (hostPlay && !lastHostPlaying_) {
            if (!conductor_->playing()) conductor_->startTransport();
        } else if (!hostPlay && lastHostPlaying_) {
            if (conductor_->playing()) conductor_->stopTransport();
        }
        lastHostPlaying_ = hostPlay;
    } else {
        lastHostPlaying_ = false;
    }

    float sw = rawSwing_->load(std::memory_order_relaxed);
    if (std::isunordered(sw, lastSwing_) || std::islessgreater(sw, lastSwing_)) { lastSwing_ = sw; conductor_->setSwing(sw); }
    float bpm = rawBpm_->load(std::memory_order_relaxed);
    if (std::isunordered(bpm, lastBpm_) || std::islessgreater(bpm, lastBpm_)) {
        // The conductor is the sole owner of launch timing. While a clip is
        // live or queued it rejects tempo changes; leave lastBpm_ unchanged so
        // the request is retried after playback stops instead of letting the
        // audio thread create a second, conflicting clock.
        if (conductor_->setBpm(bpm)) lastBpm_ = bpm;
    }
    for (int t = 0; t < kTracks; ++t) {
        float v = rawVol_[t]->load(std::memory_order_relaxed);
        if (std::isunordered(v, lastVol_[t]) || std::islessgreater(v, lastVol_[t])) {
            lastVol_[t] = v; conductor_->setTrackVol(t, v);
        }
    }
}

SeqAudioProcessor::MusicalParams SeqAudioProcessor::snapshotMusicalParams() const {
    MusicalParams values;
    auto finiteOr = [](const std::atomic<float>* raw, float fallback) {
        const float value = raw ? raw->load(std::memory_order_relaxed) : fallback;
        return std::isfinite(value) ? value : fallback;
    };
    values.master = finiteOr(rawMaster_, 0.75f);
    values.swing = finiteOr(rawSwing_, 0.0f);
    values.bpm = finiteOr(rawBpm_, 122.0f);
    for (int t = 0; t < kTracks; ++t)
        values.vol[(size_t)t] = finiteOr(rawVol_[t], 0.75f);
    return values;
}

void SeqAudioProcessor::applyMusicalParams(const MusicalParams& values) {
    const double bpm = juce::jlimit(60.0, 200.0, (double)values.bpm);
    const double swing = juce::jlimit(0.0, 1.0, (double)values.swing);
    // After initialization, tempo is changed only by the Conductor's Tempo
    // command. The message-thread launcher may reject a live/queued BPM edit;
    // applying the raw parameter here would create a second clock anyway.
    if (!audioTempoReady_) {
        audioTempoReady_ = true;
        audioBpm_ = bpm; audioSwing_ = swing;
    }

    masterGain_.setTargetValue(juce::jlimit(0.0f, 1.0f, values.master));
    for (int t = 0; t < kTracks; ++t) {
        const float fader = juce::jlimit(0.0f, 1.0f, values.vol[(size_t)t]);
        trackGain_[t].setTargetValue(trackOpen_[(size_t)t]
            ? fable::Conductor::gainCurve(fader) : 0.0f);
    }
}

// ---- render helpers --------------------------------------------------------

void SeqAudioProcessor::renderDrum(float* L, float* R, int n) {
    drum_.hostSetFrame(frame_);
    float* outs[DR_NBUSES][2];
    outs[0][0] = L; outs[0][1] = R;
    for (int b = 1; b < DR_NBUSES; ++b) {
        outs[b][0] = drumAux_.getWritePointer(2 * (b - 1));
        outs[b][1] = drumAux_.getWritePointer(2 * (b - 1) + 1);
    }
    drum_.setKickKeyOutput(keyBus_.getWritePointer(fable::KICK_CHANNEL));
    if (deviceKeys_) {
        const float* keys[fable::KEY_CHANNELS];
        for (int c = 0; c < fable::KEY_CHANNELS; ++c) keys[c] = deviceKey_[(size_t)c].data();
        drum_.setSidechainInput(keys);
    }
    drum_.render(outs, n);         // zero-fills all buses, pads accumulate
    // Hosted DR-1 has one stereo track: fold every processed output into it.
    // Unity summing preserves MAIN-only levels and the track/master safety
    // stages provide the final headroom contract.
    for (int b = 1; b < DR_NBUSES; ++b) {
        const float* auxL = drumAux_.getReadPointer(2 * (b - 1));
        const float* auxR = drumAux_.getReadPointer(2 * (b - 1) + 1);
        for (int i = 0; i < n; ++i) {
            L[i] += auxL[i];
            R[i] += auxR[i];
        }
    }
    drumVizA_.store(drum_.vizA, std::memory_order_relaxed);
    drumVizB_.store(drum_.vizB, std::memory_order_relaxed);
    for (int p=0;p<fable::DR_NPADS;++p) {
        liveDrumFilter_[(size_t)p][0].store(drum_.vizCut[(size_t)p],std::memory_order_relaxed);
        liveDrumFilter_[(size_t)p][1].store(drum_.vizRes[(size_t)p],std::memory_order_relaxed);
    }
    drumVizEnv_.store(drum_.vizEnv, std::memory_order_relaxed);
    for (int i = 0; i < 16; ++i) drumLanePositions_[(size_t)i].store(drum_.lanePosition(i) + 1, std::memory_order_relaxed);
    drumHitFlags_.fetch_or(drum_.consumeHits(), std::memory_order_relaxed);
}

void SeqAudioProcessor::renderBass(float* L, float* R, int n) {
    bass_.hostSetFrame(frame_);
    bass_.render(L, R, n);
    bassVizPos_.store(bass_.vizPos, std::memory_order_relaxed);
    bassVizCut_.store(bass_.vizCut, std::memory_order_relaxed);
    bassVizSemi_.store(bass_.vizSemi, std::memory_order_relaxed);
    if (bass_.takeAutomationFxDirty()) bassFx_.setParams(bass_.params());
    bassFx_.process(L, R, n, deviceKey(bassFx_.keyChannel()));
}

void SeqAudioProcessor::renderWt(int i, float* L, float* R, int n) {
    wt_[i].hostSetFrame(frame_);
    wt_[i].render(L, R, n);
    wtVizA_[i].store((float)wt_[i].vizA, std::memory_order_relaxed);
    wtVizB_[i].store((float)wt_[i].vizB, std::memory_order_relaxed);
    for (int f=0;f<2;++f) wtLiveFilterCut_[(size_t)i][(size_t)f].store((float)wt_[i].vizCut[f],std::memory_order_relaxed);
    wtVoices_[i].store(wt_[i].vizActive, std::memory_order_relaxed);
    // Live per-destination route sums for the hosted WT-1 knob dots.
    for (int d = 1; d < fable::NUM_MOD_DESTS; ++d)
        wtLiveMod_[(size_t)i][(size_t)d].store((float)wt_[i].vizMod[d], std::memory_order_relaxed);
    wtLiveModAny_[i].store(wt_[i].vizModAny, std::memory_order_relaxed);
    if (wt_[i].takeAutomationFxDirty()) wtFx_[i].setParams(wt_[i].params());
    wtFx_[i].setMod(wt_[i].fxMod()); // routes to the FX destinations
    if (audioTempoReady_ && preparedSampleRate_ > 0) {
        // LAB stages lock to the session clock; the echo keeps its patch tempo.
        wtFx_[i].setLabTempo(audioBpm_);
        wtFx_[i].setTransport((frame_ - audioTempoAnchor_) / preparedSampleRate_ * audioBpm_ / 60.0, true);
    }
    wtFx_[i].process(L, R, n, deviceKey(wtFx_[i].keyChannel()));
}

// The key bus kKeyDelay frames before this chunk (web rig: one quantum late).
// Only called with n <= kKeyDelay, so every frame read is already written.
void SeqAudioProcessor::readDeviceKeys(int n) {
    jassert(n <= kKeyDelay);
    for (int ch = 0; ch < fable::KEY_CHANNELS; ++ch)
        for (int i = 0; i < n; ++i)
            deviceKey_[(size_t)ch][(size_t)i] = keyRing_[(size_t)ch][(size_t)(
                (keyFrame_ + (uint64_t)(kKeyRing - kKeyDelay + i)) & (uint64_t)(kKeyRing - 1))];
}

const fable::DetectorTrace& SeqAudioProcessor::compTrace(int track, int pad) const {
    switch (track) {
        case 0: return drum_.compTrace(pad, 0);
        case 1: return bassFx_.compTrace();
        case 2: case 3: return wtFx_[track - 2].compTrace();
        default: return masterFx_.comp.trace();
    }
}

int SeqAudioProcessor::takeEvents(int t, HostEvent* out, int max) {
    switch (t) {
        case 0: return drum_.takeHostEvents(out, max);
        case 1: return bass_.takeHostEvents(out, max);
        default: return wt_[t - 2].takeHostEvents(out, max);
    }
}

// ---- audio -----------------------------------------------------------------

void SeqAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) {
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    const int numCh = buffer.getNumChannels();
    if (n <= 0 || numCh <= 0) return;

    for (int ch = 2; ch < numCh; ++ch)
        buffer.clear(ch, 0, n);

    if (trackBuf_.getNumSamples() <= 0 || masterBuf_.getNumSamples() <= 0) {
        buffer.clear();
        return;
    }

    // Optional DAW AudioPlayHead sync (no-op in standalone / tests where playhead is null).
    bool hostSynced = false;
    bool hostPlaying = false;
    double hostBpm = 0.0;
    double hostPpq = 0.0;
    bool hostHasPpq = false;
    if (auto* ph = getPlayHead()) {
        if (auto pos = ph->getPosition()) {
            if (auto b = pos->getBpm(); b && std::isfinite(*b) && *b >= 20.0 && *b <= 300.0) {
                hostBpm = *b;
                hostSynced = true;
            }
            hostPlaying = pos->getIsPlaying();
            if (auto q = pos->getPpqPosition(); q && std::isfinite(*q)) {
                hostPpq = *q;
                hostHasPpq = true;
            }
        }
    }
    hostSynced_.store(hostSynced, std::memory_order_relaxed);
    hostPlaying_.store(hostPlaying, std::memory_order_relaxed);
    hostBpm_.store(hostBpm, std::memory_order_relaxed);
    hostPpq_.store(hostPpq, std::memory_order_relaxed);
    hostHasPpq_.store(hostHasPpq, std::memory_order_relaxed);

    drainCmds();
    applyMusicalParams(snapshotMusicalParams());

    if (hostSynced && preparedSampleRate_ > 0.0) {
        const double clampedBpm = std::clamp(hostBpm, 60.0, 200.0);
        double anchor = audioTempoAnchor_;
        if (hostPlaying && hostHasPpq)
            anchor = frame_ - hostPpq * (60.0 / clampedBpm) * preparedSampleRate_;
        if (!audioTempoReady_ || std::abs(clampedBpm - audioBpm_) > 1.0e-4
            || (hostPlaying && hostHasPpq && std::abs(anchor - audioTempoAnchor_) > 2.0)) {
            audioTempoReady_ = true;
            audioBpm_ = clampedBpm;
            audioTempoAnchor_ = anchor;
            drum_.hostTempo(audioBpm_, audioSwing_, audioTempoAnchor_);
            bass_.hostTempo(audioBpm_, audioSwing_, audioTempoAnchor_);
            for (int wtIndex = 0; wtIndex < 2; ++wtIndex)
                wt_[wtIndex].hostTempo(audioBpm_, audioSwing_, audioTempoAnchor_);
        }
    }

    std::array<float, fable::MASTER_FX_PARAMS> masterFxValues {};
    for (size_t i = 0; i < masterFxValues.size(); ++i)
        masterFxValues[i] = rawMasterFx_[i] ? rawMasterFx_[i]->load(std::memory_order_relaxed)
                                            : fable::masterFxParamInfo()[i].def;
    masterFx_.setParams(masterFxValues);

    float* outL = buffer.getWritePointer(0);
    const bool stereo = numCh > 1;
    float* outR = stereo ? buffer.getWritePointer(1) : outL;
    for (int i = 0; i < n; ++i) { outL[i] = 0.0f; if (stereo) outR[i] = 0.0f; }

    // The scratch buffers are sized to the prepared block once in
    // prepareToPlay; a host that hands us a larger buffer is processed in
    // sub-blocks of at most that size, so nothing here ever setSize()s (which
    // would allocate) on the audio thread. drainCmds runs once up top; each
    // engine renders per chunk from its own chunk-start frame; the shared
    // currentFrame is published once for the whole block, as before.
    const bool automation = drum_.hasClipAutomation() || bass_.hasClipAutomation() || wt_[0].hasClipAutomation() || wt_[1].hasClipAutomation();
    // A device keyed by the key bus reads it kKeyDelay frames late, so its
    // chunks may not exceed that delay (see keyRing_).
    const bool deviceKeys = drum_.wantsSidechainInput() || bassFx_.keyChannel() >= 0
        || wtFx_[0].keyChannel() >= 0 || wtFx_[1].keyChannel() >= 0;
    const int cap = std::max(1, automation || deviceKeys ? std::min(deviceKeys ? kKeyDelay : 128, trackBuf_.getNumSamples())
                                                         : trackBuf_.getNumSamples());
    const double base = frame_;
    // Stamp acks with audioGen_, advanced only by an ordered K::Reset command in
    // drainCmds above — NOT a fresh cmdGen_.load(), which would race a
    // concurrent applySessionJson bump and mis-stamp this block's old-session
    // events with the new generation (see cmdGen_/audioGen_ in the header).
    const uint32_t gen = audioGen_;
    const int scopeW = scopeWrite_.load(std::memory_order_relaxed);
    const int bypassLat = getLatencySamples();
    bypassWet_.target = 1.0f;

    float* tl = trackBuf_.getWritePointer(0);
    float* tr = trackBuf_.getWritePointer(1);
    double trackSumSq[kTracks] = { 0.0, 0.0, 0.0, 0.0 };

    for (int off = 0; off < n; off += cap) {
        const int c = std::min(cap, n - off);
        frame_ = base + off;                         // engines render this chunk from here
        masterBuf_.clear(0, c);
        float* oL = masterBuf_.getWritePointer(0);
        float* oR = masterBuf_.getWritePointer(1);

        deviceKeys_ = deviceKeys;
        if (deviceKeys) readDeviceKeys(c);
        float* kick = keyBus_.getWritePointer(fable::KICK_CHANNEL);
        for (int t = 0; t < kTracks; ++t) {
            switch (t) {
                case 0: renderDrum(tl, tr, c); break;
                case 1: renderBass(tl, tr, c); break;
                default: renderWt(t - 2, tl, tr, c); break;
            }
            alignTrack(t, tl, tr, c);
            // Delay the pre-pad-FX dry kick key to phase-align with the aligned drum track.
            if (t == 0 && kickKeyDelaySamples_ > 0) {
                for (int i = 0; i < c; ++i) {
                    const float dk = kickKeyDelay_.read(kickKeyDelaySamples_);
                    kickKeyDelay_.write(kick[i]);
                    kick[i] = dk;
                }
            }
            double sumSq = 0.0;
            float* key = keyBus_.getWritePointer(t);
            for (int i = 0; i < c; ++i) {
                const float g = trackGain_[t].getNextValue();
                const float l = tl[i] * g, r = tr[i] * g;
                oL[i] += l; oR[i] += r;
                sumSq += (double)l * l + (double)r * r;
                tl[i] = l; tr[i] = r;
                key[i] = 0.5f * (l + r);
                // The kick key follows the drum fader and mute like the others.
                if (t == 0) kick[i] *= g;
            }
            taps_->track[(size_t)t].write(tl, tr, c);
            trackSumSq[t] += sumSq;
        }
        taps_->masterIn.write(oL, oR, c);
        for (int ch = 0; ch < fable::KEY_CHANNELS; ++ch) {
            const float* key = keyBus_.getReadPointer(ch);
            auto& history = keyRing_[(size_t)ch];
            for (int i = 0; i < c; ++i)
                history[(size_t)((keyFrame_ + (uint64_t)i) & (uint64_t)(kKeyRing - 1))] = key[i];
        }
        keyFrame_ += (uint64_t)c;

        // Preserve stereo through all master FX and linked limiting. Averaging
        // these bounded channels also bounds mono without changing FX behavior.
        processMaster(oL, oR, c, masterFx_.keyChannel >= 0 ? keyBus_.getReadPointer(masterFx_.keyChannel) : nullptr);
        taps_->masterOut.write(oL, oR, c);
        for (int i = 0; i < c; ++i) {
            float l = oL[i], r = oR[i];
            if (bypassWet_.cur < 1.0f - 1.0e-6f) {
                const float dryL = bypassLat > 0 ? bypassDelay_[0].read(bypassLat) : 0.0f;
                const float dryR = bypassLat > 0 ? bypassDelay_[1].read(bypassLat) : 0.0f;
                if (bypassLat > 0) {
                    bypassDelay_[0].write(0.0f);
                    bypassDelay_[1].write(0.0f);
                }
                const float w = bypassWet_.next();
                l = dryL + w * (l - dryL);
                r = dryR + w * (r - dryR);
                if (w >= 1.0f - 1.0e-6f) bypassWet_.snap(1.0f);
            }
            oL[i] = l;
            oR[i] = r;
            lastOutL_ = l;
            lastOutR_ = r;
            outL[off + i] = stereo ? l : 0.5f * (l + r);
            if (stereo) outR[off + i] = r;
            scopeRing_[(size_t)((scopeW + off + i) & (kScopeSize - 1))].store(0.5f * (l + r), std::memory_order_relaxed);
        }
        if (recorder_) recorder_->push(oL, oR, c);

        // Drain each engine's host events for this chunk: Pos updates the
        // step/bar readouts; Start/Stop become acks the conductor consumes via
        // drainAcks(), stamped with this block's command generation.
        // Drain losslessly: one prepared chunk can emit more host events than
        // the local buffer holds (offline render spanning many grid steps), and
        // takeEvents now keeps the remainder, so loop until it returns 0
        // (Finding 3). No allocation — evs is fixed and takeEvents erases in
        // place.
        HostEvent evs[64];
        for (int t = 0; t < kTracks; ++t) {
            int m;
            while ((m = takeEvents(t, evs, 64)) > 0) {
                for (int k = 0; k < m; ++k) {
                    if (evs[k].t == HostEvent::T::Pos) {
                        trackStep[t].store(evs[k].step, std::memory_order_relaxed);
                        trackBar[t].store(evs[k].bar, std::memory_order_relaxed);
                    } else {
                        pushAck(t, evs[k], gen);
                    }
                }
            }
        }
    }

    drumAutoTelemetry_.publish(drum_); bassAutoTelemetry_.publish(bass_);
    for (int i=0;i<2;++i) wtAutoTelemetry_[(size_t)i].publish(wt_[i]);

    for (int t = 0; t < kTracks; ++t)
        trackRms[t].store((float)std::sqrt(trackSumSq[t] / (2.0 * (double)n)), std::memory_order_relaxed);
    scopeWrite_.store(scopeW + n, std::memory_order_release);

    // Advance the shared timebase. currentFrame is published as elapsed frames
    // (= the next block's start frame) so a launch issued between blocks and the
    // block that consumes it agree on the reference frame.
    frame_ = base + n;
    currentFrame.store(frame_, std::memory_order_relaxed);
    // Fixed-window measurement of the actual final output. No allocation or locking.
    const float* meterChannels[2] { outL, stereo ? outR : nullptr };
    agentOutputMeter_.process(meterChannels, stereo ? 2 : 1, n);

    if (isNonRealtime() && ackFifo_.getNumReady() > 0) {
        if (auto* mm = juce::MessageManager::getInstanceWithoutCreating();
            mm != nullptr && mm->isThisTheMessageThread()) {
            drainAcks();
        }
    }
}

void SeqAudioProcessor::processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) {
    juce::ScopedNoDenormals noDenormals;
    const int n = buffer.getNumSamples();
    const int numCh = buffer.getNumChannels();
    if (n <= 0 || numCh <= 0) return;

    for (int ch = 2; ch < numCh; ++ch)
        buffer.clear(ch, 0, n);

    const bool stereo = numCh > 1;
    float* outL = buffer.getWritePointer(0);
    float* outR = stereo ? buffer.getWritePointer(1) : outL;
    const int lat = getLatencySamples();
    const bool hasDelay = lat > 0 && trackBuf_.getNumSamples() > 0;
    bypassWet_.target = 0.0f;

    for (int i = 0; i < n; ++i) {
        const float inL = outL[i];
        const float inR = stereo ? outR[i] : inL;
        float dryL = inL, dryR = inR;
        if (hasDelay) {
            dryL = bypassDelay_[0].read(lat);
            dryR = bypassDelay_[1].read(lat);
            bypassDelay_[0].write(inL);
            bypassDelay_[1].write(inR);
        }
        if (bypassWet_.cur > 1.0e-6f) {
            const float w = bypassWet_.next();
            const float l = dryL + w * (lastOutL_ - dryL);
            const float r = dryR + w * (lastOutR_ - dryR);
            outL[i] = stereo ? l : 0.5f * (l + r);
            if (stereo) outR[i] = r;
            if (w <= 1.0e-6f) {
                bypassWet_.snap(0.0f);
                lastOutL_ = lastOutR_ = 0.0f;
            }
        } else {
            outL[i] = stereo ? dryL : 0.5f * (dryL + dryR);
            if (stereo) outR[i] = dryR;
        }
    }
    if (recorder_) recorder_->push(outL, stereo ? outR : outL, n);
}

bool SeqAudioProcessor::startRecording(const juce::File& targetFile) {
    if (!recorder_) return false;
    const double sr = preparedSampleRate_ > 0.0
        ? preparedSampleRate_
        : (getSampleRate() > 0.0 ? getSampleRate() : 48000.0);
    recordingIsTemp_ = false;
    return recorder_->start(targetFile, sr);
}

bool SeqAudioProcessor::startTempRecording() {
    if (!recorder_) return false;
    const auto tempDir = juce::File::getSpecialLocation(juce::File::tempDirectory);
    const auto stamp = juce::String(juce::Time::currentTimeMillis());
    const auto tempFile = tempDir.getChildFile("fableseq-rec-" + stamp + ".wav");
    if (!startRecording(tempFile)) return false;
    recordingIsTemp_ = true;
    return true;
}

fable::seq::AudioRecorder::Result SeqAudioProcessor::stopRecording() {
    recordingIsTemp_ = false;
    if (!recorder_) return {};
    return recorder_->stop();
}

juce::String SeqAudioProcessor::suggestedRecordingFilename() const {
    const auto& sess = conductor_ ? conductor_->session() : initialSession_;
    juce::String raw = juce::String(sess.name).trim();
    juce::String clean;
    for (int i = 0; i < raw.length(); ++i) {
        const auto ch = raw[i];
        if (juce::CharacterFunctions::isLetterOrDigit(ch))
            clean += ch;
        else if (ch == ' ' || ch == '-' || ch == '_') {
            if (clean.isNotEmpty() && clean.getLastCharacter() != '_')
                clean += '_';
        }
    }
    clean = clean.trimCharactersAtEnd("_");
    if (clean.isEmpty()) clean = "SQ-4_Jam";
    const auto now = juce::Time::getCurrentTime();
    return clean + "_" + now.formatted("%Y-%m-%d_%H-%M-%S") + ".wav";
}

float SeqAudioProcessor::readScope(float* dest, int n) const {
    if (!dest || n <= 0) return 0.0f;
    const int w = scopeWrite_.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        dest[i] = scopeRing_[(size_t)((w - n + i) & (kScopeSize - 1))].load(std::memory_order_relaxed);
    return 0.0f;
}

// ---- state -----------------------------------------------------------------

void SeqAudioProcessor::getStateInformation(juce::MemoryBlock& destData) {
    auto state = apvts.copyState();
    if (!state.isValid()) return;
    // SQ4STATE wraps the parameter tree + the session (web SessionDoc v:1 JSON).
    juce::ValueTree root("SQ4STATE");
    root.setProperty("schemaVersion", 1, nullptr);
    root.appendChild(state, nullptr);
    juce::ValueTree sess("SESSION");
    sess.setProperty("doc", currentSessionJson(), nullptr);
    root.appendChild(sess, nullptr);
    if (auto xml = root.createXml()) copyXmlToBinary(*xml, destData);
}

void SeqAudioProcessor::setStateInformation(const void* data, int sizeInBytes) {
    agentStateGeneration_.fetch_add(1);
    auto xml = getXmlFromBinary(data, sizeInBytes);
    if (!xml) return; // garbage -> keep current session/params

    juce::ValueTree params, sess;
    if (xml->hasTagName("SQ4STATE")) {
        auto root = juce::ValueTree::fromXml(*xml);
        const int schemaVersion = (int)root.getProperty("schemaVersion", 0);
        (void)schemaVersion;
        params = root.getChildWithName(apvts.state.getType());
        sess   = root.getChildWithName("SESSION");
    } else if (xml->hasTagName(apvts.state.getType())) {
        params = juce::ValueTree::fromXml(*xml); // legacy: bare parameter tree
    }

    // Restore and sanitize APVTS parameters BEFORE restoring SESSION so master
    // and FX params load cleanly while SESSION remains authoritative for the
    // musical document and Conductor baselines (lastBpm_/lastSwing_/lastVol_).
    if (params.isValid()) {
        for (int i = 0; i < params.getNumChildren(); ++i) {
            auto child = params.getChild(i);
            const auto id = child.getProperty("id").toString();
            if (id.isEmpty()) continue;
            auto* rp = dynamic_cast<juce::RangedAudioParameter*>(apvts.getParameter(id));
            if (!rp) continue;
            const auto rawVar = child.getProperty("value");
            if (rawVar.isVoid()) continue;
            const double v = (double)rawVar;
            const auto range = rp->getNormalisableRange();
            float clamped = std::isfinite(v)
                ? juce::jlimit(range.start, range.end, (float)v)
                : rp->convertFrom0to1(rp->getDefaultValue());
            if (range.interval > 0.0f) clamped = range.snapToLegalValue(clamped);
            child.setProperty("value", clamped, nullptr);
        }
        apvts.replaceState(params);
    }

    // Restore the session (tolerant: a bad doc keeps the current one).
    // Pass withMaster=false when APVTS state was restored above so master
    // volume/FX from PARAMS survive round-tripping while SESSION restores the
    // musical document and Conductor baselines (lastBpm_/lastSwing_/lastVol_).
    if (sess.isValid()) {
        if (restoreSessionJson(sess.getProperty("doc", "").toString(), !params.isValid()))
            history_.clear();
    } else if (params.isValid() && conductor_) {
        pollSessionParams();
    }
}

// ---- editor ----------------------------------------------------------------

juce::AudioProcessorEditor* SeqAudioProcessor::createEditor() {
    return new SeqEditor(*this);
}

// ---- session import/export (message thread) --------------------------------

bool SeqAudioProcessor::applySessionJson(const juce::String& json) {
    if (!restoreSessionJson(json, true)) return false;
    // An external load replaced the document wholesale — old edit snapshots
    // would restore a different session, so drop them (editing-concept:
    // history cleared on session load / preset apply, both of which funnel
    // through here).
    history_.clear();
    return true;
}

bool SeqAudioProcessor::undo() {
    auto snap = history_.undo(currentSessionJson());
    if (!snap) return false;
    return restoreSessionJson(*snap);
}

bool SeqAudioProcessor::redo() {
    auto snap = history_.redo(currentSessionJson());
    if (!snap) return false;
    return restoreSessionJson(*snap);
}

bool SeqAudioProcessor::restoreSessionJson(const juce::String& json, bool withMaster) {
    SessionData restored;
    if (!fable::sessionFromJson(json, restored)) return false;
    if (!sqLayoutMatches(restored)) return false; // reject: not the fixed {DR1,BL1,WT1,WT1} rig
    // A load while the transport rolls keeps the sequence running: capture each
    // track's live (or pending) scene before the swap, then relaunch those
    // cells on the rebuilt conductor. Covers preset switches, LOAD and
    // undo/redo alike — a session swap should never stop the music.
    const bool wasPlaying = conductor_ && conductor_->playing();
    int relaunch[kTracks];
    for (int t = 0; t < kTracks; ++t) {
        relaunch[t] = -1;
        if (!wasPlaying) continue;
        const int q = conductor_->queueOf(t);
        const int target = q >= 0 ? q : conductor_->ownerOf(t);
        if (target >= 0 && target < (int)restored.scenes.size()) relaunch[t] = target;
    }
    agentStateGeneration_.fetch_add(1);
    for (auto& revision : trackPatchRevision_) revision.fetch_add(1);
    initialSession_ = std::move(restored);
    // Restore the host/UI surface together with the document. Otherwise undo
    // restores a different conductor tempo/mix but leaves APVTS and its polling
    // baselines at the newer values. Master is independent of SessionDoc v1.
    auto restoreSurface = [this](const juce::String& id, float value) {
        if (auto* parameter = apvts.getParameter(id))
            parameter->setValueNotifyingHost(parameter->convertTo0to1(value));
    };
    restoreSurface("bpm", static_cast<float>(initialSession_.bpm));
    restoreSurface("swing", static_cast<float>(initialSession_.swing));
    restoreSurface("quant", static_cast<float>(initialSession_.quant));
    for (int track = 0; track < kTracks; ++track)
        restoreSurface("vol" + juce::String(track), initialSession_.tracks[(size_t)track].gain);
    // A stored master section (ASSIST) loads with the session, like the web.
    if (withMaster) {
        for (const auto& [id, value] : initialSession_.masterFx) restoreSurface(id, value);
        if (initialSession_.masterVol >= 0.0f) restoreSurface("master", initialSession_.masterVol);
    }
    if (preparedSampleRate_ > 0.0) {
        // Invalidate any in-flight acks BEFORE the swap: a pre-swap Start ack
        // that lands after this point would otherwise flip an owner in the new
        // conductor (see cmdGen_/audioGen_). Bump the message-thread reference,
        // push the stops, then push a Reset carrying the new generation LAST —
        // the audio thread advances audioGen_ only when the Reset drains, and
        // FIFO order then proves the stops drained first, so every pending clip
        // is already disarmed the instant the new generation takes effect: no
        // interleaving (even a message-thread preemption between pushes) can
        // stamp an old-session Start with the new generation. Events produced
        // before the Reset drains carry the old generation and are dropped.
        cmdGen_.fetch_add(1, std::memory_order_relaxed);
        const uint32_t newGen = cmdGen_.load(std::memory_order_relaxed);
        // Same stop-before-re-anchor sequencing as setStateInformation (see the
        // comment there): stop every track first, ordered ahead of the new
        // conductor's first tempo command, so no clip is mid-flight across the
        // swap.
        const double now = currentFrame.load(std::memory_order_relaxed);
        for (int t = 0; t < kTracks; ++t) {
            Cmd c; c.k = Cmd::K::Stop; c.t = t; c.at = now;
            pushCmd(std::move(c));
        }
        { Cmd r; r.k = Cmd::K::Reset; r.gen = newGen; pushCmd(std::move(r)); }
        conductor_ = std::make_unique<Conductor>(initialSession_, io_, preparedSampleRate_);
        conductor_->powerOn();
        for (int t = 0; t < kTracks; ++t) applyTrackPatch(t);
        if (wasPlaying) {
            conductor_->startTransport();   // clock keeps rolling even with no carryover
            for (int t = 0; t < kTracks; ++t)
                if (relaunch[t] >= 0) conductor_->launch(t, relaunch[t]);
        }
        lastSwing_ = rawSwing_->load(std::memory_order_relaxed);
        lastBpm_   = rawBpm_->load(std::memory_order_relaxed);
        for (int t = 0; t < kTracks; ++t) lastVol_[t] = rawVol_[t]->load(std::memory_order_relaxed);
    }
    // After the session/conductor swap, so a reader cannot cache the old
    // session's preset under the new epoch.
    bumpSessionEpoch();
    return true;
}

juce::String SeqAudioProcessor::currentSessionJson() const {
    return fable::sessionToJson(conductor_ ? conductor_->session() : initialSession_, true);
}

juce::String SeqAudioProcessor::exportSessionJson() const {
    // The master section lives in APVTS; a saved file carries its live values
    // so it reloads like the web (undo snapshots and plugin state do not need it).
    auto session = conductor_ ? conductor_->session() : initialSession_;
    session.masterFx.clear();
    for (const auto& info : fable::masterFxParamInfo()) {
        const juce::String id = "master." + juce::String(info.pid);
        if (auto* p = apvts.getRawParameterValue(id)) session.masterFx[id.toStdString()] = p->load();
    }
    if (rawMaster_) session.masterVol = rawMaster_->load();
    return fable::sessionToJson(session, true);
}

juce::RangedAudioParameter* SeqAudioProcessor::masterFxParameter(const juce::String& uiId) const {
    return dynamic_cast<juce::RangedAudioParameter*>(apvts.getParameter("master." + uiId));
}

fable::FxTelemetry SeqAudioProcessor::masterFxTelemetry() const { return masterFx_.telemetry(); }

std::array<float, 3> SeqAudioProcessor::masterLimiterTelemetry() const { return masterFx_.limiterTelemetry(); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
    return new SeqAudioProcessor();
}
